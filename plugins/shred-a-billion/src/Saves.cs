using System;
using System.Collections.Generic;
using Game.Core;
using Game.Progression;

namespace BlumMods.ShredABillion
{
    // A full wipe, done the way the game itself stores progress. Every saved part of the game (money, tools,
    // upgrades, skills, levels, prestige, drones, run stats, the pile...) registers with SaveService as an
    // ISaveParticipant and has ResetToNew(). We remember each one as it registers, so a reset can clear them all
    // and then write the fresh save, the same as starting a new save from zero (Carter, 2026-11-28).
    internal static class Saves
    {
        static SaveService _service;
        static IntPtr _servicePtr;
        static readonly List<ISaveParticipant> Parts = new List<ISaveParticipant>();
        static readonly List<string> Keys = new List<string>();

        internal static void Registered(SaveService service, ISaveParticipant part)
        {
            if (service == null || part == null) return;
            if (service.Pointer != _servicePtr) { Parts.Clear(); Keys.Clear(); _service = service; _servicePtr = service.Pointer; }
            string key; try { key = part.SaveKey ?? ""; } catch { key = ""; }
            var at = key.Length > 0 ? Keys.IndexOf(key) : -1;
            if (at >= 0) { Parts[at] = part; return; } // the same part registering again (scene reloaded): keep the new one
            Parts.Add(part); Keys.Add(key);
        }

        internal static int Count => Parts.Count;

        // Returns the names of what was wiped, or null when the game's save parts were never seen.
        internal static string ResetEverything()
        {
            if (_service == null || Parts.Count == 0) return null;
            var done = new List<string>();
            for (var i = 0; i < Parts.Count; i++)
            {
                var key = Keys[i].Length > 0 ? Keys[i] : "part " + (i + 1);
                try { Parts[i].ResetToNew(); done.Add(key); }
                catch (Exception e) { Plugin.L.LogWarning("Could not reset " + key + ": " + e.Message); }
            }
            try { _service.Save(); } // write the brand-new game over the old save now, not at the next autosave
            catch (Exception e) { Plugin.L.LogWarning("The fresh save could not be written: " + e.Message); }
            return done.Count == 0 ? null : string.Join(", ", done);
        }
    }
}
