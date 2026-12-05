# Maintenance command. Only an explicit update contacts the release server.
[CmdletBinding()]
param([switch]$VerifyOnly)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$bundle = Join-Path $PSScriptRoot 'sandboxie-classic-x64.zip'
$work = [IO.Directory]::CreateDirectory((Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString('N'))))
$candidate = "$bundle.$([guid]::NewGuid().ToString('N')).tmp"

function Test-Bundle($path) {
    $check = Join-Path $work.FullName 'verify'
    [IO.Compression.ZipFile]::ExtractToDirectory($path, $check)
    $pin = Get-Content -Raw -LiteralPath (Join-Path $check 'release.json') | ConvertFrom-Json
    foreach ($file in $pin.files) {
        $actual = (Get-FileHash -LiteralPath (Join-Path $check $file.name)).Hash
        if ($actual -ne $file.sha256) { throw "Incorrect SHA-256 for $($file.name)." }
    }
    Write-Output "Verified Sandboxie Classic $($pin.version) x64 ($($pin.commit))."
}

try {
    if ($VerifyOnly) { Test-Bundle $bundle; return }
    $repo = 'sandboxie-plus/Sandboxie'
    $api = "https://api.github.com/repos/$repo"
    $release = Invoke-RestMethod "$api/releases/latest"
    $installers = @($release.assets | Where-Object { $_.name -match '^Sandboxie-Classic-x64-v[0-9.]+\.exe$' })
    if ($installers.Count -ne 1) { throw 'Expected one x64 Classic installer in the latest stable release.' }
    $installer = $installers[0]
    if ($installer.digest -notmatch '^sha256:([a-fA-F0-9]{64})$') { throw 'Missing release asset SHA-256.' }
    $expected = $Matches[1]
    $commit = (Invoke-RestMethod "$api/commits/$($release.tag_name)").sha
    if ($commit -notmatch '^[0-9a-f]{40}$') { throw 'Could not resolve the release commit.' }
    $stage = [IO.Directory]::CreateDirectory((Join-Path $work.FullName 'package')).FullName
    $source = "https://codeload.github.com/$repo/tar.gz/$commit"
    $raw = "https://raw.githubusercontent.com/$repo/$commit"
    $downloads = [ordered]@{}
    $downloads[$installer.name] = $installer.browser_download_url
    $downloads['source.tar.gz'] = $source
    $downloads['COPYING'] = "$raw/LICENSE.Classic"
    $downloads['NOTICE'] = "$raw/Sandboxie/install/LICENSE.TXT"
    $files = foreach ($name in $downloads.Keys) {
        $path = Join-Path $stage $name
        Invoke-WebRequest -UseBasicParsing $downloads[$name] -OutFile $path
        $hash = (Get-FileHash -LiteralPath $path).Hash.ToLowerInvariant()
        if ($name -eq $installer.name -and $hash -ne $expected) { throw 'Installer differs from its published digest.' }
        [ordered]@{name=$name; sha256=$hash; url=$downloads[$name]}
    }
    $pin = [ordered]@{version=($installer.name -replace '^.*-v|\.exe$',''); tag=$release.tag_name; commit=$commit; files=$files}
    $manifest = $pin | ConvertTo-Json -Depth 4
    $pinPath = Join-Path $stage 'release.json'
    [IO.File]::WriteAllText($pinPath, $manifest)
    if ([IO.File]::Exists($bundle)) {
        Test-Bundle $bundle
        $old = Join-Path $work.FullName 'verify/release.json'
        if ([IO.File]::ReadAllText($old) -eq $manifest) { return }
        [IO.Directory]::Move((Split-Path $old), (Join-Path $work.FullName 'previous'))
    }
    [IO.Compression.ZipFile]::CreateFromDirectory($stage, $candidate, [IO.Compression.CompressionLevel]::NoCompression, $false)
    Test-Bundle $candidate
    if ([IO.File]::Exists($bundle)) { [IO.File]::Replace($candidate, $bundle, [NullString]::Value) }
    else { [IO.File]::Move($candidate, $bundle) }
} finally {
    [IO.File]::Delete($candidate)
    if ($work.Parent.FullName -eq [IO.Path]::GetTempPath().TrimEnd('\') -and $work.Name -match '^[0-9a-f]{32}$') {
        $work.Delete($true)
    }
}
