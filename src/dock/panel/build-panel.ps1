# Builds the side panel on Windows: with Microsoft's compiler (toolset 14.44, as OBS 33 is built) against the Qt
# package that OBS itself is built with, then runs the tests of the panel. Nothing of Qt is in the result.
#
#   pwsh src/dock/panel/build-panel.ps1          dist/panel/<plugin>-panel.dll, pictures in dist/panel-pictures
#   pwsh src/dock/panel/build-panel.ps1 -Driver  only dist/try/obs_driver.dll, the test module of try-in-obs.ps1
param([switch]$Driver)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# obs-deps: the Qt that OBS 33.0.3 is built with (CMakePresets.json of OBS)
$QtDate = '2026-10-23'
$QtSha256 = '78cd7a138464bb6edcdd3b85fcd63a5a7c69e369629963f3bc395bab74fb3f47'
$QtUrl = "https://github.com/obsproject/obs-deps/releases/download/$QtDate/windows-deps-qt6-$QtDate-x64.zip"
$Toolset = '14.44'
$CompilerVersion = '19.44'

function Invoke-Native([string]$What, [scriptblock]$Command) {
    & $Command
    if ($LASTEXITCODE -ne 0) { throw "$What ended with exit code $LASTEXITCODE" }
}

$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$name = (Select-String -Path (Join-Path $root 'CMakeLists.txt') -Pattern '^project\(([A-Za-z0-9_-]+) VERSION').Matches[0].Groups[1].Value
$base = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [System.IO.Path]::GetTempPath() }
$work = Join-Path $base ("ntj-panel-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null

Write-Host "== the Qt package of $QtDate"
$zip = Join-Path $work 'qt6.zip'
Invoke-Native 'the download of Qt' { curl.exe --fail --location --silent --show-error --retry 3 --retry-all-errors --max-time 900 -o $zip $QtUrl }
$hash = (Get-FileHash -Algorithm SHA256 $zip).Hash
if ($hash -ne $QtSha256) { throw "the Qt package has SHA-256 $hash, expected $QtSha256" }
$qt = Join-Path $work 'qt'
New-Item -ItemType Directory -Path $qt | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem
$inside = [System.IO.Path]::GetFullPath($qt) + [System.IO.Path]::DirectorySeparatorChar
$archive = [System.IO.Compression.ZipFile]::OpenRead($zip)
try {
    foreach ($entry in $archive.Entries) {
        if ($entry.FullName.EndsWith('/') -or $entry.FullName -like '*.pdb' -or $entry.FullName -like 'doc/*') { continue }
        $to = [System.IO.Path]::GetFullPath((Join-Path $qt $entry.FullName))
        if (-not $to.StartsWith($inside, [System.StringComparison]::OrdinalIgnoreCase)) {
            throw "the Qt package has a path that leaves its folder: $($entry.FullName)"
        }
        [System.IO.Directory]::CreateDirectory([System.IO.Path]::GetDirectoryName($to)) | Out-Null
        [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $to, $true)
    }
} finally {
    $archive.Dispose()
}

Write-Host "== Microsoft's compiler, toolset $Toolset"
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
# Visual Studio 2022 first: toolset 14.44 is its own, and a newer Visual Studio beside it may not have it
$vs = & $vswhere -latest -products * -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath }
if (-not $vs) { throw 'no Visual Studio with the C++ tools on this machine' }
$bat = Join-Path $work 'vcvars.cmd'
Set-Content -Path $bat -Encoding ascii -Value @(
    '@echo off',
    "call `"$vs\VC\Auxiliary\Build\vcvars64.bat`" -vcvars_ver=$Toolset >nul",
    'if errorlevel 1 exit /b 1',
    'set')
$environment = & cmd.exe /c $bat
if ($LASTEXITCODE -ne 0) { throw "Visual Studio has no toolset $Toolset (MSVC $CompilerVersion), which OBS 33 is built with" }
foreach ($line in $environment) {
    if ($line -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
$banner = (cmd.exe /c 'cl 2>&1') -join "`n"
if ($banner -notmatch "Version $([regex]::Escape($CompilerVersion))\.") {
    throw "the compiler is not MSVC $CompilerVersion (toolset $Toolset): $banner"
}
Write-Host ($banner -split "`n")[0]

$build = Join-Path $work 'build'
$configure = @('-S', (Join-Path $root 'src/dock/panel'), '-B', $build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=RelWithDebInfo',
    "-DCMAKE_PREFIX_PATH=$qt", "-DNTJ_PANEL_NAME=$name-panel")

if ($Driver) {
    Invoke-Native 'cmake' { cmake @configure '-DNTJ_PANEL_TRY_DRIVER=ON' }
    Invoke-Native 'the build of the test module' { cmake --build $build --target obs_driver }
    $out = Join-Path $root 'dist/try'
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    Copy-Item (Join-Path $build 'obs_driver.dll') $out
    return
}

Invoke-Native 'cmake' { cmake @configure '-DNTJ_PANEL_TESTS=ON' }
Invoke-Native 'the build of the panel' { cmake --build $build }
$dll = Join-Path $build "$name-panel.dll"

Write-Host '== exports and imports of the panel'
$exports = @(& dumpbin.exe /nologo /exports $dll |
    ForEach-Object { if ($_ -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]{8}\s+(\S+)') { $Matches[1] } }) | Sort-Object
Write-Host "exports: $($exports -join ' ')"
if (($exports -join ' ') -cne 'ntj_panel_abi ntj_panel_create ntj_panel_detach') { throw 'the panel does not export exactly its three functions' }
$imports = @(& dumpbin.exe /nologo /dependents $dll | ForEach-Object { if ($_ -match '^\s+(\S+\.dll)\s*$') { $Matches[1] } })
Write-Host "imports: $($imports -join ' ')"
$allowed = '^(Qt6Core|Qt6Gui|Qt6Widgets|KERNEL32|USER32|MSVCP140(_[A-Z0-9_]+)?|VCRUNTIME140(_\d+)?|api-ms-win-crt-[a-z0-9-]+)\.dll$'
$other = @($imports | Where-Object { $_ -notmatch $allowed })
if ($other.Count -or -not ($imports -contains 'Qt6Widgets.dll')) { throw "unexpected imports: $($other -join ' ')" }

Write-Host '== tests of the panel with the Qt of the package'
$env:PATH = "$qt\bin;$env:PATH"
$env:QT_PLUGIN_PATH = "$qt\plugins"
Invoke-Native 'panel_text_test' { & (Join-Path $build 'panel_text_test.exe') }
$pictures = Join-Path $root 'dist/panel-pictures'
New-Item -ItemType Directory -Force -Path $pictures | Out-Null
$test = Start-Process -FilePath (Join-Path $build 'panel_test.exe') -ArgumentList "`"$pictures`"" -PassThru -NoNewWindow
$null = $test.Handle # without this the exit code is not there afterwards
if (-not $test.WaitForExit(240000)) {
    $test.Kill()
    throw 'panel_test does not end'
}
if ($test.ExitCode -ne 0) { throw "panel_test ended with exit code $($test.ExitCode)" }

$out = Join-Path $root 'dist/panel'
New-Item -ItemType Directory -Force -Path $out | Out-Null
Copy-Item $dll $out
Get-FileHash -Algorithm SHA256 (Join-Path $out "$name-panel.dll") | ForEach-Object { Write-Host "$($_.Hash)  $name-panel.dll" }
