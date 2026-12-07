# Removes the whole Fallout 4 Christmas theme and puts everything back the way it was before.
# Run it with Fallout 4 closed:  right-click -> Run with PowerShell
#
# Best done after Christmas mode was switched off in-game first (christmas=0 in
# Documents\My Games\Fallout4\F4SE\BlumMods.Christmas.txt, then save the game once), so the save has no Santa outfit
# or snow left in it. If you forget, nothing breaks: the game just drops the missing items.
param([string] $Game = 'E:\SteamLibrary\steamapps\common\Fallout 4')
$ErrorActionPreference = 'Stop'
if (Get-Process Fallout4 -ErrorAction SilentlyContinue) { Write-Host 'Close Fallout 4 first.'; pause; exit 1 }

$data = Join-Path $Game 'Data'
$list = Join-Path $data 'BlumModsChristmas.installed.txt'
$backup = Join-Path $data 'BlumModsChristmas.backup'
$plugins = @()
if (Test-Path $list) {
    foreach ($rel in Get-Content $list) {
        $f = Join-Path $data $rel
        if (Test-Path $f) { Remove-Item $f -Force }
        if ($rel -match '^[^\\]+\.(esp|esl|esm)$') { $plugins += $rel }
        $b = Join-Path $backup $rel
        if (Test-Path $b) { Copy-Item $b $f -Force }
    }
    Remove-Item $list -Force
    if (Test-Path $backup) { Remove-Item $backup -Recurse -Force }
}

# plugin list: drop the Christmas plugins, keep everything else exactly as it is now
$pl = Join-Path $env:LOCALAPPDATA 'Fallout4\Plugins.txt'
if (Test-Path $pl) {
    $keep = Get-Content $pl | Where-Object { $plugins -notcontains $_.TrimStart('*') }
    Set-Content -Path $pl -Value $keep -Encoding ASCII
}

# game settings: wetness back on, loose-file lines taken out again
$docs = [Environment]::GetFolderPath('MyDocuments')
$ini = Join-Path $docs 'My Games\Fallout4'
$prefs = Join-Path $ini 'Fallout4Prefs.ini'
if (Test-Path $prefs) { (Get-Content $prefs) -replace '^bEnableWetnessMaterials=0', 'bEnableWetnessMaterials=1' | Set-Content $prefs -Encoding ASCII }
$custom = Join-Path $ini 'Fallout4Custom.ini'
$customBackup = Join-Path $ini 'Fallout4Custom.ini.before-christmas-2026-12-07'
if (Test-Path $customBackup) { Copy-Item $customBackup $custom -Force }

Write-Host 'Christmas theme removed. Fallout 4 is back to normal.'
pause
