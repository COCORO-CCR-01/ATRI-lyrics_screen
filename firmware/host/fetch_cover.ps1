# 通过 Windows 媒体会话拿当前歌曲名，再从 iTunes 取封面（不截图）
param([int]$Size = 160)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$OutputEncoding = [System.Text.Encoding]::UTF8
Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Runtime.WindowsRuntime
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Await($task, $type) {
    $m = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
        $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and
        $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
    })[0]
    $t = $m.MakeGenericMethod($type).Invoke($null, @($task))
    $t.Wait(-1) | Out-Null
    $t.Result
}

function Get-Track {
    [void][Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager, Windows.Media.Control, ContentType=WindowsRuntime]
    $mgr = Await ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager]::RequestAsync()) ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager])
    foreach ($s in $mgr.GetSessions()) {
        $p = Await ($s.TryGetMediaPropertiesAsync()) ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties])
        if ($p.Title) {
            return [pscustomobject]@{ Title = $p.Title; Artist = $p.Artist; App = $s.SourceAppUserModelId; Session = $s }
        }
    }
    return $null
}

function To-Rgb565($bmp) {
    $w = $bmp.Width; $h = $bmp.Height
    $rect = New-Object System.Drawing.Rectangle 0, 0, $w, $h
    $bd = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $bytes = New-Object byte[] ($bd.Stride * $h)
    [System.Runtime.InteropServices.Marshal]::Copy($bd.Scan0, $bytes, 0, $bytes.Length)
    $bmp.UnlockBits($bd)
    $out = New-Object byte[] ($w * $h * 2)
    $o = 0
    for ($y = 0; $y -lt $h; $y++) {
        $row = $y * $bd.Stride
        for ($x = 0; $x -lt $w; $x++) {
            $i = $row + $x * 3
            $b = [int]$bytes[$i]; $g = [int]$bytes[$i+1]; $r = [int]$bytes[$i+2]
            $v = (($r -shr 3) -shl 11) -bor (($g -shr 2) -shl 5) -bor ($b -shr 3)
            $out[$o] = [byte]($v -band 0xFF); $o++
            $out[$o] = [byte](($v -shr 8) -band 0xFF); $o++
        }
    }
    return [Convert]::ToBase64String($out)
}

$track = Get-Track
if ($null -eq $track) { Write-Output "ERR=no session"; exit }
Write-Output ("TITLE=" + $track.Title)
Write-Output ("ARTIST=" + $track.Artist)
try {
    $pi = $track.Session.GetPlaybackInfo()
    Write-Output ("STATE=" + [int]$pi.PlaybackStatus)
    $tl = $track.Session.GetTimelineProperties()
    Write-Output ("POS=" + [int]$tl.Position.TotalSeconds)
    Write-Output ("DUR=" + [int]$tl.EndTime.TotalSeconds)
} catch { }

$term = $track.Title
if ($track.Artist) { $term = $track.Artist + " " + $term }
$uri = "https://itunes.apple.com/search?term=" + [uri]::EscapeDataString($term) + "&limit=1&entity=song"
try {
    $res = Invoke-RestMethod -Uri $uri -TimeoutSec 10
} catch {
    Write-Output ("ERR=itunes " + $_.Exception.Message); exit
}
if ($res.resultCount -lt 1) {
    # 去掉 "Artist - " 前缀再试
    $simple = $track.Title -replace '^.*?\s-\s', ''
    $uri2 = "https://itunes.apple.com/search?term=" + [uri]::EscapeDataString($simple) + "&limit=1&entity=song"
    try { $res = Invoke-RestMethod -Uri $uri2 -TimeoutSec 10 } catch { Write-Output "ERR=itunes2"; exit }
}
if ($res.resultCount -lt 1) { Write-Output "ERR=not found"; exit }

$art = $res.results[0].artworkUrl100
if (-not $art) { Write-Output "ERR=no artwork"; exit }
$big = $art -replace '100x100bb', '600x600bb'
Write-Output ("ART=" + $big)

try {
    $wc = New-Object System.Net.WebClient
    $data = $wc.DownloadData($big)
    $ms = New-Object System.IO.MemoryStream(,$data)
    $src = [System.Drawing.Image]::FromStream($ms)
    $bmp = New-Object System.Drawing.Bitmap $Size, $Size
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.DrawImage($src, 0, 0, $Size, $Size)
    $g.Dispose(); $src.Dispose(); $ms.Dispose()
    Write-Output ("DATA=" + (To-Rgb565 $bmp))
    $bmp.Dispose()
} catch {
    Write-Output ("ERR=download " + $_.Exception.Message)
}
