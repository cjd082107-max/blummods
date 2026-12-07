# Fallout 4 Christmas theme: plan for Carter (2026-12-07)

Nothing is downloaded or changed yet. I need your OK on the three things at the bottom first.

## The short version

- **Snow on the ground:** a snow-texture mod repaints the ground, rocks and grass white.
- **Falling snow:** our own BlumMods add-on turns snowfall on and off.
- **Christmas lights:** Diamond City's own Christmas decorations (Bethesda made them, but they normally show only on Christmas Day), plus light-up Christmas trees you can build in your settlements.
- **Santa outfit over any armor:** a free Santa outfit mod, plus our add-on. It shows Santa over whatever you wear, while the stats come from your real armor. Take everything off and Santa goes away too.
- **Turning it all off:** one switch in-game for the snowfall and outfit. One "Christmas OFF" file removes the rest after the holidays.

## Why this route

You don't own the Far Harbor or Nuka-World DLCs. Almost every snowfall mod needs both, and the others are either huge or can break your save if you remove them. So the falling snow comes from our own add-on, which uses no game-file changes and is fully gone when switched off. Everything else uses small, simple mods that are safe to add and remove.

## What I'd download (you click the download, I install)

| Mod | Link | Size | What it does |
|---|---|---|---|
| Icepick Overhaul, **"Vanilla" file** | https://www.nexusmods.com/fallout4/mods/35059 | 487 MB | Snow on the ground, rocks and grass. Supports the base game only, which is what you have. Swaps textures only, so no FPS cost. |
| Fallout For Hope 2022 (Elianora) | https://www.nexusmods.com/fallout4/mods/67073 | 285 MB | Wasteland Santa outfit + Santa pajamas (4 prints each), no DLC needed. Crafted at the Chem Bench under UTILITY. |
| Extended Diamond City Holidays | https://www.nexusmods.com/fallout4/mods/14809 | tiny (1 script) | Keeps Diamond City's Christmas decorations up for all of December, not only Dec 25. |
| Improved Christmas Trees (optional) | https://www.nexusmods.com/fallout4/mods/20643 | 5 MB | Big Christmas trees covered in lights, buildable in settlements. No DLC needed. |

Two game settings change (backed up first):
- "Wetness" off. Otherwise snow looks shiny and plastic. This also gives a small FPS gain.
- Loose-file loading on, so the snow textures actually show up.

## Built by us (no download)

A separate small BlumMods add-on file (`BlumMods.Christmas.dll`), kept apart from the main plugin so it can't affect the crash fixes:
- **Snowfall:** soft snowflakes at about the same cost as vanilla rain. It sets a cloudy winter sky while Christmas mode is on.
- **Santa over armor:** when you wear any armor or clothing, your real armor stays equipped (all stats count) but is hidden, and the Santa outfit shows instead. Swapping armor keeps Santa. With nothing on, Santa disappears.
- **On/off:** a line in `BlumMods.settings.txt` (`christmas=1` / `christmas=0`). We can also add a TikTok gift that turns Christmas mode on.

## Performance cost

- Snow ground: about zero (same number of textures, just white ones).
- Falling snow: about the same as rain in the base game.
- Santa outfit: one outfit with sharp (4K) textures. Fine on your 8 GB RTX 3060 Ti.
- Diamond City decorations: Bethesda's own objects, already in the game.
- Christmas trees: only where you build them. Keep it to a few per settlement.
- No new scripts running in the background, no big world edits.

## How long

- Mods + settings: about 30-45 minutes after you've downloaded the files.
- Our add-on (snowfall + Santa over armor): built and tested in one session, about 3-4 hours. Then one 15-minute test in-game with you, **not during a stream**.

## Ruled out, and why

- **Seasons Change:** 2.1 GB, adds tens of thousands of trees, needs an extra script extender. Too heavy.
- **Vivid Weathers:** removing it can break your save.
- **Simple Winter Weather / Polluted Climate Winter / Winter Redone:** need the Far Harbor + Nuka-World DLCs.
- **Holiday Workshop (official Creation):** paid, and adding a Creation restarts the game without F4SE (BlumMods disconnects).
- **Concealed Armors / Hidden Armors:** only hide some armor types, and Santa would vanish when you put on a Vault suit.

## What I need from you

1. **OK to download the 4 mods above.** You need to be signed in to Nexus. Click "Manual download" on each and leave the files in your Downloads folder. I can't sign in for you.
2. **OK to change the two game settings** (wetness off, loose files on). Backups first.
3. **OK to build our own Christmas add-on** for BlumMods (snowfall + Santa over armor + on/off switch).
