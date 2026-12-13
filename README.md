# ATRI Lyrics Screen
 屏幕采用HL062CTIPS-M，452×1280，AXS15260，2-lane MIPI-DSI，RGB888



ESP32-P4 横屏歌词终端 + Windows 桌面播放器壳。屏幕从 GD 音乐台网页实时获取歌词、封面和播放状态，并扩展出第二屏（时钟 / 天气 / 一言 / 壁纸）与电池、Wi-Fi、控制中心。

## 组成

| 目录 | 内容 |
| --- | --- |
| `firmware/` | ESP-IDF 5.5.6 + LVGL 9.6 固件，HL062CTIPS-M 452×1280（AXS15260），横屏 1280×452 |
| `desktop/` | .NET 10 WinForms + WebView2 播放器，内置 WebSocket/TCP/UDP 桥接与屏幕设置 |
| `docs/` | 架构图与分析资料 |

## 固件功能

- 整曲 LRC 时间轴解析：当前行 + 译文高亮，上下各两行原文，平滑滚动/快进定位。
- 双帧缓冲 + PPA 硬件旋转，脏区刷新；光泡背景固定在低分辨率缓冲上缓慢漂移。
- 第二屏：大时钟、心知天气（免费版字段）、一言、底部封面/歌词/译文，可自定义壁纸并保存到 flash。
- 控制中心：Wi-Fi 扫描/连接（LVGL 键盘）、亮度、设置入口、独立电源菜单（熄屏/重启/关机）。
- 状态栏：时间、iPhone 风格 Wi-Fi 信号点、电池图标与百分比（AXP2101 电压估算）。
- 背光软启动，避免升压冲击触发欠压复位。

## 构建固件

```powershell
. D:\ProgramFiles\Espressif\idf.ps1
cd firmware
idf.py set-target esp32p4
idf.py build
idf.py -p COM19 flash monitor
```

首次构建会通过 `idf_component.yml` 拉取 LVGL、esp_hosted 等依赖。

## 构建桌面端

```powershell
cd desktop
dotnet build -c Release
dotnet run -c Release
```

需要 .NET 10 SDK 与 WebView2 Runtime。托盘菜单或窗口顶部「屏幕设置」可配置心知天气 API Key、城市、自动更换二次元壁纸与壁纸下发。

## 硬件

- 主板：Esp32p4-Aibox，ESP32-P4NRW32 rev3.2，16 MB Flash / 32 MB PSRAM
- 屏幕：HL062CTIPS-M，452×1280，AXS15260，2-lane MIPI-DSI，RGB888
- 触摸：AXS15260，I2C0 0x3B，SDA28 / SCL29 / INT27
- 电源：AXP2101（0x34），电池电压读取
- 无线：ESP32-C5，ESP-Hosted SDIO

## License

MIT，见 `LICENSE`。
