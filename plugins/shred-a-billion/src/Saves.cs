using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using Game.Core;
using Game.Progression;
using HarmonyLib;

namespace BlumMods.ShredABillion
{
    // A full wipe, done the way the game itself stores progress. Every saved part of the game (money, tools,
    // upgrades, proficiencies, levels, prestige, drones, run stats, the pile...) has SaveKey and ResetToNew().
    // A reset clears them all and then writes the fresh save, the same as starting a new save from the menu
    // (Carter, 2026-11-28 and 2026-11-29).
    //
    // 0.9.0 only learned the parts from a hook on SaveService.Register, but the game registers them before
    // plugins load, so the hook never saw one and only money + the pile were reset. Since 0.10.0 the parts are
    // found at reset time by their class names (read from the game's interop DLLs on 2026-11-29); anything the
    // Register hook did see is added on top.
    internal static class Saves
    {
        // Every class in the game with both SaveKey and ResetToNew (scan of BepInEx\interop, 2026-11-29).
        static readonly string[] PartTypes =
        {
            "Game.Progression.EconomyService, Game.Progression",
            "Game.Progression.LevelService, Game.Progression",
            "Game.Progression.PrestigeService, Game.Progression",
            "Game.Progression.ProficiencyService, Game.Progression",
            "Game.Progression.UpgradeService, Game.Progression",
            "Game.Tools.ToolService, Game.Tools",
            "Game.Machines.DepositService, Game.Machines",
            "Game.Drones.DroneFleet, Game.Drones",
            "Game.Carry.GoldenNotes, Game.Carry",
            "Game.GoldTeller.TellerMachine, Game.GoldTeller",
            "Game.Live.BoostService, Game.Live",
            "Game.Live.Milestones, Game.Live",
            "Game.Live.StatsTracker, Game.Live",
            "Game.Relics.RelicFinds, Game.Relics",
            "Game.Relics.RelicService, Game.Relics",
            "Game.Finale.BustedDirector, Game.Finale",
            "Game.Finale.RunStats, Game.Finale",
            "Game.Intro.IntroDirector, Game.Intro",
            "Game.Intro.SideCards, Game.Intro",
            "Game.Timelapse.TimelapseRecorder, Game.Timelapse",
            "Game.World.Vault.WorldFlags, Game.World.Vault",
            "Game.Net.NetUnclaimedLedger, Game.Net",
            "Game.World.Pile.MoneyPile, Game.World.Pile",
        };

        static SaveService _service;
        static IntPtr _servicePtr;
        static readonly List<ISaveParticipant> Hooked = new List<ISaveParticipant>();
        static readonly List<string> HookedKeys = new List<string>();

        static readonly Dictionary<string, Type> TypeCache = new Dictionary<string, Type>();
        static MethodInfo _find, _from;

        internal static void Registered(SaveService service, ISaveParticipant part)
        {
            if (service == null || part == null) return;
            if (service.Pointer != _servicePtr) { Hooked.Clear(); HookedKeys.Clear(); _service = service; _servicePtr = service.Pointer; }
            string key; try { key = part.SaveKey ?? ""; } catch { key = ""; }
            var at = key.Length > 0 ? HookedKeys.IndexOf(key) : -1;
            if (at >= 0) { Hooked[at] = part; return; }
            Hooked.Add(part); HookedKeys.Add(key);
        }

        // Looked up once each (Type.GetType with the assembly name, not a scan of every assembly).
        static Type Find(string name)
        {
            if (TypeCache.TryGetValue(name, out var t)) return t;
            try { t = Type.GetType(name, false); } catch { t = null; }
            TypeCache[name] = t;
            if (t == null) Plugin.L.LogWarning("Save part type not found: " + name);
            return t;
        }

        static IntPtr Ptr(object o) => o is Il2CppInterop.Runtime.InteropTypes.Il2CppObjectBase b ? b.Pointer : IntPtr.Zero;

        // All live objects of a game class (inactive ones too), each wrapped as that class.
        // The first live object of a game class ("Namespace.Type, Assembly"), or null.
        internal static object First(string typeName)
        {
            var t = Find(typeName);
            return t == null ? null : Live(t).FirstOrDefault();
        }

        static List<object> Live(Type t)
        {
            if (_find == null)
            {
                _find = typeof(UnityEngine.Object).GetMethods(BindingFlags.Public | BindingFlags.Static)
                    .FirstOrDefault(m => m.Name == "FindObjectsOfType" && !m.IsGenericMethod && m.GetParameters().Length == 2
                                         && m.GetParameters()[1].ParameterType == typeof(bool));
                var il2cppType = Type.GetType("Il2CppInterop.Runtime.Il2CppType, Il2CppInterop.Runtime", false);
                _from = il2cppType?.GetMethods(BindingFlags.Public | BindingFlags.Static)
                    .FirstOrDefault(m => m.Name == "From" && m.GetParameters().Length == 1 && m.GetParameters()[0].ParameterType == typeof(Type));
                if (_find == null || _from == null) throw new MissingMethodException("FindObjectsOfType / Il2CppType.From");
            }
            var list = new List<object>();
            var arr = _find.Invoke(null, new object[] { _from.Invoke(null, new object[] { t }), true }) as System.Collections.IEnumerable;
            if (arr == null) return list;
            foreach (var o in arr)
            {
                var p = Ptr(o);
                if (p != IntPtr.Zero) list.Add(Activator.CreateInstance(t, p));
            }
            return list;
        }

        // Returns the names of what was wiped, or null when nothing could be found.
        internal static string ResetEverything()
        {
            var done = new List<string>();
            var seen = new HashSet<IntPtr>();
            foreach (var name in PartTypes)
            {
                var t = Find(name);
                if (t == null) continue;
                var reset = AccessTools.Method(t, "ResetToNew", Type.EmptyTypes);
                if (reset == null) { Plugin.L.LogWarning(t.Name + " has no ResetToNew"); continue; }
                List<object> objs;
                try { objs = Live(t); }
                catch (Exception e) { Plugin.L.LogWarning("Could not look up " + t.Name + ": " + (e.InnerException ?? e).Message); continue; }
                foreach (var o in objs)
                {
                    if (!seen.Add(Ptr(o))) continue;
                    try { reset.Invoke(o, null); done.Add(t.Name); }
                    catch (Exception e) { Plugin.L.LogWarning("Could not reset " + t.Name + ": " + (e.InnerException ?? e).Message); }
                }
            }
            // Anything the Register hook caught that wasn't on the list above.
            for (var i = 0; i < Hooked.Count; i++)
            {
                try
                {
                    if (!seen.Add(Ptr(Hooked[i]))) continue;
                    Hooked[i].ResetToNew(); done.Add(HookedKeys[i].Length > 0 ? HookedKeys[i] : "part " + (i + 1));
                }
                catch (Exception e) { Plugin.L.LogWarning("Could not reset " + HookedKeys[i] + ": " + e.Message); }
            }
            if (done.Count == 0) return null;

            // Write the brand-new game over the old save now, not at the next autosave.
            try
            {
                object svc = null;
                var st = Find("Game.Progression.SaveService, Game.Progression");
                if (st != null) svc = Live(st).FirstOrDefault();
                if (svc == null) svc = _service;
                if (svc != null) AccessTools.Method(svc.GetType(), "Save", Type.EmptyTypes).Invoke(svc, null);
                else Plugin.L.LogWarning("SaveService not found: the fresh game is written at the next autosave");
            }
            catch (Exception e) { Plugin.L.LogWarning("The fresh save could not be written: " + (e.InnerException ?? e).Message); }
            return string.Join(", ", done);
        }
    }
}
