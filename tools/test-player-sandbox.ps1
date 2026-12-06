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
Reserve it for this runner, turn off automatic deletion and keep direct access rules off.
The runner erases the box before and after the test. SANDBOXIE_START can
specify the full path to Start.exe for a custom installation.

Supply a test driver (.exe, .bat or .ps1) from the prepared directory.
For UI tests the driver must manage a private desktop and assert the result.
The runner prints PASS or FAIL and returns the driver's exit code.
'@
}

function Clear-TestBox($launcher) {
    foreach ($action in '/terminate', 'delete_sandbox_silent_phase1', 'delete_sandbox_silent_phase2') {
        $process = Start-Process $launcher -ArgumentList $box,'/silent',$action -WindowStyle Hidden -Wait -PassThru
        if ($process.ExitCode -ne 0) { throw "Sandboxie $action failed ($($process.ExitCode))." }
    }
}

function Copy-TestDirectory([IO.DirectoryInfo]$source,[IO.DirectoryInfo]$destination) {
    foreach ($item in $source.EnumerateFileSystemInfos()) {
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { continue }
        if ($item -is [IO.DirectoryInfo]) {
            Copy-TestDirectory $item ($destination.CreateSubdirectory($item.Name))
        } else {
            $null = $item.CopyTo((Join-Path $destination.FullName $item.Name))
        }
    }
}

function Invoke-TestCopy($spec) {
    if (-not (Get-Process -Id $PID).Modules.Where({ $_.ModuleName -eq 'SbieDll.dll' })) {
        throw 'The test worker must run inside Sandboxie.'
    }
    $copy = Join-Path ([IO.Path]::GetTempPath()) ('TangerinePlayer-' + [guid]::NewGuid().ToString('N'))
    Copy-TestDirectory ([IO.DirectoryInfo]$spec.Source) ([IO.Directory]::CreateDirectory($copy))
    Set-Location -LiteralPath $copy
    $entry = Join-Path $copy $spec.Entry
    $arguments = @($spec.Arguments)
    if (![IO.File]::Exists($entry)) { throw "Missing test driver in sandbox copy: $entry" }
    # Windows PowerShell wraps native stderr in ErrorRecord objects. Forward
    # those records and let the driver's exit code determine the test result.
    $ErrorActionPreference = 'Continue'
    if ([IO.Path]::GetExtension($entry) -eq '.ps1') {
        & "$PSHOME\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $entry @arguments 2>&1 | ForEach-Object { $report.WriteLine($_) }
    } else {
        & $entry @arguments 2>&1 | ForEach-Object { $report.WriteLine($_) }
    }
    exit $LASTEXITCODE
}

try {
    if ($args.Count -eq 2 -and $args[0] -eq '--worker') {
        $spec = [Management.Automation.PSSerializer]::Deserialize($args[1])
        $client = [Net.Sockets.TcpClient]::new('127.0.0.1', $spec.Port)
        $report = [IO.StreamWriter]::new($client.GetStream())
        $report.AutoFlush = $true
        $report.WriteLine($spec.Token)
        try { Invoke-TestCopy $spec }
        catch { $report.WriteLine($_.Exception.Message); exit 1 }
        finally { $report.Dispose(); $client.Dispose() }
    }
    if ($args.Count -eq 1 -and $args[0] -in '/?', '--help') { Show-Usage; exit 0 }
    if ($args.Count -lt 2) { Show-Usage; exit 2 }
    $source = (Get-Item -LiteralPath $args[0]).FullName
    $relative = $args[1]
    if ([IO.Path]::IsPathRooted($relative) -or ($relative -split '[\\/]') -contains '..') {
        throw 'The entry must be relative to the prepared directory.'
    }
    if ([IO.Path]::GetExtension($relative) -notin '.bat','.exe','.ps1') { throw 'Expected a .bat, .exe or .ps1 entry.' }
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
    $created = $false
    $mutex = [Threading.Mutex]::new($false,'Global\TangerineStreamTestsRunner',[ref]$created)
    try {
        if (!$created) { throw 'Another test runner is using the sandbox.' }
        Clear-TestBox $launcher
        $listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback,0)
        try {
            $listener.Start()
            $spec.Port = $listener.LocalEndpoint.Port
            $spec.Token = [guid]::NewGuid().ToString('N')
            $xml = [Management.Automation.PSSerializer]::Serialize($spec)
            $worker = "& '" + $PSCommandPath.Replace("'","''") + "' --worker '" + $xml.Replace("'","''") + "'; exit `$LASTEXITCODE"
            $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($worker))
            $command = "$box /silent /hide_window /wait `"$PSHOME\powershell.exe`" -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $encoded"
            $process = Start-Process $launcher -ArgumentList $command -PassThru -WindowStyle Hidden
            $timer = [Diagnostics.Stopwatch]::StartNew()
            while (!$listener.Pending() -and !$process.HasExited -and $timer.Elapsed.TotalSeconds -lt 60) { Start-Sleep -Milliseconds 100 }
            if (!$listener.Pending()) { throw 'Sandbox worker failed to connect to the test runner.' }
            $peer = $listener.AcceptTcpClient()
            $reader = [IO.StreamReader]::new($peer.GetStream())
            try {
                $peer.ReceiveTimeout = 300000
                if ($reader.ReadLine() -ne $spec.Token) { throw 'Unexpected sandbox report connection.' }
                while ($null -ne ($line = $reader.ReadLine())) { Write-Output $line }
            } finally { $reader.Dispose(); $peer.Dispose() }
            if (!$process.WaitForExit(30000)) { throw 'Sandbox worker failed to exit.' }
            $result = $process.ExitCode
        } finally { $listener.Stop(); Clear-TestBox $launcher }
    } finally { $mutex.Dispose() }
    if ($result -eq 0) { Write-Output "PASS $relative" }
    else { [Console]::Error.WriteLine("FAIL $relative (exit $result)") }
    exit $result
} catch {
    [Console]::Error.WriteLine("FAIL $($_.Exception.Message)")
    exit 1
}
