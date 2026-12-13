param(
    [ValidateSet("prev", "toggle", "next")]
    [string]$Action = "toggle"
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

Add-Type -AssemblyName System.Runtime.WindowsRuntime

function Await($task, $type) {
    $m = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
        $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and
        $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
    })[0]
    $t = $m.MakeGenericMethod($type).Invoke($null, @($task))
    $t.Wait(-1) | Out-Null
    $t.Result
}

[void][Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager, Windows.Media.Control, ContentType=WindowsRuntime]
$mgr = Await ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager]::RequestAsync()) ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager])

$session = $null
foreach ($s in $mgr.GetSessions()) {
    $p = Await ($s.TryGetMediaPropertiesAsync()) ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties])
    if ($p.Title) { $session = $s; break }
}
if ($null -eq $session) { Write-Output "ERR=no session"; exit }

# Toggle 在部分网页播放器上会返回成功但状态不变，改成显式 Play/Pause
switch ($Action) {
    "prev" {
        $ok = Await ($session.TrySkipPreviousAsync()) ([bool])
    }
    "next" {
        $ok = Await ($session.TrySkipNextAsync()) ([bool])
    }
    "toggle" {
        $state = [int]$session.GetPlaybackInfo().PlaybackStatus
        if ($state -eq 4) {
            $ok = Await ($session.TryPauseAsync()) ([bool])
        } else {
            $ok = Await ($session.TryPlayAsync()) ([bool])
        }
    }
}

Start-Sleep -Milliseconds 250
Write-Output ("OK=" + $ok)
Write-Output ("STATE=" + [int]$session.GetPlaybackInfo().PlaybackStatus)
