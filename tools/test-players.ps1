# test-players.bat runs the x86 catalog and PCM stream test using the checked-in
# imposter database. MSYS2, the build dependencies, and Sandboxie are required.
# -Scenario Playback also needs the pinned x86 installer and matching archives
# (-Installer and -Components). It aborts before player launch if the sandbox
# maps the private desktop worker onto a different Windows desktop.
param(
    [ValidateSet('WACUP-x86')][string]$Player = 'WACUP-x86',
    [ValidateSet('Stream','Playback')][string]$Scenario = 'Stream',
    [string]$Installer = "$env:APPDATA\WACUP\Updates\WACUP_Preview_v1_99_59_25724_x86.exe",
    [string]$Components = "$env:LOCALAPPDATA\WACUP"
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$kit = [IO.Directory]::CreateDirectory((Join-Path ([IO.Path]::GetTempPath()) ('TangerineTestKit-' + [guid]::NewGuid().ToString('N'))))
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
    & (Join-Path $root 'build.bat') msys2 --screenshots --no-pause
    if ($LASTEXITCODE) {throw 'Could not build the WACUP x86 test tools.'}
    & (Join-Path $root 'build-and-install.bat') msys2 --screenshots --no-pause
    if ($LASTEXITCODE) {throw 'Could not install the x86 plug-ins in the test kit.'}
    foreach ($name in 'imposter-navidrome.exe','screenshot-host.exe','out_screenshot.dll') {
        Copy-Item -LiteralPath (Join-Path $root "$build\$name") -Destination $target
    }
    $fixtures = $kit.CreateSubdirectory('tools\screenshots').FullName
    foreach ($name in 'demo.sqlite3','demo-session.ps1','WindowControls.cs') {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot "screenshots\$name") -Destination $fixtures
    }
    $runner=Join-Path $PSScriptRoot 'test-player-sandbox.bat'
    if ($Scenario -eq 'Playback') {
        Copy-Item -LiteralPath (Join-Path $root 'regenerate-screenshots.bat') -Destination $kit.FullName
        & $runner $kit.FullName regenerate-screenshots.bat WACUP playback-test --no-pause
    } else {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'check-player-stream.ps1') -Destination (Join-Path $kit.FullName 'tools')
        & $runner $kit.FullName 'tools\check-player-stream.ps1'
    }
    exit $LASTEXITCODE
} catch {
    [Console]::Error.WriteLine("FAIL $Player ${Scenario}: $($_.Exception.Message)")
    exit 1
} finally {
    if ($kit.Parent.FullName -eq [IO.Path]::GetTempPath().TrimEnd('\') -and $kit.Name -match '^TangerineTestKit-[0-9a-f]{32}$') {
        $kit.Delete($true)
    }
}
