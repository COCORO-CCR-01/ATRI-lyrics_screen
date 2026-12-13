$ErrorActionPreference = "Continue"
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)

Add-Type -AssemblyName System.Runtime.WindowsRuntime
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes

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

$root = [System.Windows.Automation.AutomationElement]::RootElement
$textCond = New-Object System.Windows.Automation.PropertyCondition(
    [System.Windows.Automation.AutomationElement]::ControlTypeProperty,
    [System.Windows.Automation.ControlType]::Text)

function Parse-Time([string]$text) {
    $parts = $text.Split(":")
    $sec = 0
    foreach ($p in $parts) { $sec = $sec * 60 + [int]$p }
    return $sec
}

while ($true) {
    $state = 0
    $pos = 0
    $dur = 0
    $title = ""

    try {
        $session = $null
        foreach ($s in $mgr.GetSessions()) {
            $p = Await ($s.TryGetMediaPropertiesAsync()) ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties])
            if ($p.Title) {
                $session = $s
                $title = $p.Title
                break
            }
        }
        if ($null -ne $session) {
            $state = [int]$session.GetPlaybackInfo().PlaybackStatus
            $tl = $session.GetTimelineProperties()
            $pos = [math]::Round($tl.Position.TotalSeconds, 2)
            $dur = [math]::Round($tl.EndTime.TotalSeconds, 2)
        }
    } catch { }

    # 网页播放器的 SMTC 位置不前进，改读页面上的时间文本（会随拖动/切歌实时变化）
    try {
        $wins = $root.FindAll([System.Windows.Automation.TreeScope]::Children,
            [System.Windows.Automation.Condition]::TrueCondition)
        $win = $null
        foreach ($w in $wins) {
            $n = $w.Current.Name
            if ($n -like "*GD Studio*" -or $n -like "GD*") { $win = $w; break }
        }
        if ($null -ne $win) {
            $texts = $win.FindAll([System.Windows.Automation.TreeScope]::Descendants, $textCond)
            $times = @()
            foreach ($e in $texts) {
                $n = $e.Current.Name
                if ($n -match '^\d{1,2}(:\d{2}){1,2}$') { $times += $n }
            }
            if ($times.Count -ge 2) {
                $pos = Parse-Time $times[0]
                $dur = Parse-Time $times[$times.Count - 1]
            }
        }
    } catch { }

    $title = $title -replace "[\t\r\n]", " "
    [Console]::WriteLine("S=$state P=$pos D=$dur T=$title")
    Start-Sleep -Milliseconds 900
}
