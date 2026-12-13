# ESP32-P4 歌词屏（横屏 1280×452）

用 **LVGL 9.6 + ESP-IDF 5.5.6** 把工作区里的 **HL062CTIPS-M（452×1280，AXS15260）** 做成一块横屏歌词终端：
上位机监听 GD 音乐台网页的逐行歌词，经 **USB-Serial-JTAG** 发给设备，屏幕显示原文 + 译文；
设备带 **AXS15260 触摸**、**LVGL 键盘设置页**与 **Wi-Fi（ESP-Hosted）**，内嵌 **中/日/英 10574 字**字库。

> 实物已验证：横屏画面、中/日/英字库、触摸、LVGL 键盘、Wi-Fi 歌词链路、第二屏、壁纸持久化与电量读取。
> 传输走 Wi-Fi：设备作为 TCP 客户端连接上位机 8617，不再依赖 USB 串口。

---

## 1. 硬件

| 项 | 值 |
| --- | --- |
| 主板 | Esp32p4-Aibox，ESP32-P4NRW32 **rev3.2**，16MB Flash（BOYA）/ 32MB PSRAM |
| 屏幕 | HL062CTIPS-M，6.2" IPS，452×1280，AXS15260，RAMless，2-lane MIPI-DSI |
| 显示参数 | RGB888，2 lane @1000 Mbps，48 MHz DPI，HBP/HFP/HSW=90/90/10，VBP/VFP/VSW=10/250/50 |
| 背光 | GPIO30 → SY7200 EN/PWM，LEDC 5 kHz |
| 复位 | GPIO26（与 TP_RST 短接） |
| 触摸 | AXS15260 内置，I2C0 地址 0x3B，SDA=GPIO28，SCL=GPIO29，INT=GPIO27 |
| 串口 | P4 原生 USB-Serial-JTAG（本机 COM19） |

屏幕是 RAMless 的，DSI 必须持续视频输出；LVGL 整屏渲染到 PSRAM，flush 时软件旋转并拷进 DPI 帧缓存。

---

## 2. 工程结构

```
esp32p4-lyrics/
├── CMakeLists.txt
├── partitions.csv              # 16MB flash，8MB app（字库 5.4MB）
├── sdkconfig.defaults
├── main/
│   ├── main.c                  # 显示/旋转/触摸/设置页/串口歌词
│   ├── fonts/                  # lyrics_font_40 / lyrics_font_24（10574 字）
│   └── CMakeLists.txt
├── components/esp_lcd_axs15260 # AXS15260 显示 + 触摸驱动（本地）
├── host/
│   ├── server.js               # WebSocket 8616 + TCP 8617 + UDP 8618
│   ├── serial_bridge.py        # TCP 歌词 → COM19
│   ├── test_client.js / device_sim.js
│   ├── start_demo.ps1 / start_live.ps1
│   └── README.md
└── docs/
```

---

## 3. 构建 & 烧录

```powershell
. D:\ProgramFiles\Espressif\idf.ps1
cd C:\Users\Atri\Desktop\lyrics\esp32p4-lyrics
idf.py build
idf.py -p COM19 flash
idf.py -p COM19 monitor
```

> 固件 6.4MB 左右（其中字库 5.4MB），8MB app 分区；16MB flash。
> 编译字库需要一点时间，`idf.py build` 正常输出 `Project build complete` 即可。

正常启动日志（节选）：

```
I (1824) axs15260: AXS15260 init done
I (1824) p4_lyrics: panel ready: 452x1280 -> landscape 1280x452, RGB888
I (1829) axs15260_touch:  固件版本: 0x0020
I (1830) p4_lyrics: touch ready
I (1987) p4_lyrics: ui running: 1280x452 landscape, CJK fonts loaded
```

---

## 4. 使用：上位机 → 屏幕

### 4.1 依赖

- Node.js（已装 v24）
- Python + `pyserial`（已装 3.5）

### 4.2 Demo（不依赖 GD 网页）

```powershell
cd host
node server.js --demo
# 另开一个窗口
python serial_bridge.py --port COM19
```

屏幕会轮播中文/日文/英文示例歌词。也可以直接：

```powershell
.\host\start_demo.ps1
```

### 4.3 接真实 GD 网页

1. **先关闭 `DesktopLyrics.exe`**（它占着 `8616`，PID 14708；不关会 `EADDRINUSE`）。
2. 启动上位机：

```powershell
cd host
node server.js
```

3. 另开窗口桥接到串口：

```powershell
python serial_bridge.py --port COM19
```

4. GD 网页里打开「PC端桌面歌词」。网页连上 `ws://127.0.0.1:8616` 后，上位机把 `译文\n原文` 解析成
   `{"type":"lyric","text":"原文","trans":"译文"}` 经串口发给设备；暂停/切歌发 `clear`。

> 串口同一时间只能被一个程序占用：**跑 `serial_bridge.py` 时不要再开 `idf.py monitor`**。
> 桥梁会把设备日志打到控制台。

### 4.4 协议

网页 → 上位机（WebSocket 8616，文本帧）：

- `译文\n原文` → `trans` + `text`
- 单行 → 只有 `text`
- 空串 → `clear`
- 握手文本（含“已连接”）忽略

上位机 → 设备（USB 串口，换行分隔 JSON，UTF-8）：

```json
{"v":1,"type":"hello","name":"gd-lyrics","ver":"1.0"}
{"v":1,"type":"lyric","text":"原文","trans":"译文"}
{"v":1,"type":"clear"}
{"v":1,"type":"ping"}
```

设备端用 cJSON 解析，`lv_async_call` 在 LVGL 任务里更新标签。

---

## 5. 屏幕 UI 与设置

- 第一屏：左侧封面、歌名（超长自动滚动）、播放键、进度；右侧整曲时间轴歌词，当前行 + 译文高亮，上下各两行原文。
- 第二屏（右划进入）：大时钟、心知天气、一言（超长滚动）、底部封面 + 歌词 + 译文；自定义壁纸保存到 `wall` 分区。
- 顶栏下拉控制中心：Wi-Fi 扫描/连接（LVGL 键盘）、亮度、设置入口、独立电源菜单（熄屏/重启/关机）。
- 设置页：电池状态（AXP2101）、Wi-Fi 管理、亮度。
- 触摸坐标映射：物理 `(x_p,y_p)` → 逻辑 `(y_p, 451-x_p)`。
- 字库：`lyrics_font_40` / `lyrics_font_24`，ASCII + 中文标点 + 假名 + GB2312 一级/二级 + JIS X 0208 第一/二水准，共 10574 字，2bpp，`.rodata` 合计 5.41MB。

---

## 6. 关键实现与踩坑

| 问题 | 根因 | 解决 |
| --- | --- | --- |
| 启动 assert `Detected size(16384k) ... (32768k)` | 原理图写 32MB，实物 16MB BOYA | `FLASHSIZE_16MB` + `SPI_FLASH_SUPPORT_BOYA_CHIP` |
| `esp_lcd_new_dsi_bus` abort | 组件宏用 legacy `PLL_F20M`，只支持 P4 rev<3；本板 rev3.2 | `bus_cfg.phy_clk_src = 0` 让 IDF 选 XTAL |
| 无串口日志 | 默认 console 在 UART0，板子无 UART 桥 | `ESP_CONSOLE_USB_SERIAL_JTAG` |
| 横屏花屏 | LVGL 旋转后 flush 区域/行宽与物理帧不匹配 | 改成 LVGL 直接渲染 1280×452 整屏，flush 里逐像素转置成 452×1280 |
| `cache msync invalid` | 旋转后的源缓冲在内部 RAM，不可 cache 同步 | DPI `use_dma2d=0`，走 CPU 拷贝 |
| 字库编译报 `LV_FONT_FMT_TXT_LARGE` | 位图 >1MB | `CONFIG_LV_FONT_FMT_TXT_LARGE=y` |
| LVGL 384KB 池导致 DMA 预留失败 | 静态池吃内部 RAM | 改 `LV_USE_CLIB_MALLOC` |

---

## 7. Wi-Fi（ESP-Hosted）

P4 通过 SDIO 连接板上 ESP32-C5，使用 `espressif/esp_hosted` + `esp_wifi_remote`。设备启动后自动连接 NVS 中保存的 AP，
作为 TCP 客户端连到上位机 8617；控制中心里可以扫描、输入密码并切换网络，凭据写入 NVS。

## 8. 已知限制

- 歌词整屏渲染 + PPA 旋转，单帧耗时受 PSRAM 带宽限制；高频全屏动画仍会掉帧。
- 心知天气免费版只有实况文字/气温与 3 天预报，湿度、风力、AQI 不显示。
- 壁纸保存会整块擦写 `wall` 分区，频繁更换会增加 flash 磨损。
- 电量百分比由 AXP2101 电压估算，不是库仑计积分。
