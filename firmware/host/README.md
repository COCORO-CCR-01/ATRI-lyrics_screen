# GD 音乐台桌面歌词 → ESP32-P4 歌词屏 · 上位机服务

零 npm 依赖的 Node.js 上位机：接收 GD 音乐台网页通过 WebSocket 推来的逐行歌词，
再通过内网 TCP 转发给 ESP32-P4 歌词屏；同时用 UDP 广播让设备自动发现上位机。

```
GD 网页 ──ws://127.0.0.1:8616──▶ host（本服务）──TCP 8617──▶ ESP32-P4
                                      │
                                      └──UDP 8618 discover──▶ ESP32-P4（获知上位机 IP 后主动连 TCP）
```

## 文件

| 文件 | 说明 |
| --- | --- |
| `server.js` | 上位机服务：WebSocket 8616 + TCP 8617 + UDP 8618 |
| `test_client.js` | 模拟 GD 网页，用 Node 24 内置 `WebSocket` 向 8616 推歌词 |
| `device_sim.js` | 模拟 ESP32-P4：监听 8618 发现报文、连 8617、打印收到的 JSON |
| `README.md` | 本文档 |

环境要求：**Node.js 24+**（`test_client.js` 用到内置的全局 `WebSocket`）。
服务端与设备模拟器只依赖 Node 内置模块，无任何 npm 包，无 `package.json`。

## 启动

```powershell
cd C:\Users\Atri\Desktop\lyrics\esp32p4-lyrics\host

node server.js                 # 正式运行
node server.js --demo          # 演示模式：不依赖网页，循环推示例歌词
node server.js --port 8616 --tcp-port 8617 --udp-port 8618   # 可选覆盖端口
```

启动成功会看到：

```
============================================================
 GD 音乐台桌面歌词 → ESP32-P4 歌词屏 · 上位机服务
 WebSocket : 0.0.0.0:8616（网页端 ws://127.0.0.1:8616）
 TCP       : 0.0.0.0:8617（设备连入）
 UDP 发现  : 0.0.0.0:8618（每 2 秒广播）
 运行模式  : 正式（等待网页推送）
============================================================
```

> 默认端口 8616 与 GD 官方 `DesktopLyrics.exe` 冲突。如果它正在运行，会报
> `EADDRINUSE: address already in use 0.0.0.0:8616`，请先退出旧程序
> （任务管理器结束 `DesktopLyrics.exe`，或托盘退出），再启动本服务。

## 和 GD 音乐台网页配合

1. 打开 `https://music.gdstudio.org/`；
2. 进入设置，打开「**PC端桌面歌词（需控件）**」；
3. 网页会连接 `ws://127.0.0.1:8616`，连接成功后先发一条握手文本，
   随后每跨一行发送当前歌词。

注意：网页只在打开开关/页面加载时建连；如果先开网页、后启动本服务，
网页不会自动重连，需要**刷新一次网页**。

## Windows 防火墙

服务监听在 `0.0.0.0`，局域网里的设备要能访问。以管理员身份打开 PowerShell：

```powershell
New-NetFirewallRule -DisplayName "GD Lyrics 8616 TCP" -Direction Inbound  -Protocol TCP -LocalPort 8616 -Action Allow -Profile Private
New-NetFirewallRule -DisplayName "GD Lyrics 8617 TCP" -Direction Inbound  -Protocol TCP -LocalPort 8617 -Action Allow -Profile Private
New-NetFirewallRule -DisplayName "GD Lyrics 8618 UDP" -Direction Inbound  -Protocol UDP -LocalPort 8618 -Action Allow -Profile Private
New-NetFirewallRule -DisplayName "GD Lyrics 8618 UDP Out" -Direction Outbound -Protocol UDP -LocalPort 8618 -Action Allow -Profile Private
```

- 8616 TCP：GD 网页（本机回环）使用；若只在本机用，可以不放行。
- 8617 TCP：ESP32-P4 连入，必须放行。
- 8618 UDP：发现广播，必须放行；若网络配置文件是「公用」，把 `-Profile Private`
  改成 `-Profile Any`，或把当前网络改为「专用网络」。
- 首次运行 Node 时若弹出防火墙提示，选择「允许专用网络」。

## 自测

### 1. 演示模式（不依赖网页）

终端 A：

```powershell
node server.js --demo
```

终端 B：

```powershell
node device_sim.js --timeout 16000
```

设备模拟器会打印 hello、lyric、clear、ping，例如：

```
[device] 监听 UDP 8618，等待上位机 discover 广播……
[device] 发现上位机 192.168.1.10，TCP 端口 8617
[device] TCP 已连接 192.168.1.10:8617
[device] recv: {"v":1,"type":"hello","name":"gd-lyrics","ver":"1.0"}
[device] recv: {"v":1,"type":"ping"}
[device] recv: {"v":1,"type":"clear"}
[device] recv: {"v":1,"type":"lyric","text":"会いたくて 会いたくて","trans":"想见你 想得快要落泪"}
```

### 2. WebSocket 网页路径

终端 A（正式模式）：

```powershell
node server.js
```

终端 B（设备模拟器）：

```powershell
node device_sim.js --timeout 12000
```

终端 C（模拟网页）：

```powershell
node test_client.js
```

`test_client.js` 会依次发送：握手文本 → `译文\n原文` → 单行歌词 → 空串。
设备模拟器应收到：

```
[device] recv: {"v":1,"type":"hello","name":"gd-lyrics","ver":"1.0"}
[device] recv: {"v":1,"type":"lyric","text":"原文","trans":"译文"}
[device] recv: {"v":1,"type":"lyric","text":"只有原文没有译文","trans":""}
[device] recv: {"v":1,"type":"clear"}
```

`test_client.js` 本身使用 Node 24 内置 `WebSocket`，能连上即说明 RFC6455 握手
被标准客户端接受。

端口被占用时，可以给三个脚本都加参数，例如：

```powershell
node server.js --port 18616 --tcp-port 18617 --udp-port 18618
node device_sim.js --udp-port 18618
node test_client.js --port 18616
```

## 协议

### 1. 网页 → 上位机（WebSocket，端口 8616）

- 明文 `ws://127.0.0.1:8616`，RFC6455，文本帧，UTF-8；
- 网页不校验响应，只单向发送；
- 握手文本（含「已连接」或 `Connected`）被忽略；
- `空字符串` → 清屏；
- `译文\n原文` → 第 1 行译文、第 2 行原文；
- 只有一行 → 原文，译文为空；
- 超过两行 → 取最后两行（倒数第 2 行译文、最后一行原文）。

### 2. 上位机 → 设备（TCP，端口 8617）

每条消息是**一行 UTF-8 JSON + `\n`**（NDJSON），设备按 `\n` 切分即可：

| 时机 | 报文 |
| --- | --- |
| 设备连上立刻 | `{"v":1,"type":"hello","name":"gd-lyrics","ver":"1.0"}` |
| 每行歌词 | `{"v":1,"type":"lyric","text":"原文","trans":"译文"}` |
| 清屏 | `{"v":1,"type":"clear"}` |
| 每 5 秒 | `{"v":1,"type":"ping"}` |

字段说明：

- `v`：协议版本，当前为 `1`；
- `type`：`hello` / `lyric` / `clear` / `ping`；
- `text`：原文（`lyric` 时有效）；
- `trans`：译文，没有译文时为 `""`；
- 设备不需要回复 `ping`，收到未知字段/未知类型应忽略。

同时只保留**最新一个**设备连接：新设备连入时旧连接会被踢掉。

### 3. 上位机 ↔ 设备（UDP，端口 8618）

上位机每 2 秒向 `255.255.255.255:8618` 广播：

```json
{"v":1,"type":"discover","tcp_port":8617}
```

除了 `255.255.255.255`，还会向每个非链路本地网卡的**子网定向广播地址**
（例如 `192.168.1.255`）各发一份，避免默认路由走 VPN/虚拟网卡时设备收不到。

设备侧建议逻辑：

1. 监听 UDP 8618；
2. 收到 `discover` 后，取报文**源 IP** 与 `tcp_port`；
3. 连接该 IP 的 TCP 端口；
4. 按行解析 JSON，`lyric` 显示、`clear` 清屏；
5. 连接断开后继续等下一次 `discover` 重连；重复广播应去重/忽略。

上位机也监听 8618。若设备主动发 `discover` 查询（源端口不是 8618），
上位机会单播回一条同样的报文。

## 日志与排查

服务端会打印：

- `[ws] ...`：网页连接、收到的原始文本、握手忽略、关闭；
- `[tcp] device connected from ...`：设备接入；
- `[lyric] text=... trans=...`：解析后的歌词；
- `[udp] 广播目标：...`：实际使用的广播地址。

常见问题：

| 现象 | 处理 |
| --- | --- |
| `EADDRINUSE 0.0.0.0:8616` | 退出 `DesktopLyrics.exe`，或 `--port` 换端口 |
| 网页显示已连接但设备没字 | 看服务端是否有 `[ws] recv`；检查设备 TCP 8617 是否连上 |
| 设备收不到发现广播 | 防火墙放行 UDP 8618；确认设备与 PC 同网段；看 `[udp] 广播目标` 是否包含该网段 |
| `device_sim.js` 一直等不到 | 先启动 `server.js`；检查 `--udp-port` 是否一致 |
| 网页不自动重连 | 刷新网页 |

## 安全说明

与官方 `DesktopLyrics.exe` 一样，本服务不校验 Origin/鉴权，并监听 `0.0.0.0`。
同一局域网内任何人都能连接 8616/8617 推送文字。建议只在可信内网使用，
并用防火墙把端口限制在专用网络或指定设备网段。
