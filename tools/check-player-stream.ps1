param([ValidateSet('All','Stream','Recovery','Navidrome','Jump','Layout')][string]$Scenario='All')
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot
. (Join-Path $PSScriptRoot 'screenshots\demo-session.ps1')
$imposter=Join-Path $root 'build-screenshots-mingw32\imposter-navidrome.exe'
$demo=Join-Path $PSScriptRoot 'screenshots\demo.sqlite3'
function Invoke-NativeCheck($arguments,$username,$password) {
    $check=Start-PrivateProcess $imposter $arguments $root $true $true $true
    try {
        $output=$check.StandardOutput.ReadToEndAsync()
        $errors=$check.StandardError.ReadToEndAsync()
        if ($username) {Write-Login $check $username $password}
        if (!$check.WaitForExit(90000)) {throw "Timed out running $arguments."}
        Write-Output $output.Result.TrimEnd()
        if ($check.ExitCode) {throw ("$arguments failed. "+$errors.Result.TrimEnd())}
    } finally {
        if (!$check.HasExited) {$check.Kill(); $check.WaitForExit()}
        $check.Dispose()
    }
}
if ($Scenario -in 'All','Layout') {Invoke-NativeCheck 'check-layout'}
if ($Scenario -eq 'Layout') {return}
if ($Scenario -in 'All','Jump') {Invoke-NativeCheck 'check-jump'}
if ($Scenario -eq 'Jump') {return}
if ($Scenario -in 'All','Recovery') {Invoke-NativeCheck 'check-recovery-view'}
$checkCatalog={
    param($api,$token,$demoUser,$demoPassword)
    if ($Scenario -in 'All','Recovery') {
        Invoke-NativeCheck ('check-recovery '+([uri]$api).Port+$familyFlag) $demoUser $demoPassword
    }
    if ($Scenario -notin 'All','Stream') {return}
    $fixture=Invoke-RestMethod ($api+'/api/pose') -Headers @{'x-nd-authorization'='Bearer '+$token}
    $song=$fixture.queue[0]
    $client=Start-PrivateProcess $imposter ('check-stream '+([uri]$api).Port+$familyFlag) $root $true $true $true
    try {
        Write-Login $client $demoUser $demoPassword @($song.title,$song.id)
        if (!$client.WaitForExit(60000)) {throw 'Timed out reading PCM from the imposter.'}
        if ($client.ExitCode) {throw $client.StandardError.ReadToEnd()}
        $expected=$client.StandardOutput.ReadLine()
        $observed=(Invoke-RestMethod ($api+'/api/lastStream') -Headers @{'x-nd-authorization'='Bearer '+$token}).id
        if (!$expected -or $observed -cne $expected) {throw "Expected stream [$expected], observed [$observed]."}
        Write-Output ("PASS WACUP x86 catalog and PCM stream: "+$client.StandardOutput.ReadLine()+"; ID "+$expected)
    } finally {
        if (!$client.HasExited) {$client.Kill(); $client.WaitForExit()}
        $client.Dispose()
    }
}
foreach ($family in 'IPv4','IPv6') {
    $familyFlag=if ($family -eq 'IPv6') {' --ipv6'} else {''}
    Write-Output "Running $family loopback checks"
    try {
        if ($Scenario -in 'All','Navidrome') {
            Invoke-NativeCheck ('check-navidrome "'+$demo+'"'+$familyFlag) ('demo-'+[guid]::NewGuid().ToString('N')) ([guid]::NewGuid().ToString('N'))
        }
        if ($Scenario -ne 'Navidrome') {
            Invoke-DemoServer $imposter $demo $root $checkCatalog -IPv6:($family -eq 'IPv6')
        }
        Write-Output "PASS $family loopback"
    } catch {throw "$family loopback failed. $($_.Exception.Message)"}
}
