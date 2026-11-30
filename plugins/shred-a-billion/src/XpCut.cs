using System;
using HarmonyLib;

namespace BlumMods.ShredABillion
{
    // Removed bills pay full money but only a share of the XP (Carter, 2026-11-29: a few 1M remove-bills got him
    // to level 500 and maxed every proficiency).
    //
    // 0.10.0 cut XP in a hook on LevelService.AddXp, but the log showed it never fired during the payout: the
    // game adds shredding XP inside its own native code, which a Harmony hook can't see. So since 0.10.1:
    //   1. before the payout, save the level and proficiency parts with their own Capture() (the save JSON),
    //   2. pay out (DepositService.ShredNow),
    //   3. work out how much XP that gave from the level curve (LevelService.XpFor),
    //   4. put the level and proficiency parts back with Restore(), and
    //   5. give only the share back with AddXp, which levels him up and hands out points the normal way.
    internal sealed class XpCut
    {
        const string LevelType = "Game.Progression.LevelService, Game.Progression";
        const string ProfType = "Game.Progression.ProficiencyService, Game.Progression";

        object _level, _prof;
        string _levelSave, _profSave;
        int _l0;
        double _x0;
        Func<int, double> _need; // XP needed to go from level l to l+1

        internal static XpCut Before()
        {
            var c = new XpCut();
            try
            {
                c._level = Saves.First(LevelType);
                if (c._level == null) { Plugin.L.LogWarning("XP cut: LevelService not found"); return null; }
                c._prof = Saves.First(ProfType);
                c._levelSave = Call(c._level, "Capture") as string;
                c._profSave = c._prof != null ? Call(c._prof, "Capture") as string : null;
                c._l0 = Convert.ToInt32(Get(c._level, "Level"));
                c._x0 = Convert.ToDouble(Get(c._level, "Xp"));
                c._need = Curve(c._level.GetType(), c._l0, Convert.ToDouble(Get(c._level, "XpForNext")));
                return c;
            }
            catch (Exception e) { Plugin.L.LogWarning("XP cut: could not read the level: " + (e.InnerException ?? e).Message); return null; }
        }

        // Returns a line for the log.
        internal string After(double share)
        {
            try
            {
                int l1 = Convert.ToInt32(Get(_level, "Level"));
                double x1 = Convert.ToDouble(Get(_level, "Xp"));
                double gained = x1 - _x0;
                for (int l = _l0; l < l1; l++) gained += _need(l);
                if (gained <= 0.0001) return "Remove bills XP: the payout gave no XP right away (level " + _l0 + " -> " + l1 + ")";
                if (share >= 0.9999) return "Remove bills XP: kept all " + gained.ToString("N0") + " (100%)";

                // Undo everything the payout did to the level and proficiency points...
                if (_levelSave != null) Call(_level, "Restore", _levelSave);
                if (_prof != null && _profSave != null) Call(_prof, "Restore", _profSave);
                // ...then give back only the share, the normal way (levels and points are handed out by the game).
                var keep = gained * share;
                if (keep > 0) Call(_level, "AddXp", keep);
                int l2 = Convert.ToInt32(Get(_level, "Level"));
                return "Remove bills XP: the payout gave " + gained.ToString("N0") + " XP (level " + _l0 + " -> " + l1 + "), kept "
                       + keep.ToString("N0") + " (" + (share * 100).ToString("0.#") + "%), now level " + l2;
            }
            catch (Exception e) { return "Remove bills XP: the cut failed: " + (e.InnerException ?? e).Message; }
        }

        // Works out what LevelService.XpFor(level) means by comparing it with XpForNext at the current level.
        static Func<int, double> Curve(Type t, int level, double forNext)
        {
            var xpFor = AccessTools.Method(t, "XpFor", new[] { typeof(int) });
            if (xpFor == null) throw new MissingMethodException("LevelService", "XpFor");
            Func<int, double> f = l => Convert.ToDouble(xpFor.Invoke(null, new object[] { l }));
            bool Near(double a, double b) => Math.Abs(a - b) <= Math.Max(0.01, Math.Abs(b) * 0.001);
            if (Near(f(level), forNext)) return l => f(l);                         // XpFor(l) = cost of l -> l+1
            if (Near(f(level + 1), forNext)) return l => f(l + 1);                 // XpFor(l) = cost of l-1 -> l
            if (Near(f(level + 1) - f(level), forNext)) return l => f(l + 1) - f(l); // XpFor(l) = total to reach l
            Plugin.L.LogWarning("XP cut: level curve unclear (XpForNext " + forNext + ", XpFor(l) " + f(level) + ", XpFor(l+1) " + f(level + 1) + "); assuming XpFor(l) = cost of l -> l+1");
            return l => f(l);
        }

        static object Get(object o, string prop) => AccessTools.PropertyGetter(o.GetType(), prop).Invoke(o, null);

        static object Call(object o, string name, params object[] args)
        {
            var types = Array.ConvertAll(args, a => a.GetType());
            var m = AccessTools.Method(o.GetType(), name, types);
            if (m == null) throw new MissingMethodException(o.GetType().Name, name);
            return m.Invoke(o, args);
        }
    }
}
