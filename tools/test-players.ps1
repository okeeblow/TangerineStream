# test-players.bat runs the x86 Jump, recovery, Navidrome, and PCM stream
# checks with the project build tools, loopback HTTP, and disposable profiles.
# The optional full-player Playback scenario also needs Sandboxie Classic, the pinned x86 installer and matching archives
# (-Installer and -Components). It aborts before player launch if the sandbox
# maps the private desktop worker onto a different Windows desktop.
param(
    [ValidateSet('WACUP-x86')][string]$Player = 'WACUP-x86',
    [ValidateSet('All','Stream','Recovery','Navidrome','Jump','Layout','Playback')][string]$Scenario = 'All',
    [string]$Installer = "$env:APPDATA\WACUP\Updates\WACUP_Preview_v1_99_59_25724_x86.exe",
    [string]$Components = "$env:LOCALAPPDATA\WACUP"
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
if (!$env:TANGERINE_BUILD_ROOT) {$env:TANGERINE_BUILD_ROOT=Join-Path ($root+'-scratch') 'test-players'}
$scratch=[IO.Directory]::CreateDirectory($env:TANGERINE_BUILD_ROOT)
$env:TANGERINE_BUILD_ROOT=$scratch.FullName
$kit=$scratch.CreateSubdirectory('TangerineTestKit-'+[guid]::NewGuid().ToString('N'))
$buildLock=$null
try {
    if ($Scenario -eq 'Playback') {
        if ((Get-FileHash -LiteralPath $Installer).Hash -ne '1d0809ddc711dbc01cb27897de29445622c455ac7739c519672f2b11f935f0d0') {
            throw 'Expected the WACUP x86 preview installer for build 25724.'
        }
        $packages = $kit.CreateSubdirectory('packages').FullName
        Copy-Item -LiteralPath $Installer -Destination (Join-Path $packages 'wacup-x86.exe')
        foreach ($name in 'winamp_5666_full_redux_files.7z','wacup_default_modern_skins.7z') {
            Copy-Item -LiteralPath (Join-Path $Components $name) -Destination $packages
        }
    }
    $build = 'build-screenshots-mingw32'
    $target = $kit.CreateSubdirectory($build).FullName
    $env:WACUP_PLUGINS_DIR = $target
    # CMake embeds this run's plug-in destination in its shared build tree.
    $lockPath=Join-Path $scratch.FullName 'test-players-build.lock'
    $wait=[Diagnostics.Stopwatch]::StartNew()
    while (!$buildLock) {
        try {$buildLock=[IO.File]::Open($lockPath,'OpenOrCreate','ReadWrite','None')}
        catch [IO.IOException] {
            if (($_.Exception.HResult -band 0xffff) -ne 32 -or $wait.Elapsed.TotalMinutes -ge 10) {throw}
            Start-Sleep -Milliseconds 250
        }
    }
    if ($Scenario -eq 'Playback') {
        & (Join-Path $root 'build.bat') msys2 --screenshot-host --no-pause
        if ($LASTEXITCODE) {throw 'Could not build the WACUP x86 screenshot host.'}
    }
    & (Join-Path $root 'build-and-install.bat') msys2 --screenshots --no-pause
    if ($LASTEXITCODE) {throw 'Could not install the x86 plug-ins in the test kit.'}
    $helpers=@('imposter-navidrome.exe')
    $fixtureFiles=@('demo.sqlite3','demo-session.ps1')
    if ($Scenario -eq 'Playback') {
        $helpers+='screenshot-host.exe','out_screenshot.dll'
        $fixtureFiles+='WindowControls.cs'
    }
    foreach ($name in $helpers) {
        Copy-Item -LiteralPath (Join-Path $scratch.FullName "$build\$name") -Destination $target
    }
    $buildLock.Dispose()
    $buildLock=$null
    $fixtures = $kit.CreateSubdirectory('tools\screenshots').FullName
    foreach ($name in $fixtureFiles) {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot "screenshots\$name") -Destination $fixtures
    }
    if ($Scenario -eq 'Playback') {
        Copy-Item -LiteralPath (Join-Path $root 'regenerate-screenshots.bat') -Destination $kit.FullName
        & (Join-Path $PSScriptRoot 'test-player-sandbox.bat') $kit.FullName regenerate-screenshots.bat WACUP playback-test --no-pause
    } else {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'check-player-stream.ps1') -Destination (Join-Path $kit.FullName 'tools')
        $env:TEMP=$kit.CreateSubdirectory('temp').FullName
        $env:TMP=$env:TEMP
        $env:APPDATA=$kit.CreateSubdirectory('roaming').FullName
        $env:LOCALAPPDATA=$kit.CreateSubdirectory('local').FullName
        & (Join-Path $kit.FullName 'tools\check-player-stream.ps1') -Scenario $Scenario
        exit 0
    }
    exit $LASTEXITCODE
} catch {
    [Console]::Error.WriteLine("FAIL $Player ${Scenario}: $($_.Exception.Message)")
    exit 1
} finally {
    if ($buildLock) {$buildLock.Dispose()}
    if ($kit.Parent.FullName -eq $scratch.FullName -and $kit.Name -match '^TangerineTestKit-[0-9a-f]{32}$') {
        $kit.Delete($true)
    }
}
