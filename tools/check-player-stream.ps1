$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot
. (Join-Path $PSScriptRoot 'screenshots\demo-session.ps1')
$imposter=Join-Path $root 'build-screenshots-mingw32\imposter-navidrome.exe'
$demo=Join-Path $PSScriptRoot 'screenshots\demo.sqlite3'
Invoke-DemoServer $imposter $demo $root {
    param($api,$token,$demoUser,$demoPassword)
    $fixture=Invoke-RestMethod ($api+'/api/pose') -Headers @{'x-nd-authorization'='Bearer '+$token}
    $song=$fixture.queue[0]
    $client=Start-PrivateProcess $imposter ('check-stream '+([uri]$api).Port) $root $true $true $true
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
