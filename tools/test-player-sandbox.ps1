# Called by test-player-sandbox.bat using Windows PowerShell 5.1.
$ErrorActionPreference = 'Stop'
$box = '/box:TangerineStreamTests'

function Show-Usage {
    @'
test-player-sandbox.bat "prepared directory" relative-entry [arguments ...]

For offline setup on x64 Windows, extract tools\sandboxie-classic-x64.zip
and install its Sandboxie Classic executable. Verify the checkout copy with
tools\update-sandboxie-classic.bat -VerifyOnly. Running the update command
without arguments refreshes the bundle from upstream.

Create a standard Sandboxie Classic or Plus box named TangerineStreamTests.
Reserve it for this runner, enable auto-delete and keep direct access rules off.
The runner erases the box before and after the test. SANDBOXIE_START can
specify the full path to Start.exe for a custom installation.

Supply a test driver (.exe, .bat or .ps1) from the prepared directory.
For UI tests the driver must manage a private desktop and assert the result.
The runner prints PASS or FAIL and returns the driver's exit code.
'@
}

function Clear-TestBox($launcher) {
    foreach ($action in '/terminate', 'delete_sandbox') {
        $process = Start-Process $launcher -ArgumentList $box,$action -Wait -PassThru
        if ($process.ExitCode -ne 0) { throw "Sandboxie $action failed ($($process.ExitCode))." }
    }
}

function Invoke-TestCopy($spec) {
    if (-not (Get-Process -Id $PID).Modules.Where({ $_.ModuleName -eq 'SbieDll.dll' })) {
        throw 'The test worker must run inside Sandboxie.'
    }
    $copy = Join-Path ([IO.Path]::GetTempPath()) ('TangerinePlayer-' + [guid]::NewGuid().ToString('N'))
    $null = New-Item -ItemType Directory -Path $copy
    & robocopy.exe $spec.Source $copy /E /XJ /XA:L /R:0 /W:0 /NFL /NDL /NJH /NJS /NP
    if ($LASTEXITCODE -ge 8) { throw "Copying the test fixture failed ($LASTEXITCODE)." }
    Set-Location -LiteralPath $copy
    $entry = Join-Path $copy $spec.Entry
    $arguments = @($spec.Arguments)
    if ([IO.Path]::GetExtension($entry) -eq '.ps1') {
        & "$PSHOME\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $entry @arguments
    } else {
        & $entry @arguments | Out-Host
    }
    exit $LASTEXITCODE
}

try {
    if ($args.Count -eq 2 -and $args[0] -eq '--worker') {
        Invoke-TestCopy ([Management.Automation.PSSerializer]::Deserialize($args[1]))
    }
    if ($args.Count -eq 1 -and $args[0] -in '/?', '--help') { Show-Usage; exit 0 }
    if ($args.Count -lt 2) { Show-Usage; exit 2 }
    $source = (Get-Item -LiteralPath $args[0]).FullName
    $relative = $args[1]
    if ([IO.Path]::IsPathRooted($relative) -or ($relative -split '[\\/]') -contains '..') {
        throw 'The entry must be relative to the prepared directory.'
    }
    $entry = Get-Item -LiteralPath (Join-Path $source $relative)
    if ($entry.Extension -notin '.bat','.exe','.ps1') { throw 'Expected a .bat, .exe or .ps1 entry.' }
    $launcher = $env:SANDBOXIE_START
    if (!$launcher) {
        $programs = if ($env:ProgramW6432) { $env:ProgramW6432 } else { $env:ProgramFiles }
        $launcher = @('Sandboxie','Sandboxie-Plus') | ForEach-Object {
            Join-Path $programs "$_\Start.exe"
        } | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    }
    if (!$launcher -or !(Test-Path -LiteralPath $launcher -PathType Leaf)) {
        throw 'Sandboxie Start.exe was not found. The offline Classic installer is in tools\sandboxie-classic-x64.zip.'
    }
    $spec = @{ Source = $source; Entry = $relative; Arguments = @($args | Select-Object -Skip 2) }
    $xml = [Management.Automation.PSSerializer]::Serialize($spec)
    # Encode literal arguments for Start.exe's child command line.
    $worker = "& '" + $PSCommandPath.Replace("'","''") + "' --worker '" + $xml.Replace("'","''") + "'"
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($worker))
    $created = $false
    $mutex = [Threading.Mutex]::new($false,'Global\TangerineStreamTestsRunner',[ref]$created)
    try {
        if (!$created) { throw 'Another test runner is using the sandbox.' }
        Clear-TestBox $launcher
        try {
            $command = "$box /wait `"$PSHOME\powershell.exe`" -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $encoded"
            $process = Start-Process $launcher -ArgumentList $command -Wait -PassThru
            $result = $process.ExitCode
        } finally { Clear-TestBox $launcher }
    } finally { $mutex.Dispose() }
    if ($result -eq 0) { Write-Output "PASS $relative" }
    else { [Console]::Error.WriteLine("FAIL $relative (exit $result)") }
    exit $result
} catch {
    [Console]::Error.WriteLine("FAIL $($_.Exception.Message)")
    exit 1
}
