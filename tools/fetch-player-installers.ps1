# Fetch all three preserved test hosts by default, or select one with -Player.
# Verified installers stay in the local build directory for offline tests.
param(
    [ValidateSet('All','Winamp295','Winamp3','WasabiPlayer')]
    [string]$Player = 'All',
    [string]$Destination = (Join-Path $PSScriptRoot '..\build-player-installers'),
    [switch]$VerifyOnly
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$packages = [ordered]@{
    Winamp295 = @{
        File = 'winamp295.exe'
        Uri = 'https://w2krepo.somnolescent.net/Audio/winamp295.zip'
        ArchiveHash = '65268e9ef7c0e64e842576721d8425fc149ded9cebee0b800aadc03c085cb4a6'
        Hash = 'ef1423999cbefd4f2a3a98acee2b194a4260268cb4517abda9f12963e866b7e5'
    }
    Winamp3 = @{
        File = 'winamp3_0-full.exe'
        Uri = 'https://web.archive.org/web/20031204221148if_/http://download.nullsoft.com:80/winamp/client/winamp3_0-full.exe'
        Hash = '6a39e2035644eceb1f0893119e4bd5ec0f74166315ef2e1559b30c39eb20429d'
    }
    WasabiPlayer = @{
        File = 'wasabi-sdk499g8.exe'
        Uri = 'https://master.dl.sourceforge.net/project/wasabidev/wasabidev/Wasabi%20SDK%20499g8/wasabi-sdk499g8.exe'
        Hash = '26028ea533c6b2dfd80587d80b1b3a629f2aec91da1b8caf3bf130b39e1c90f8'
    }
}

function Confirm-Hash($path, $expected) {
    if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $expected) {
        throw "SHA-256 mismatch for $path"
    }
}

function Get-Installer($package, $directory) {
    $target = Join-Path $directory $package.File
    if ([IO.File]::Exists($target)) {
        Confirm-Hash $target $package.Hash
    } elseif ($VerifyOnly) {
        throw "Missing installer: $target"
    } else {
        $null = [IO.Directory]::CreateDirectory($directory)
        $temporary = Join-Path $directory ([guid]::NewGuid().ToString('N') + '.tmp')
        $download = if ($package.ArchiveHash) { "$temporary.zip" } else { $temporary }
        try {
            Invoke-WebRequest -UseBasicParsing -Uri $package.Uri -OutFile $download -TimeoutSec 120 -UserAgent 'TangerineStream-TestInstaller/1'
            if ($package.ArchiveHash) {
                Confirm-Hash $download $package.ArchiveHash
                Add-Type -AssemblyName System.IO.Compression.FileSystem
                $archive = [IO.Compression.ZipFile]::OpenRead($download)
                try {
                    $entry = $archive.GetEntry($package.File)
                    [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $temporary)
                } finally { $archive.Dispose() }
            }
            Confirm-Hash $temporary $package.Hash
            try { [IO.File]::Move($temporary, $target) }
            catch [IO.IOException] {
                if (![IO.File]::Exists($target)) { throw }
                Confirm-Hash $target $package.Hash
            }
        } finally {
            [IO.File]::Delete($temporary)
            if ($download -ne $temporary) { [IO.File]::Delete($download) }
        }
    }
    Write-Output "Verified $target"
}

try {
    $directory = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
    foreach ($key in $packages.Keys) {
        if ($Player -eq 'All' -or $Player -eq $key) { Get-Installer $packages[$key] $directory }
    }
} catch {
    [Console]::Error.WriteLine($_.Exception.Message)
    exit 1
}
