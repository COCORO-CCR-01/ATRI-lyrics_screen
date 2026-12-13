# 读取 Windows 媒体会话（SMTC）信息与封面缩略图
# 用 Windows PowerShell 5.1 运行（支持 WinRT）
param(
    [string]$SaveThumb = ""
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.Runtime.WindowsRuntime

$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and
    $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
})[0]

function Await($WinRtTask, $ResultType) {
    $asTask = $asTaskGeneric.MakeGenericMethod($ResultType)
    $netTask = $asTask.Invoke($null, @($WinRtTask))
    $netTask.Wait(-1) | Out-Null
    $netTask.Result
}

[void][Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager, Windows.Media.Control, ContentType=WindowsRuntime]
[void][Windows.Storage.Streams.DataReader, Windows.Storage.Streams, ContentType=WindowsRuntime]

$mgr = Await ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager]::RequestAsync()) ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager])
$sessions = $mgr.GetSessions()
Write-Output ("sessions=" + $sessions.Count)

foreach ($s in $sessions) {
    try {
        $props = Await ($s.TryGetMediaPropertiesAsync()) ([Windows.Media.Control.GlobalSystemMediaTransportControlsSessionMediaProperties])
        $thumbInfo = "none"
        if ($null -ne $props.Thumbnail) {
            $thumbInfo = "thumb"
        }
        Write-Output ("APP=" + $s.SourceAppUserModelId)
        Write-Output ("TITLE=" + $props.Title)
        Write-Output ("ARTIST=" + $props.Artist)
        Write-Output ("ALBUM=" + $props.AlbumTitle)
        Write-Output ("THUMB=" + $thumbInfo)

        if ($SaveThumb -and $null -ne $props.Thumbnail) {
            $streamRef = $props.Thumbnail
            $stream = Await ($streamRef.OpenReadAsync()) ([Windows.Storage.Streams.IRandomAccessStreamWithContentType])
            $size = [uint32]$stream.Size
            $reader = [Windows.Storage.Streams.DataReader]::new($stream)
            Await ($reader.LoadAsync($size)) ([uint32]) | Out-Null
            $bytes = New-Object byte[] $size
            $reader.ReadBytes($bytes)
            [System.IO.File]::WriteAllBytes($SaveThumb, $bytes)
            Write-Output ("SAVED=" + $SaveThumb + " bytes=" + $size)
            $reader.Dispose()
            $stream.Dispose()
        }
    } catch {
        Write-Output ("ERR=" + $_.Exception.Message)
    }
    Write-Output "----"
}
