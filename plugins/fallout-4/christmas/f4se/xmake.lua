-- BlumMods Christmas add-on for Fallout 4 (F4SE). Separate from BlumMods.Fallout4.dll on purpose: deleting this one
-- DLL (plus BlumModsChristmas.esl) removes the whole theme. Built in GitHub Actions (.github/workflows/christmas.yml);
-- CommonLibF4 is cloned into lib/ by the workflow, same pinned commit as the main plugin.
includes("lib/commonlibf4")

set_project("BlumMods.Christmas")
set_version("1.0.0")
set_languages("c++23")
set_warnings("allextra")
add_rules("mode.releasedbg")

target("BlumMods.Christmas")
    add_rules("commonlibf4.plugin", {
        name = "BlumMods.Christmas",
        author = "BlumMods",
        description = "Christmas theme for Carter's TikTok LIVE: snow, settlement lights, Santa over armor"
    })
    add_files("src/**.cpp")
    add_headerfiles("src/**.h")
    add_includedirs("src")
    set_pcxxheader("src/pch.h")
    add_syslinks("shell32", "ole32")
