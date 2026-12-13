function Start-PrivateProcess($file,$arguments,$directory,[bool]$stdin=$false,[bool]$stdout=$false,[bool]$stderr=$false) {
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = $file
    $info.Arguments = $arguments
    $info.WorkingDirectory = $directory
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardInput = $stdin
    $info.RedirectStandardOutput = $stdout
    $info.RedirectStandardError = $stderr
    if ($stdout) {$info.StandardOutputEncoding=[Text.Encoding]::UTF8}
    if ($stderr) {$info.StandardErrorEncoding=[Text.Encoding]::UTF8}
    return [Diagnostics.Process]::Start($info)
}
function Write-Login($process,$username,$password,[string[]]$fields=@()) {
    $stream = $process.StandardInput.BaseStream
    $nl = [Environment]::NewLine
    $bytes = [Text.Encoding]::UTF8.GetBytes(((@($username,$password)+$fields) -join $nl) + $nl)
    try { $stream.Write($bytes,0,$bytes.Length); $stream.Flush() }
    finally { [Array]::Clear($bytes,0,$bytes.Length); $process.StandardInput.Close() }
}
function Invoke-DemoServer($imposter,$demo,$directory,[scriptblock]$runScenario,[switch]$IPv6,[switch]$MultipleLibraries,[switch]$Gallery) {
    $arguments='serve "'+$demo+'"'
    if ($Gallery) {$arguments='serve-gallery "'+$demo+'"'}
    if ($MultipleLibraries) {$arguments='serve-libraries "'+$demo+'"'}
    if ($IPv6) {$arguments+=' --ipv6'}
    $server = Start-PrivateProcess $imposter $arguments $directory $true $true
    try {
        $demoUser = 'demo-'+[guid]::NewGuid().ToString('N')
        $demoPassword = [guid]::NewGuid().ToString('N')
        Write-Login $server $demoUser $demoPassword
        $line = $server.StandardOutput.ReadLineAsync()
        if (!$line.Wait(10000) -or $line.Result -notmatch '^\d+$') {throw 'The demo server did not provide a loopback port.'}
        $address=if ($IPv6) {'[::1]'} else {'127.0.0.1'}
        $api = 'http://'+$address+':'+$line.Result
        $login = @{username=$demoUser;password=$demoPassword}|ConvertTo-Json
        $token = (Invoke-RestMethod -Method Post -Uri ($api+'/auth/login') -ContentType 'application/json' -Body $login).token
        & $runScenario $api $token $demoUser $demoPassword
    } finally {
        if (!$server.HasExited) {$server.Kill(); $server.WaitForExit()}
        $server.Dispose()
    }
}
