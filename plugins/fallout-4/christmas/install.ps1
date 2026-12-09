# Installs the Fallout 4 Christmas theme from a staging folder that has the Data layout
# (BlumModsChristmas.esl, Materials\..., Textures\..., F4SE\Plugins\..., the extracted mods' files).
# Every file it puts into the game's Data folder is listed in Data\BlumModsChristmas.installed.txt; a file that was
# already there is first copied to Data\BlumModsChristmas.backup\. christmas-off.ps1 undoes all of it.
#
#   powershell -ExecutionPolicy Bypass -File install.ps1 -Staging <folder> -Plugins BlumModsChristmas.esl,Other.esp
param(
    [Parameter(Mandatory)] [string] $Staging,
    [string[]] $Plugins = @(),
    [string] $Game = 'E:\SteamLibrary\steamapps\common\Fallout 4'
)
$ErrorActionPreference = 'Stop'
if (Get-Process Fallout4 -ErrorAction SilentlyContinue) { throw 'Close Fallout 4 first.' }

$data = Join-Path $Game 'Data'
$list = Join-Path $data 'BlumModsChristmas.installed.txt'
$backup = Join-Path $data 'BlumModsChristmas.backup'
$installed = @()
if (Test-Path $list) { $installed = @(Get-Content $list) }

$root = (Resolve-Path $Staging).Path.TrimEnd('\')
foreach ($f in Get-ChildItem $root -Recurse -File) {
    $rel = $f.FullName.Substring($root.Length + 1)
    $dest = Join-Path $data $rel
    if ((Test-Path $dest) -and ($installed -notcontains $rel)) {
        $b = Join-Path $backup $rel
        New-Item -ItemType Directory -Force (Split-Path $b) | Out-Null
        if (-not (Test-Path $b)) { Copy-Item $dest $b }
    }
    New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
    Copy-Item $f.FullName $dest -Force
    if ($installed -notcontains $rel) { $installed += $rel }
}
Set-Content -Path $list -Value $installed -Encoding UTF8

# enable the plugins (backup of the list first, once)
$pl = Join-Path $env:LOCALAPPDATA 'Fallout4\Plugins.txt'
$plBackup = "$pl.before-christmas-2026"
if (-not (Test-Path $plBackup)) { Copy-Item $pl $plBackup }
$lines = @(Get-Content $pl)
# with -File the list arrives as one "a.esp,b.esp" string: split it
$Plugins = @($Plugins | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
foreach ($p in $Plugins) {
    if (-not ($lines | Where-Object { $_.TrimStart('*') -ieq $p })) { $lines += "*$p" }
}
Set-Content -Path $pl -Value $lines -Encoding ASCII
"Installed $($installed.Count) file(s); plugins on: $($Plugins -join ', ')"
