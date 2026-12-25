# The proof that the side panel works in the real OBS: a portable OBS of the pinned version with the plugin from the
# built zip and the test module obs_driver.cpp, started three times, and once more without the plugin to compare what
# OBS itself reports as not freed. It saves pictures of the panel and OBS's logs to dist/obs-proof. What the panel has to show is the plugin's own matter:
#   tests/panel-try/run1.txt, run2.txt   the steps (see obs_driver.cpp); run 2 has the light theme
#   tests/panel-try/profile/             copied into the OBS profile before run 2
#   tests/panel-try/config/              copied into config/obs-studio before run 2
#   tests/panel-try/secrets.txt          texts that must be neither in the panel nor in OBS's log
param([string]$Dist = 'dist')
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$dist = (Resolve-Path (Join-Path $root $Dist)).Path
$name = (Select-String -Path (Join-Path $root 'CMakeLists.txt') -Pattern '^project\(([A-Za-z0-9_-]+) VERSION').Matches[0].Groups[1].Value
$case = Join-Path $root 'tests/panel-try'
$pins = Join-Path $root 'docker/build-windows.sh'
$version = (Select-String -Path $pins -Pattern '^OBS_VERSION=([0-9.]+)').Matches[0].Groups[1].Value
$sha256 = (Select-String -Path $pins -Pattern '^WIN_SHA256=([0-9a-f]{64})').Matches[0].Groups[1].Value
$proof = Join-Path $dist 'obs-proof'
New-Item -ItemType Directory -Force -Path $proof | Out-Null
$base = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [System.IO.Path]::GetTempPath() }
$work = Join-Path $base ("ntj-obs-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
$failed = [System.Collections.Generic.List[string]]::new()

& (Join-Path $PSScriptRoot '../panel/build-panel.ps1') -Driver
$driver = Join-Path $root 'dist/try/obs_driver.dll'

Write-Host "== OBS $version, portable"
$zip = Join-Path $work 'obs.zip'
curl.exe --fail --location --silent --show-error --retry 3 --retry-all-errors --max-time 900 -o $zip "https://github.com/obsproject/obs-studio/releases/download/$version/OBS-Studio-$version-Windows-x64.zip"
if ($LASTEXITCODE -ne 0) { throw "the download of OBS ended with exit code $LASTEXITCODE" }
if ((Get-FileHash -Algorithm SHA256 $zip).Hash -ne $sha256) { throw 'the OBS zip does not have the pinned SHA-256' }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$obs = Join-Path $work 'obs'
[System.IO.Compression.ZipFile]::ExtractToDirectory($zip, $obs)
$bin = Join-Path $obs 'bin/64bit'
New-Item -ItemType File -Path (Join-Path $obs 'portable_mode.txt') | Out-Null

$built = @(Get-ChildItem -Path $dist -Filter "$name-*windows-x64.zip")
if ($built.Count -ne 1) { throw "expected one built zip of $name in $dist, found $($built.Count)" }
$plugins = Join-Path $obs 'plugins'
New-Item -ItemType Directory -Force -Path $plugins | Out-Null
[System.IO.Compression.ZipFile]::ExtractToDirectory($built[0].FullName, $plugins)
$panel = Join-Path $plugins "$name/$name-panel.dll"
if (-not (Test-Path $panel)) { throw "the built zip has no $name-panel.dll" }
New-Item -ItemType Directory -Force -Path (Join-Path $plugins 'obs_driver') | Out-Null
Copy-Item $driver (Join-Path $plugins 'obs_driver/obs_driver.dll')

# no first-run wizard, no update check
$config = Join-Path $obs 'config/obs-studio'
New-Item -ItemType Directory -Force -Path $config | Out-Null
[System.IO.File]::WriteAllLines((Join-Path $config 'global.ini'), [string[]]@('[General]', 'LastVersion=553648131', 'EnableAutoUpdates=false'))
[System.IO.File]::WriteAllLines((Join-Path $config 'user.ini'), [string[]]@('[General]', 'FirstRun=true'))

function Set-IniValue([string]$Path, [string]$Section, [string]$Key, [string]$Value) {
    $lines = [System.Collections.Generic.List[string]]::new()
    $lines.AddRange([string[]][System.IO.File]::ReadAllLines($Path))
    $at = $lines.IndexOf("[$Section]")
    if ($at -lt 0) {
        $lines.Add("[$Section]")
        $at = $lines.Count - 1
    }
    $i = $at + 1
    while ($i -lt $lines.Count -and -not $lines[$i].StartsWith('[')) {
        if ($lines[$i].StartsWith("$Key=")) { $lines.RemoveAt($i) } else { $i++ }
    }
    $lines.Insert($at + 1, "$Key=$Value")
    [System.IO.File]::WriteAllLines($Path, $lines)
}

function Save-Screen([string]$Path) {
    try {
        Add-Type -AssemblyName System.Windows.Forms, System.Drawing
        $area = [System.Windows.Forms.SystemInformation]::VirtualScreen
        $bitmap = [System.Drawing.Bitmap]::new($area.Width, $area.Height)
        $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
        $graphics.CopyFromScreen($area.Location, [System.Drawing.Point]::Empty, $area.Size)
        $bitmap.Save($Path)
        $graphics.Dispose()
        $bitmap.Dispose()
    } catch {
        Write-Host "no picture of the screen: $_"
    }
}

# Starts OBS, lets the driver work through the script, and checks that it ended well. Returns the lines of the result.
function Invoke-Obs([string]$Run, [string]$Script, [switch]$NoPlugin) {
    Write-Host "== $Run"
    $out = Join-Path $proof $Run
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    $env:NTJ_TRY_DOCK = "$name-panel"
    $env:NTJ_TRY_SCRIPT = $Script
    $env:NTJ_TRY_OUT = $out
    $logs = Join-Path $config 'logs'
    $before = @(if (Test-Path $logs) { Get-ChildItem $logs -File | ForEach-Object Name })
    $process = Start-Process -FilePath (Join-Path $bin 'obs64.exe') -WorkingDirectory $bin -PassThru `
        -ArgumentList '--portable', '--multi', '--disable-updater', '--disable-missing-files-check'
    $null = $process.Handle
    $ended = $process.WaitForExit(180000)
    if (-not $ended) {
        Save-Screen (Join-Path $out 'screen-at-time-limit.png')
        $process.Kill()
        $process.WaitForExit(30000) | Out-Null
    }
    $log = @(Get-ChildItem $logs -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name } | Sort-Object Name)
    $text = ''
    if ($log.Count) {
        Copy-Item $log[-1].FullName (Join-Path $out 'obs-log.txt')
        $text = Get-Content -Raw (Join-Path $out 'obs-log.txt')
    }
    $result = @(Get-Content (Join-Path $out 'result.txt') -ErrorAction SilentlyContinue)
    $result | ForEach-Object { Write-Host "   $_" }
    if (-not $ended) { $failed.Add("${Run}: OBS did not end within 3 minutes") }
    elseif ($process.ExitCode -ne 0) { $failed.Add("${Run}: OBS ended with exit code $($process.ExitCode)") }
    if (-not ($result -contains 'done')) { $failed.Add("${Run}: the steps were not finished") }
    foreach ($line in $result) { if ($line.StartsWith('FAIL')) { $failed.Add("${Run}: $line") } }
    if ($text -notmatch 'Number of memory leaks') { $failed.Add("${Run}: OBS's log has no end line") }
    if (-not $NoPlugin -and $text -notmatch [regex]::Escape("[$name] version ")) { $failed.Add("${Run}: the plugin was not loaded") }
    $crashes = @(Get-ChildItem (Join-Path $config 'crashes') -File -ErrorAction SilentlyContinue)
    if ($crashes.Count) {
        $crashes | ForEach-Object { Copy-Item $_.FullName $out }
        $failed.Add("${Run}: OBS wrote a crash file")
    }
    foreach ($secret in @(Get-Content (Join-Path $case 'secrets.txt') | Where-Object { $_.Trim() })) {
        if ($text.Contains($secret)) { $failed.Add("${Run}: '$secret' is in OBS's log") }
    }
    return [pscustomobject]@{ Result = $result; Log = $text }
}

# -1 when the log has no such line
function Get-Leaks($Run) {
    $line = [regex]::Match($Run.Log, 'Number of memory leaks: (\d+)')
    if ($line.Success) { return [int]$line.Groups[1].Value }
    return -1
}

function Get-Place($Run) {
    $line = @($Run.Result | Where-Object { $_.StartsWith('place: ') })
    if (-not $line.Count) { return $null }
    $place = @{}
    foreach ($pair in $line[0].Substring(7).Split(' ')) {
        $key, $value = $pair.Split('=')
        $place[$key] = [int]$value
    }
    return $place
}

$first = Invoke-Obs 'run1-dark' (Join-Path $case 'run1.txt')
if (-not ($first.Result -match '^dock: .*floating=1 visible=0$')) { $failed.Add('run1: the new dock is not hidden and floating') }
if ($first.Log -notmatch [regex]::Escape("[$name] side panel added")) { $failed.Add('run1: the log has no line for the panel') }

# the second start: light theme, the plugin's settings, and the dock has to be where it was
if (Test-Path (Join-Path $config 'user.ini')) {
    Set-IniValue (Join-Path $config 'user.ini') 'Appearance' 'Theme' 'com.obsproject.Yami.Light'
}
if (Test-Path (Join-Path $case 'profile')) {
    foreach ($folder in @(Get-ChildItem (Join-Path $config 'basic/profiles') -Directory)) {
        Copy-Item (Join-Path $case 'profile/*') $folder.FullName -Recurse -Force
    }
}
if (Test-Path (Join-Path $case 'config')) { Copy-Item (Join-Path $case 'config/*') $config -Recurse -Force }
$second = Invoke-Obs 'run2-light' (Join-Path $case 'run2.txt')
$was = Get-Place $first
$is = Get-Place $second
if (-not $was -or -not $is) {
    $failed.Add('the place of the dock was not written down')
} else {
    if ($is.floating -ne 0 -or $is.visible -ne 1) { $failed.Add('run2: the dock is not docked and visible again') }
    foreach ($key in 'area', 'x', 'y', 'width') {
        if ([math]::Abs($is[$key] - $was[$key]) -gt 4) { $failed.Add("run2: the dock's $key was $($was[$key]) and is $($is[$key])") }
    }
}

# the third start: a file in the place of the panel that is a DLL but not a panel
Copy-Item (Join-Path $bin 'w32-pthreads.dll') $panel -Force
$none = Join-Path $work 'run3.txt'
Set-Content -Path $none -Encoding ascii -Value @('no-dock', 'close')
$third = Invoke-Obs 'run3-no-panel' $none
if ($third.Log -notmatch [regex]::Escape("[$name] side panel not loaded, use the Tools menu")) {
    $failed.Add('run3: the log has no warning about the panel')
}

# the last start: only the test module. With the plugin OBS must not report more memory that was not freed.
Move-Item (Join-Path $plugins $name) (Join-Path $work 'plugin-aside')
$only = Join-Path $work 'run4.txt'
Set-Content -Path $only -Encoding ascii -Value @('close')
$bare = Invoke-Obs 'run4-without-plugin' $only -NoPlugin
$without = Get-Leaks $bare
foreach ($run in @(@('run1', $first), @('run2', $second), @('run3', $third))) {
    $with = Get-Leaks $run[1]
    Write-Host "   memory leaks in $($run[0]): $with, without the plugin: $without"
    if ($without -ge 0 -and $with -gt $without) { $failed.Add("$($run[0]): $with memory leaks, $without without the plugin") }
}

if ($failed.Count) {
    Write-Host '== the panel is NOT proved in OBS'
    $failed | ForEach-Object { Write-Host "FAIL: $_" }
    exit 1
}
Write-Host '== the panel works in OBS'
