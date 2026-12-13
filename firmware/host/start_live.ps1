# 启动真实链路：监听 GD 网页 ws://8616 + 串口桥
# 注意：先关闭 DesktopLyrics.exe，否则 8616 被占用
param(
    [string]$Port = "COM19"
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Start-Process -FilePath "node" -ArgumentList @("server.js") -WorkingDirectory $here
Start-Sleep -Seconds 1
python "$here\serial_bridge.py" --port $Port
