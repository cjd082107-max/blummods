using System;
using System.Collections.Generic;
using System.Diagnostics;
using Game.Core;
using Game.Player;
using Game.Progression;
using Game.Stream;
using UnityEngine;

namespace BlumMods.ShredABillion
{
    internal static class Effects
    {
        internal static EconomyService Economy;
        internal static LevelService Level; // caught by the AddXp hook
        internal static bool OwnAdd;
        internal static double Multiplier = 1;
        static double _multiplierUntil;
        internal static bool MultiplierActive => Now < _multiplierUntil;

        static readonly Stopwatch Clock = Stopwatch.StartNew();
        static double Now => Clock.Elapsed.TotalSeconds;

        // jail (rules: Standard Events note). Caged right where he stands, in sight of the money but unable to
        // touch it: solid see-through cell, no snap-back, tools frozen, nothing earned.
        static bool _jailed;
        internal static bool Jailed => _jailed;
        static double _jailUntil, _lastEscapeAt, _jailTotal;
        static int _jailLeftSent = -1;
        static Vector3 _cell;
        static Quaternion _preRot;
        static readonly List<GameObject> Cage = new List<GameObject>();
        static readonly List<Material> CageMats = new List<Material>();
        static bool _multiplierWasActive;
        static int _failures;

        internal static void Fail(string where, Exception e)
        {
            if (_failures++ > 20) return; // don't flood the log every frame
            Plugin.Say("Problem in " + where + ": " + e.GetType().Name + ": " + e.Message);
            try { Plugin.L.LogError(e); } catch { }
        }

        internal static void Tick(PlayerController player)
        {
            while (Bridge.Incoming.TryDequeue(out var cmd))
            {
                try { Run(cmd, player); }
                catch (Exception e) { Fail("'" + cmd.Name + "'", e); }
            }
            ResetBox.Apply();
            Popups.Apply();
            if (Jailed) TickJail(player);
            JailBox.Apply(Jailed);
            if (_multiplierWasActive && !MultiplierActive) { _multiplierWasActive = false; Plugin.Say("Money multiplier ended"); }
        }

        static void Run(Command c, PlayerController player)
        {
            var who = string.IsNullOrEmpty(c.Viewer) ? "" : " (" + c.Viewer + ")";
            switch (c.Name)
            {
                case "jail":
                {
                    var seconds = Clamp(c.Num("seconds", 15), 1, 600);
                    _jailTotal = (_jailed ? Math.Max(0, _jailUntil - Now) : 0) + seconds; // the timer bar fills back up
                    if (_jailed) { _jailUntil += seconds; Plugin.Say("Jail extended by " + seconds + "s" + who); break; }
                    _cell = player.Position; _preRot = player.Root.rotation;
                    _jailed = true; _lastEscapeAt = 0;
                    _jailUntil = Now + seconds;
                    try { BuildCell(_cell); } catch (Exception e) { Fail("building the cell", e); }
                    Plugin.Say("Jailed for " + seconds + "s" + who);
                    break;
                }
                case "unjail":
                    if (_jailed) EndJail("Freed from jail" + who);
                    break;
                case "reduce_jail":
                {
                    var seconds = Clamp(c.Num("seconds", 5), 1, 600);
                    if (!_jailed) { Plugin.Say("Jail time gift" + who + ": he isn't in jail right now"); break; }
                    _jailUntil -= seconds;
                    var left = _jailUntil - Now;
                    if (left <= 0) { EndJail("Jail time paid off" + who); break; }
                    _jailLeftSent = -1; // redraw the timer now
                    Plugin.Say("Jail shortened by " + seconds + "s" + who + " · " + Math.Ceiling(left) + "s left");
                    break;
                }
                case "add_money":
                {
                    var amount = Clamp(c.Num("amount", 1000), 0, 1e15);
                    if (Economy == null) { Plugin.Say("Can't add money yet: earn any money in the game first so the mod can find your wallet"); break; }
                    OwnAdd = true;
                    try { Economy.Add(amount, IncomeSource.Reward); } finally { OwnAdd = false; }
                    Plugin.Say("Added $" + amount.ToString("N0") + who);
                    break;
                }
                case "remove_money":
                {
                    var amount = Clamp(c.Num("amount", 1000), 0, 1e15);
                    if (Economy == null) { Plugin.Say("Can't remove money yet: earn any money in the game first so the mod can find your wallet"); break; }
                    var take = Math.Min(amount, Economy.Dollars);
                    if (take > 0) Economy.TrySpend(take);
                    Plugin.Say("Removed $" + take.ToString("N0") + who);
                    break;
                }
                case "money_multiplier":
                {
                    Multiplier = Clamp(c.Num("multiplier", 2), 0, 1000);
                    var seconds = Clamp(c.Num("seconds", 30), 1, 3600);
                    _multiplierUntil = Now + seconds;
                    _multiplierWasActive = true;
                    Plugin.Say(Multiplier + "x money for " + seconds + "s" + who);
                    break;
                }
                case "launch":
                {
                    var power = (float)Clamp(c.Num("power", 1), 0.1, 10);
                    var stream = StreamSystem.Instance;
                    var actions = stream != null ? stream._actions : null;
                    if (actions == null) { Plugin.Say("Launch needs the game's stream mode running (start a stream run in the game)"); break; }
                    var result = actions.Launch(power);
                    Plugin.Say("Launched" + who + (string.IsNullOrEmpty(result) ? "" : " [" + result + "]"));
                    break;
                }
                // ---- the win item: dollar bills in the pile (universal events, Standard Events note) ----
                case "remove_bills":
                {
                    var n = (long)Clamp(c.Num("amount", 1000), 1, 1e12);
                    if (!Pile.Ready) { Plugin.Say("The bill pile isn't loaded yet. Start a run first."); break; }
                    // Carter (2026-11-29): removed bills pay full money but only a share of the XP (default 10%).
                    Pile.XpShare = Clamp(c.Num("xp", 10), 0, 100) / 100.0;
                    Pile.XpSeen = 0; Pile.XpGiven = 0; Pile.XpNote = null;
                    var gone = Pile.Remove(player.Position, n, true, out var paid);
                    if (Pile.XpSeen > 0) Plugin.L.LogInfo("Remove bills XP (AddXp hook): offered " + Pile.XpSeen.ToString("N0") + ", gave " + Pile.XpGiven.ToString("N0"));
                    if (Pile.XpNote != null) Plugin.L.LogInfo(Pile.XpNote);
                    Plugin.Say("Removed " + gone.ToString("N0") + " bills from the pile" + who + (paid ? ", paid out at your shredder rate" : "") + " · " + Pile.Remaining.ToString("N0") + " left");
                    break;
                }
                case "add_bills":
                {
                    var n = (long)Clamp(c.Num("amount", 1000), 1, 1e12);
                    if (!Pile.Ready) { Plugin.Say("The bill pile isn't loaded yet. Start a run first."); break; }
                    var at = player.Position; at.y += 2f;
                    Pile.Add(at, n);
                    Plugin.Say("Dumped " + n.ToString("N0") + " more bills on the pile" + who + " · " + Pile.Remaining.ToString("N0") + " left");
                    break;
                }
                case "insta_win":
                {
                    if (!Pile.Ready) { Plugin.Say("The bill pile isn't loaded yet. Start a run first."); break; }
                    // Emptying the pile alone isn't the win: the game's ending (FinaleDirector) is what a won run plays.
                    var left = Pile.Remaining;
                    var gone = Pile.Remove(player.Position, Math.Max(1, left), false, out _);
                    var ending = Pile.PlayEnding();
                    Plugin.Say("INSTA WIN" + who + ": cleared " + gone.ToString("N0") + " bills" + (ending == null ? ", playing the ending" : ". The ending didn't start: " + ending));
                    break;
                }
                // ---- resets: every one backs up the save first ----
                // Carter (2026-11-27): insta reset must be a brand-new save, the same wipe the reset timer does at 0.
                case "insta_reset":
                case "reset_with_backup":
                case "save_reset":
                {
                    // Everything goes, as if a new save was started from zero: money, tools, upgrades, skills, levels,
                    // the pile (Carter, 2026-11-28: the old version only gave the money back).
                    string backup = null;
                    try { backup = Pile.BackupSave(); } catch (Exception e) { Plugin.L.LogWarning("Save backup failed: " + e.Message); }
                    if (_jailed) EndJail("Jail ended by the reset");
                    _multiplierUntil = 0;
                    var wiped = Saves.ResetEverything();
                    if (wiped == null)
                    {
                        // The game's save parts were never seen (should not happen): fall back to money and the pile.
                        if (Economy != null) Economy.ResetToNew();
                        if (Pile.Ready) Pile.ResetToNew();
                        wiped = "money and the pile only (the rest of the save was not found, tell Claude)";
                    }
                    Plugin.Say((c.Name == "insta_reset" ? "INSTA RESET" : "SAVE RESET") + who + ": back to a brand-new game" + (backup != null ? ". The old save is backed up in BlumMods backups." : "."));
                    Plugin.L.LogInfo("Reset wiped: " + wiped);
                    break;
                }
                default:
                    Plugin.Say("This mod doesn't know the action '" + c.Name + "'. Update the BlumMods plugin.");
                    break;
            }
        }

        static double Clamp(double v, double min, double max) => v < min ? min : v > max ? max : v;

        static Vector3 V(float x, float y, float z) { var v = default(Vector3); v.x = x; v.y = y; v.z = z; return v; }
        static Color C(float r, float g, float b) { var c = default(Color); c.r = r; c.g = g; c.b = b; c.a = 1f; return c; }

        static void TickJail(PlayerController player)
        {
            if (Now >= _jailUntil) { EndJail("Jail time is over"); return; }
            var left = (int)Math.Ceiling(_jailUntil - Now);
            if (left != _jailLeftSent) { _jailLeftSent = left; SendJailTime(left); }
            // A new save or scene change destroys the cell. Put it back up around him so the jail still holds.
            if (Cage.Count > 0 && Cage[0].m_CachedPtr == IntPtr.Zero)
            {
                Cage.Clear(); CageMats.Clear();
                _cell = player.Position; _preRot = player.Root.rotation;
                try { BuildCell(_cell); } catch (Exception e) { Fail("rebuilding the cell", e); }
            }
            // Walls are solid, so he is never moved while inside. This only catches being thrown clear of the cell.
            var p = player.Position;
            float dx = p.x - _cell.x, dz = p.z - _cell.z, dy = p.y - _cell.y;
            if ((dx * dx + dz * dz > 4.5f * 4.5f || dy < -4f || dy > 9f) && Now - _lastEscapeAt >= 1.0)
            {
                _lastEscapeAt = Now;
                player.Teleport(V(_cell.x, _cell.y + 0.3f, _cell.z), _preRot);
            }
        }

        static void EndJail(string message)
        {
            _jailed = false;
            _jailLeftSent = -1; SendJailTime(0);
            ClearCage();            // he is free right where he stands
            Plugin.Say(message);
        }

        // Seconds left to the app, which draws the timer box (JailBox). 0 = he is out.
        static void SendJailTime(int left) =>
            Bridge.Send("{\"type\":\"jail\",\"left\":" + left + ",\"total\":" + (int)Math.Ceiling(_jailTotal) + "}");

        static void ClearCage()
        {
            foreach (var g in Cage) { try { if (g != null && g.m_CachedPtr != IntPtr.Zero) UnityEngine.Object.Destroy(g); } catch { } }
            Cage.Clear();
            foreach (var m in CageMats) { try { if (m != null && m.m_CachedPtr != IntPtr.Zero) UnityEngine.Object.Destroy(m); } catch { } }
            CageMats.Clear();
        }

        // Cartoony, bubbly cell to suit the game: chunky rounded candy-colored bars with bubble caps,
        // on a solid floor with a solid roof. The bars are closer together than the player is wide.
        static void BuildCell(Vector3 top)
        {
            const int bars = 22; const float radius = 2.3f, barHalf = 1.7f;
            // Colors are made new for every cell. Kept ones were destroyed by the game when a new save loaded,
            // which is what turned the cell pink (Carter, 2026-11-28).
            Material _barMat = null, _trimMat = null;
            try
            {
                _barMat = Candy(C(0.62f, 0.64f, 0.68f));   // light steel grey
                _trimMat = Candy(C(0.30f, 0.31f, 0.35f));  // dark slate grey
            }
            catch (Exception e) { Fail("cell colors", e); }
            if (_barMat != null) CageMats.Add(_barMat);
            if (_trimMat != null) CageMats.Add(_trimMat);
            Piece(PrimitiveType.Cube, V(top.x, top.y - 0.2f, top.z), V(5.4f, 0.4f, 5.4f), _trimMat);                 // floor
            Piece(PrimitiveType.Cube, V(top.x, top.y + barHalf * 2 + 0.25f, top.z), V(5.4f, 0.3f, 5.4f), _trimMat);  // roof
            for (var i = 0; i < bars; i++)
            {
                var a = i * (2 * Math.PI / bars);
                float x = top.x + (float)Math.Cos(a) * radius, z = top.z + (float)Math.Sin(a) * radius;
                Piece(PrimitiveType.Cylinder, V(x, top.y + barHalf, z), V(0.34f, barHalf, 0.34f), _barMat);
                Piece(PrimitiveType.Sphere, V(x, top.y + 0.12f, z), V(0.52f, 0.52f, 0.52f), _trimMat);               // bubble foot
            }
            Piece(PrimitiveType.Sphere, V(top.x, top.y + barHalf * 2 + 0.75f, top.z), V(1.3f, 1.3f, 1.3f), _barMat); // bubble on top
        }

        static void Piece(PrimitiveType type, Vector3 pos, Vector3 scale, Material mat)
        {
            var g = GameObject.CreatePrimitive(type);
            g.name = "BlumMods jail";
            var t = g.transform;
            t.position = pos;
            t.localScale = scale;
            Cage.Add(g);
            if (mat == null) return;
            try { var r = g.GetComponent<Renderer>(); if (r != null) r.sharedMaterial = mat; }
            catch (Exception e) { Fail("cell colors", e); }
        }

        // Colors use a shader the game already ships, so the cell is lit like everything else.
        static Material Candy(Color color)
        {
            Material m = null;
            foreach (var name in new[] { "Universal Render Pipeline/Lit", "Universal Render Pipeline/Simple Lit" })
            {
                var shader = Shader.Find(name);
                if (shader != null) { m = new Material(shader); break; }
            }
            if (m == null) return null; // keep Unity's default look rather than guess
            foreach (var prop in new[] { "_BaseColor", "_Color" }) if (m.HasProperty(prop)) m.SetColor(prop, color);
            if (m.HasProperty("_Smoothness")) m.SetFloat("_Smoothness", 0.55f);
            if (m.HasProperty("_Metallic")) m.SetFloat("_Metallic", 0f);
            return m;
        }
    }
}
