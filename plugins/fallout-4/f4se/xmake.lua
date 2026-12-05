-- BlumMods plugin for Fallout 4 (F4SE). Built in GitHub Actions; CommonLibF4 is cloned into lib/ by the workflow.
includes("lib/commonlibf4")

set_project("BlumMods.Fallout4")
set_version("2.4.5")
set_languages("c++23")
set_warnings("allextra")
add_rules("mode.releasedbg")

target("BlumMods.Fallout4")
    add_rules("commonlibf4.plugin", {
        name = "BlumMods.Fallout4",
        author = "BlumMods",
        description = "Runs BlumMods TikTok LIVE events inside Fallout 4"
    })
    add_files("src/**.cpp")
    add_headerfiles("src/**.h")
    add_includedirs("src")
    set_pcxxheader("src/pch.h")
    add_syslinks("winhttp", "shell32", "ole32")
