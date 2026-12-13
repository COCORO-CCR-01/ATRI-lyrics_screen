# 启动 demo：上位机 --demo + 串口桥
param(
    [string]$Port = "COM19"
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Start-Process -FilePath "node" -ArgumentList @("server.js", "--demo") -WorkingDirectory $here
Start-Sleep -Seconds 1
python "$here\serial_bridge.py" --port $Port
