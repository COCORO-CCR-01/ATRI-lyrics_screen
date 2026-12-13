# ESP32-P4 歌词屏（横屏 1280×452）

用 **LVGL 9.6 + ESP-IDF 5.5.6** 把工作区里的 **HL062CTIPS-M（452×1280，AXS15260）** 做成一块横屏歌词终端：
上位机监听 GD 音乐台网页的逐行歌词，经 **USB-Serial-JTAG** 发给设备，屏幕显示原文 + 译文；
设备带 **AXS15260 触摸**和 **LVGL 键盘设置页**，内嵌 **中/日/英 10460 字**字库。

> 实物已验证：横屏画面、中文/日文/英文字体、触摸、LVGL 键盘、串口歌词链路都正常。
> **WiFi 未实现**：板上 ESP32-C5 没有可用的 ESP-Hosted 固件，且 C5 的下载脚没有引到可操作的位置；
> 按你的要求不再折腾 C5，改走 USB 串口。详见第 7 节。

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
│   ├── fonts/                  # lyrics_font_40 / lyrics_font_24（10460 字）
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

- 横屏 1280×452：顶部 `GD LYRICS` 品牌行，中间 40px 原文，下面 24px 译文，底部面板信息。
- 右上角 **设置** 按钮（触摸点按）弹出设置页：
  - WiFi 状态行（显示 C5 无固件，不可用）
  - 服务器地址输入框 + **LVGL 键盘**（USB 串口模式不需要填）
  - 亮度滑条（实时调 GPIO30 PWM）
  - 关闭按钮
- 触摸坐标映射：物理 `(x_p,y_p)` → 逻辑 `(y_p, 451-x_p)`。
- 字库：`lyrics_font_40` / `lyrics_font_24`，ASCII + 中文标点 + 假名 + GB2312 一级/二级 + JIS X 0208 第一/二水准，共 10460 字，2bpp，`.rodata` 合计 5.41MB。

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

## 7. 关于 WiFi（未实现）

P4 本身没有 WiFi，板上 WiFi 是 **ESP32-C5**，通过 SDIO（IO14~19，CLK18/CMD19/D0 14/D1 15/D2 16/D3 17）
接到 P4，EN=IO54，BOOT=IO28（P4 IO53）。

实测：

- 用 `espressif/esp_hosted` + `esp_wifi_remote`，SDIO 初始化在 `sdmmc_init_ocr` 超时（`0x107`），C5 完全无响应；
- 说明 C5 里没有跑 ESP-Hosted 从机固件；
- C5 的 UART 下载脚只引到板上 `C5 UART` 排针（PZ127），**没有接到 P4**，P4 不能直接给 C5 下载；
- 因此 WiFi 暂时无解。要恢复：用 3.3V USB-TTL 接 C5 UART 排针（TX/RX/EN/IO28）烧 ESP-Hosted C5 固件，
  再把本工程的传输层从 USB 串口换回 TCP（`host/server.js` 的 TCP 8617 已经就绪）。

---

## 8. 已知限制

- 串口歌词链路是单向的（上位机 → 设备），设备不回 ACK。
- 设置页的服务器地址输入框目前只是占位（USB 模式不用），未写 NVS。
- 歌词整屏重绘 + CPU 旋转，单行更新约几十毫秒；静态歌词够用，高频动画不适合。
- 中文字形用微软雅黑，日文汉字是简体字形（可读，非日式字形）。
