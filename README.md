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
- LVGL 帧缓冲改为 RGB565，由 PPA 旋转并转换成面板 RGB888；双帧缓冲、脏区刷新；光泡背景为低分辨率 RGB565 缓冲。
- 第二屏：右侧时钟、左侧天气（含三天预报与天气图标、动画）、一言、底部封面/歌词/译文；支持自动天气与自定义壁纸持久化。
- 控制中心：Wi-Fi 扫描/连接、亮度、设置、独立电源菜单（熄屏/重启/关机）；控制中心挂在顶层，第二屏顶部下拉也可呼出。
- 第一屏：播放列表菜单（点击切歌）、可拖动进度条（真实 seek）、顶部搜索框与自绘常驻屏幕键盘（字母/数字/拼音，电脑端将拼音转换为中文搜索）。
- 状态栏：时间、Wi-Fi 信号点、电池图标与电量；设置页显示电池/系统/VBUS 电压、温度、充电状态（AXP2101 状态位与 VBUS 判断，电量计寄存器 0xA4）。
- 第三屏（实验性）：设置页「水平仪 (不完整)」进入全屏黑白/粉黄地平线水平仪；实测板载为 SC7A20 加速度计（与原理图 QMI8658A 不符），无陀螺仪，仅作粗略倾角参考。
- 应用分区扩大为 14 MB（`0x10000..0xE10000`），壁纸分区移至 `0xE10000`；启动时自动从旧偏移迁移已有壁纸。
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

需要 .NET 10 SDK 与 WebView2 Runtime。托盘菜单或窗口顶部「屏幕设置」可配置心知天气 API Key、城市、自动更换二次元壁纸与壁纸下发。桌面端通过 ImageSharp 解码 WebP 壁纸，并在注入脚本中提供播放列表读取、切歌、搜索与拼音转换。

## 硬件

- 主板：Esp32p4-Aibox，ESP32-P4NRW32 rev3.2，16 MB Flash / 32 MB PSRAM
- 屏幕：HL062CTIPS-M，452×1280，AXS15260，2-lane MIPI-DSI，RGB888
- 触摸：AXS15260，I2C0 0x3B，SDA28 / SCL29 / INT27
- 电源：AXP2101（0x34），电池/系统/VBUS 电压、温度、充电状态与电量计读取
- IMU：I2C1 GPIO7/8，0x19 实测为 SC7A20 加速度计（原理图标注 QMI8658A，实际无陀螺仪）
- 无线：ESP32-C5，ESP-Hosted SDIO

## License

MIT，见 `LICENSE`。
