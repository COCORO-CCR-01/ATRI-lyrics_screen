#!/usr/bin/env node
'use strict';

/**
 * GD 音乐台「桌面歌词」→ ESP32-P4 歌词屏 · 上位机服务
 * ============================================================
 * 链路：
 *   GD 网页 -- ws://127.0.0.1:8616（RFC6455 文本帧）--> 本服务
 *   本服务  -- TCP 8617（换行分隔 JSON，UTF-8）      --> ESP32-P4
 *   本服务  -- UDP 8618（discover 广播）             --> ESP32-P4（设备据此知道上位机 IP）
 *
 * 特点：
 *   - 零 npm 依赖，只用 Node.js 24 内置模块（http/net/dgram/crypto/os）；
 *   - 自己实现最小 RFC6455 服务端：握手、掩码解析、文本分片、ping/pong、close；
 *   - 不校验 Origin、不需要网页侧回包，完全兼容 GD 音乐台的单向推送。
 *
 * 用法：
 *   node server.js                     # 正式运行
 *   node server.js --demo              # 不依赖网页，循环推送示例歌词
 *   node server.js --port 8616 --tcp-port 8617 --udp-port 8618
 */

const http = require('node:http');
const net = require('node:net');
const dgram = require('node:dgram');
const crypto = require('node:crypto');
const os = require('node:os');
const { spawn } = require('node:child_process');
const path = require('node:path');
const fs = require('node:fs');

// ==================== 命令行参数 ====================

/**
 * 读取 `--name value` 或 `--name=value` 形式的参数。
 * @param {string} name 参数名（含 --）
 * @param {string} fallback 缺省值
 * @returns {string}
 */
function readArg(name, fallback) {
  const argv = process.argv.slice(2);
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === name && i + 1 < argv.length) return argv[i + 1];
    if (argv[i].startsWith(name + '=')) return argv[i].slice(name.length + 1);
  }
  return fallback;
}

/**
 * 校验端口号，非法时直接退出。
 * @param {string} value 原始值
 * @param {string} name 参数名，用于报错
 * @returns {number}
 */
function parsePort(value, name) {
  const n = Number(value);
  if (!Number.isInteger(n) || n < 1 || n > 65535) {
    console.error(`[config] 无效的 ${name}：${value}（应为 1-65535 的整数）`);
    process.exit(1);
  }
  return n;
}

const WS_PORT = parsePort(readArg('--port', '8616'), '--port');
const TCP_PORT = parsePort(readArg('--tcp-port', '8617'), '--tcp-port');
const UDP_PORT = parsePort(readArg('--udp-port', '8618'), '--udp-port');
const DEMO_MODE = process.argv.includes('--demo');

// ==================== 常量 ====================

/** RFC6455 固定 GUID，用于计算 Sec-WebSocket-Accept。 */
const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
/** 单条 WebSocket 消息最大 1 MiB，防止异常客户端撑爆内存。 */
const MAX_MESSAGE = 1024 * 1024;
/** 单次粘包缓冲区上限。 */
const MAX_WS_BUFFER = 4 * 1024 * 1024;
/** 浏览器/网页常见文本帧解码器，fatal=true 用于识别非法 UTF-8。 */
const UTF8_DECODER = new TextDecoder('utf-8', { fatal: true });

/** 当前设备连接（同时只保留最新一个）。 */
let device = null;

// ---------- 专辑封面：Windows 媒体会话（SMTC）取歌名 -> iTunes 取封面 ----------
let lastCover = null;
let lastCoverKey = '';
let coverBusy = false;

let lastStateKey = '';
let lastStateMsg = null;

function mediaScript(name) {
  const candidates = [
    path.join(__dirname, name),
    path.join(path.dirname(process.execPath), name),
  ];
  return candidates.find((f) => fs.existsSync(f)) || candidates[0];
}

function vividColor(r, g, b) {
  const mx = Math.max(r, g, b);
  const mn = Math.min(r, g, b);
  if (mx === mn) return (r << 16) | (g << 8) | b;
  const avg = (mx + mn) / 2;
  const f = (v) => Math.max(0, Math.min(255, Math.round(avg + (v - avg) * 1.7)));
  return (f(r) << 16) | (f(g) << 8) | f(b);
}

function extractPalette(raw) {
  const counts = new Map();
  for (let i = 0; i + 1 < raw.length; i += 2) {
    const v = raw[i] | (raw[i + 1] << 8);
    const r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    const key = ((r >> 2) << 8) | ((g >> 2) << 4) | (b >> 2);
    counts.set(key, (counts.get(key) || 0) + 1);
  }
  const top = [...counts.entries()].sort((a, b) => b[1] - a[1]).slice(0, 96);
  const picked = [];
  for (const [k] of top) {
    const r = ((k >> 8) & 15) * 17;
    const g = ((k >> 4) & 15) * 17;
    const b = (k & 15) * 17;
    if (picked.every((p) => Math.abs(p[0] - r) + Math.abs(p[1] - g) + Math.abs(p[2] - b) > 80)) {
      picked.push([r, g, b]);
    }
    if (picked.length >= 4) break;
  }
  while (picked.length < 4) picked.push(picked[0] || [90, 140, 255]);
  return picked.map(([r, g, b]) => vividColor(r, g, b));
}

function maybeSendState(out) {
  const rawState = (out.match(/^STATE=(.+)$/m) || [])[1] || '';
  let st = parseInt(rawState, 10);
  if (Number.isNaN(st)) {
    if (/playing/i.test(rawState)) st = 4;
    else if (/paused|stopped/i.test(rawState)) st = 5;
    else return;
  }
  const pos = parseInt((out.match(/^POS=(\d+)$/m) || [])[1] || '0', 10);
  const dur = parseInt((out.match(/^DUR=(\d+)$/m) || [])[1] || '0', 10);
  const key = st + ':' + pos + ':' + dur;
  if (key === lastStateKey) return;
  lastStateKey = key;
  lastStateMsg = { v: 1, type: 'state', playing: st === 4, pos, dur };
  sendToDevice(lastStateMsg);
}

function refreshCover() {
  if (coverBusy) return;
  coverBusy = true;
  const candidates = [
    path.join(__dirname, 'fetch_cover.ps1'),
    path.join(path.dirname(process.execPath), 'fetch_cover.ps1'),
  ];
  const script = candidates.find((f) => fs.existsSync(f)) || candidates[0];
  const ps = spawn('powershell.exe', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', script], {
    windowsHide: true,
  });
  let out = '';
  ps.stdout.on('data', (d) => { out += d.toString('utf8'); });
  ps.on('error', () => { coverBusy = false; });
  ps.on('close', () => {
    coverBusy = false;
    out = out.replace(/\r/g, '');
    const m = out.match(/^DATA=([A-Za-z0-9+/=]+)$/m);
    const title = (out.match(/^TITLE=(.*)$/m) || [])[1] || '';
    if (!m) return;
    // 暂停时部分播放器会把标题换成网页标题，别把它当歌名去换封面
    if (/GD Studio|GD音乐台|Online Music Platform/i.test(title)) return;
    const key = title + ':' + m[1].length + ':' + m[1].slice(0, 24);
    if (key === lastCoverKey) return;
    lastCoverKey = key;
    const colors = extractPalette(Buffer.from(m[1], 'base64'));
    lastCover = { v: 1, type: 'cover', w: 160, h: 160, data: m[1], colors, title };
    if (sendToDevice(lastCover)) {
      console.log('[cover] ' + (title || '(unknown)'));
    }
  });
}

let lastTitle = '';

function handleWatch(line) {
  const m = line.match(/^S=(\d+) P=([\d.]+) D=([\d.]+) T=(.*)$/);
  if (!m) return;
  const st = Number(m[1]);
  const pos = Math.round(Number(m[2]));
  const dur = Math.round(Number(m[3]));
  const title = m[4];
  const key = st + ':' + pos + ':' + dur;
  if (key !== lastStateKey) {
    lastStateKey = key;
    lastStateMsg = { v: 1, type: 'state', playing: st === 4, pos, dur };
    sendToDevice(lastStateMsg);
  }
  if (title && title !== lastTitle) {
    lastTitle = title;
    if (!/GD Studio|GD音乐台|Online Music Platform/i.test(title)) refreshCover();
  }
}

function startWatch() {
  const ps = spawn('powershell.exe', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', mediaScript('media_watch.ps1')], { windowsHide: true });
  let buf = '';
  ps.stdout.on('data', (d) => {
    buf += d.toString('utf8');
    let i;
    while ((i = buf.indexOf('\n')) >= 0) {
      const line = buf.slice(0, i).replace(/\r$/, '');
      buf = buf.slice(i + 1);
      if (line.trim()) handleWatch(line);
    }
  });
  ps.on('error', () => setTimeout(startWatch, 2000));
  ps.on('close', () => setTimeout(startWatch, 2000));
}

startWatch();
setTimeout(refreshCover, 4000);
setInterval(refreshCover, 12000);
/** 当前所有网页 WebSocket 连接，仅用于优雅退出。 */
const wsConnections = new Set();

// ==================== 设备侧：TCP + UDP ====================

/**
 * 把一条 JSON 作为一行发给设备。
 * @param {object} obj 消息对象，字段顺序即写出顺序
 * @returns {boolean} 是否真的写出（无设备时返回 false）
 */
function sendToDevice(obj) {
  if (!device || device.socket.destroyed) return false;
  try {
    device.socket.write(JSON.stringify(obj) + '\n', 'utf8');
    return true;
  } catch (err) {
    console.log('[tcp] 发送失败：' + err.message);
    return false;
  }
}

/**
 * 计算 UDP 广播目标。
 * 必发 255.255.255.255；另外补充每块网卡所在子网的定向广播地址，
 * 这样即使默认路由走了 VPN/虚拟网卡，局域网里的设备也能收到。
 * @returns {string[]}
 */
function collectBroadcastTargets() {
  const targets = new Set(['255.255.255.255']);
  const interfaces = os.networkInterfaces();
  for (const infos of Object.values(interfaces)) {
    for (const info of infos || []) {
      if (!info || info.internal || info.family !== 'IPv4') continue;
      if (info.address.startsWith('169.254.')) continue; // 链路本地地址，跳过
      const ipParts = info.address.split('.').map(Number);
      const maskParts = String(info.netmask || '255.255.255.0').split('.').map(Number);
      if (ipParts.length !== 4 || maskParts.length !== 4) continue;
      if (ipParts.some((v) => !Number.isInteger(v)) || maskParts.some((v) => !Number.isInteger(v))) continue;
      const broadcast = ipParts.map((v, i) => (v & maskParts[i]) | (255 ^ maskParts[i]));
      targets.add(broadcast.join('.'));
    }
  }
  return [...targets];
}

// ---------- TCP 8617：设备连接 ----------

const tcpServer = net.createServer((socket) => {
  socket.setNoDelay(true);
  socket.setEncoding('utf8');

  const conn = {
    socket,
    ip: socket.remoteAddress || '?',
    port: socket.remotePort || 0,
    buffer: '',
  };

  // 同时只保留最新一个设备：新连接直接踢掉旧连接
  if (device && !device.socket.destroyed) {
    console.log(`[tcp] 新设备接入，踢掉旧设备 ${device.ip}:${device.port}`);
    device.socket.destroy();
  }
  device = conn;

  console.log(`[tcp] device connected from ${conn.ip}:${conn.port}`);
  // 连接建立立刻握手，告诉设备本服务是谁、协议版本是多少
  sendToDevice({ v: 1, type: 'hello', name: 'gd-lyrics', ver: '1.0' });
  if (lastCover) sendToDevice(lastCover);
  if (lastStateMsg) sendToDevice(lastStateMsg);

  // 设备一般只收不发；若它主动上行（例如 ack），打印出来方便排查
  socket.on('data', (chunk) => {
    conn.buffer += chunk;
    if (conn.buffer.length > 64 * 1024) conn.buffer = ''; // 防御性截断
    let index;
    while ((index = conn.buffer.indexOf('\n')) !== -1) {
      const line = conn.buffer.slice(0, index).replace(/\r$/, '');
      conn.buffer = conn.buffer.slice(index + 1);
      if (line.trim()) {
        console.log(`[tcp] device -> ${line}`);
        try {
          const msg = JSON.parse(line);
          if (msg && msg.type === 'cmd' && ['prev', 'toggle', 'next'].includes(msg.action)) {
            console.log('[cmd] ' + msg.action);
            const ps = spawn('powershell.exe', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', mediaScript('media_control.ps1'), msg.action], { windowsHide: true });
            ps.on('close', () => refreshCover());
          }
        } catch {}
      }
    }
  });

  socket.on('error', (err) => {
    console.log(`[tcp] 设备连接错误 ${conn.ip}:${conn.port}：${err.message}`);
  });

  socket.on('close', () => {
    if (device === conn) {
      device = null;
      console.log(`[tcp] device disconnected ${conn.ip}:${conn.port}`);
    }
  });
});
tcpServer.on('error', (err) => {
  console.error('[tcp] 服务启动失败：' + err.message);
  if (err.code === 'EADDRINUSE') {
    console.error('[tcp] 端口被占用，请关闭占用程序或使用 --tcp-port 换端口。');
  }
  process.exit(1);
});
tcpServer.listen(TCP_PORT, '0.0.0.0', () => {
  console.log(`[tcp] 监听 0.0.0.0:${TCP_PORT}（等待设备连接）`);
});

// ---------- TCP 心跳：每 5 秒 ----------

setInterval(() => {
  if (device && !device.socket.destroyed) sendToDevice({ v: 1, type: 'ping' });
}, 5000);

// ---------- UDP 8618：发现广播 ----------

const DISCOVER_PAYLOAD = { v: 1, type: 'discover', tcp_port: TCP_PORT };
const DISCOVER_TEXT = JSON.stringify(DISCOVER_PAYLOAD);
const udpSocket = dgram.createSocket({ type: 'udp4', reuseAddr: true });
const udpSendErrors = new Set();
let udpReady = false;

udpSocket.on('message', (msg, rinfo) => {
  const raw = msg.toString('utf8').trim();
  // 自己发出的广播会回环到本套接字，直接忽略，避免自问自答
  if (!raw || raw === DISCOVER_TEXT) return;
  console.log(`[udp] 收到 ${rinfo.address}:${rinfo.port} -> ${raw}`);
  let obj = null;
  try {
    obj = JSON.parse(raw);
  } catch {
    return;
  }
  // 设备主动发 discover 时，单播回一条（源端口为 8618 的视为广播回环，不回复）
  if (obj && obj.type === 'discover' && rinfo.port !== UDP_PORT) {
    const reply = Buffer.from(DISCOVER_TEXT, 'utf8');
    udpSocket.send(reply, 0, reply.length, rinfo.port, rinfo.address, (err) => {
      if (err) console.log('[udp] 单播回复失败：' + err.message);
    });
  }
});

udpSocket.on('error', (err) => {
  console.error('[udp] 错误：' + err.message);
  if (!udpReady) process.exit(1);
});

udpSocket.bind(UDP_PORT, '0.0.0.0', () => {
  udpReady = true;
  udpSocket.setBroadcast(true);
  const targets = collectBroadcastTargets();
  console.log(`[udp] 监听 0.0.0.0:${UDP_PORT}`);
  console.log(`[udp] 广播目标：${targets.join(', ')}`);

  const payload = Buffer.from(DISCOVER_TEXT, 'utf8');
  const tick = () => {
    for (const target of targets) {
      udpSocket.send(payload, 0, payload.length, UDP_PORT, target, (err) => {
        // 同一个目标只报一次错，避免每 2 秒刷屏
        if (err && !udpSendErrors.has(target)) {
          udpSendErrors.add(target);
          console.log(`[udp] 发往 ${target} 失败：${err.message}`);
        }
      });
    }
  };
  tick();
  setInterval(tick, 2000);
});

// ==================== 歌词解析 ====================

/**
 * 把网页推来的一条文本解析成 { trans, text }。
 * 规则（来自 GD 网页 js/lyric.js）：
 *   - 含 \n：第 1 行是译文，第 2 行是原文；超过两行时取最后两行；
 *   - 不含 \n：整条是原文，译文为空。
 * @param {string} raw
 * @returns {{trans: string, text: string}}
 */
function parseLyric(raw) {
  // 兼容 CRLF：逐行去掉行尾 \r
  const lines = raw.split('\n').map((line) => (line.endsWith('\r') ? line.slice(0, -1) : line));
  if (lines.length === 1) return { trans: '', text: lines[0] };
  const pair = lines.length > 2 ? lines.slice(-2) : lines;
  return { trans: pair[0], text: pair[1] };
}

/**
 * 处理一条歌词文本：空串清屏，其余转发 lyric。
 * 网页消息与 --demo 演示都走这里，保证行为一致。
 * @param {string} raw
 */
function handleLyricText(raw) {
  if (raw === '') {
    console.log('[lyric] clear（收到空字符串）');
    sendToDevice({ v: 1, type: 'clear' });
    return;
  }

  const { trans, text } = parseLyric(raw);
  if (text === '' && trans === '') {
    // 只有换行符等极端情况，也按清屏处理
    console.log('[lyric] clear（内容为空）');
    sendToDevice({ v: 1, type: 'clear' });
    return;
  }

  console.log(`[lyric] text=${JSON.stringify(text)} trans=${JSON.stringify(trans)}`);
  sendToDevice({ v: 1, type: 'lyric', text, trans });
}

/**
 * 处理网页 WebSocket 文本：先过滤握手文本，再交给歌词解析。
 * @param {string} text
 */
function handleWebSocketText(text) {
  // 网页连接后第一条是固定握手文本，含“已连接”或“Connected”
  if (text.includes('已连接') || /connected/i.test(text)) {
    console.log('[ws] 已忽略握手文本：' + JSON.stringify(text));
    return;
  }
  handleLyricText(text);
}

// ==================== WebSocket 服务端（最小 RFC6455） ====================

/**
 * 计算 Sec-WebSocket-Accept。
 * @param {string} key 客户端 Sec-WebSocket-Key
 * @returns {string}
 */
function computeAccept(key) {
  return crypto.createHash('sha1').update(key + WS_GUID).digest('base64');
}

/**
 * 编码一个服务端 -> 客户端的帧（服务端帧不掩码）。
 * @param {number} opcode
 * @param {Buffer} payload
 * @returns {Buffer}
 */
function encodeFrame(opcode, payload) {
  const length = payload.length;
  let header;
  if (length < 126) {
    header = Buffer.allocUnsafe(2);
    header[1] = length;
  } else if (length < 65536) {
    header = Buffer.allocUnsafe(4);
    header[1] = 126;
    header.writeUInt16BE(length, 2);
  } else {
    header = Buffer.allocUnsafe(10);
    header[1] = 127;
    header.writeBigUInt64BE(BigInt(length), 2);
  }
  header[0] = 0x80 | opcode; // FIN=1
  return Buffer.concat([header, payload]);
}

/**
 * 发送一帧（socket 已销毁时静默跳过）。
 * @param {import('node:net').Socket} socket
 * @param {number} opcode
 * @param {Buffer} [payload]
 */
function sendFrame(socket, opcode, payload = Buffer.alloc(0)) {
  if (socket.destroyed || !socket.writable) return;
  socket.write(encodeFrame(opcode, payload));
}

/**
 * 发送 close 帧并结束连接。
 * @param {object} conn 连接状态
 * @param {number} code 关闭码
 * @param {string} [note] 仅用于终端日志
 */
function closeWs(conn, code, note) {
  if (conn.closed) return;
  conn.closed = true;
  const payload = Buffer.allocUnsafe(2);
  payload.writeUInt16BE(code, 0);
  if (!conn.socket.destroyed) {
    sendFrame(conn.socket, 0x8, payload);
    conn.socket.end();
  }
  console.log(`[ws] 关闭连接 ${conn.peer} code=${code}${note ? '（' + note + '）' : ''}`);
}

/**
 * 解码并交付一条完整文本消息。
 * @param {object} conn
 * @param {Buffer} payload
 */
function deliverText(conn, payload) {
  let text;
  try {
    text = UTF8_DECODER.decode(payload);
  } catch {
    closeWs(conn, 1007, '文本不是合法 UTF-8');
    return;
  }
  console.log(`[ws] recv ${JSON.stringify(text)}`);
  handleWebSocketText(text);
}

/**
 * 处理单个已解析帧。
 * @param {object} conn
 * @param {boolean} fin
 * @param {number} opcode
 * @param {Buffer} payload
 * @param {(code: number, note?: string) => void} onFatal
 */
function handleFrame(conn, fin, opcode, payload, onFatal) {
  switch (opcode) {
    case 0x0: {
      // continuation：拼接分片
      if (conn.fragOpcode === 0) {
        onFatal(1002, '意外的 continuation 帧');
        return;
      }
      conn.fragments.push(payload);
      conn.fragBytes += payload.length;
      if (conn.fragBytes > MAX_MESSAGE) {
        onFatal(1009, '分片消息过大');
        return;
      }
      if (!fin) return;
      const full = Buffer.concat(conn.fragments, conn.fragBytes);
      const isText = conn.fragOpcode === 0x1;
      conn.fragments = [];
      conn.fragBytes = 0;
      conn.fragOpcode = 0;
      if (isText) deliverText(conn, full);
      return;
    }

    case 0x1: {
      // text：可能是完整消息，也可能是分片的第一片
      if (conn.fragOpcode !== 0) {
        onFatal(1002, '上一条分片消息尚未结束');
        return;
      }
      if (!fin) {
        conn.fragOpcode = 0x1;
        conn.fragments = [payload];
        conn.fragBytes = payload.length;
        return;
      }
      deliverText(conn, payload);
      return;
    }

    case 0x2:
      // 只处理文本，二进制直接拒绝
      onFatal(1003, '只支持文本帧');
      return;

    case 0x8: {
      const code = payload.length >= 2 ? payload.readUInt16BE(0) : 1000;
      console.log(`[ws] 收到 close 帧 ${conn.peer} code=${code}`);
      closeWs(conn, code, '关闭握手');
      return;
    }

    case 0x9:
      // ping -> pong（回原 payload）
      sendFrame(conn.socket, 0xa, payload);
      return;

    case 0xa:
      // pong：设备/浏览器活着，无需处理
      return;

    default:
      onFatal(1002, `未知 opcode 0x${opcode.toString(16)}`);
  }
}

/**
 * 从 conn.buffer 中尽量多地解析帧；数据不够时保留残余等待下次 data 事件。
 * @param {object} conn
 * @param {(code: number, note?: string) => void} onFatal
 */
function pumpFrames(conn, onFatal) {
  while (!conn.closed) {
    const buf = conn.buffer;
    if (buf.length < 2) return;

    const b0 = buf[0];
    const b1 = buf[1];
    const fin = (b0 & 0x80) !== 0;
    const rsv = b0 & 0x70;
    const opcode = b0 & 0x0f;
    const masked = (b1 & 0x80) !== 0;
    let length = b1 & 0x7f;
    let offset = 2;

    if (rsv !== 0) {
      onFatal(1002, 'RSV 位必须为 0');
      return;
    }
    // RFC6455：客户端发往服务端的帧必须带掩码
    if (!masked) {
      onFatal(1002, '客户端帧未使用掩码');
      return;
    }

    if (length === 126) {
      if (buf.length < offset + 2) return;
      length = buf.readUInt16BE(offset);
      offset += 2;
    } else if (length === 127) {
      if (buf.length < offset + 8) return;
      const big = buf.readBigUInt64BE(offset);
      if (big > BigInt(MAX_MESSAGE)) {
        onFatal(1009, '消息过大');
        return;
      }
      length = Number(big);
      offset += 8;
    }

    if (length > MAX_MESSAGE) {
      onFatal(1009, '消息过大');
      return;
    }
    if (opcode >= 0x8 && (!fin || length > 125)) {
      onFatal(1002, '控制帧格式非法');
      return;
    }
    // 掩码 4 字节 + 负载还没收全
    if (buf.length < offset + 4 + length) return;

    const mask = buf.subarray(offset, offset + 4);
    offset += 4;
    const payload = Buffer.allocUnsafe(length);
    for (let i = 0; i < length; i++) payload[i] = buf[offset + i] ^ mask[i & 3];
    conn.buffer = buf.subarray(offset + length);

    handleFrame(conn, fin, opcode, payload, onFatal);
  }
}

const httpServer = http.createServer((req, res) => {
  // 普通 HTTP 请求不是 WebSocket，给出明确提示
  res.writeHead(426, {
    'Content-Type': 'text/plain; charset=utf-8',
    Upgrade: 'websocket',
    Connection: 'close',
  });
  res.end(`426 Upgrade Required：请使用 WebSocket 连接 ws://127.0.0.1:${WS_PORT}\n`);
});

httpServer.on('upgrade', (req, socket, head) => {
  const key = req.headers['sec-websocket-key'];
  const upgrade = String(req.headers.upgrade || '').toLowerCase();
  const version = String(req.headers['sec-websocket-version'] || '');

  if (upgrade !== 'websocket' || !key || version !== '13') {
    socket.end('HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n');
    return;
  }

  // 完成 RFC6455 握手
  const accept = computeAccept(String(key));
  socket.write(
    'HTTP/1.1 101 Switching Protocols\r\n' +
      'Upgrade: websocket\r\n' +
      'Connection: Upgrade\r\n' +
      `Sec-WebSocket-Accept: ${accept}\r\n` +
      '\r\n',
  );
  socket.setNoDelay(true);
  socket.setTimeout(0);

  const conn = {
    socket,
    peer: `${socket.remoteAddress}:${socket.remotePort}`,
    buffer: Buffer.alloc(0),
    fragOpcode: 0,
    fragments: [],
    fragBytes: 0,
    closed: false,
  };
  wsConnections.add(conn);
  console.log(`[ws] client connected from ${conn.peer}（Origin: ${req.headers.origin || '-'}）`);

  const onFatal = (code, note) => closeWs(conn, code, note);

  const feed = (chunk) => {
    if (conn.closed) return;
    conn.buffer = conn.buffer.length ? Buffer.concat([conn.buffer, chunk]) : chunk;
    if (conn.buffer.length > MAX_WS_BUFFER) {
      onFatal(1009, '缓冲区过大');
      return;
    }
    try {
      pumpFrames(conn, onFatal);
    } catch (err) {
      console.log('[ws] 帧解析异常：' + err.message);
      onFatal(1011, '内部错误');
    }
  };

  socket.on('data', feed);
  socket.on('error', (err) => {
    console.log(`[ws] 连接错误 ${conn.peer}：${err.message}`);
  });
  socket.on('close', () => {
    wsConnections.delete(conn);
    if (!conn.closed) {
      conn.closed = true;
      console.log(`[ws] 客户端断开 ${conn.peer}`);
    }
  });

  // 握手报文与首帧可能在同一 TCP 包里，head 里剩下的就是帧数据
  if (head && head.length) feed(Buffer.from(head));
});

httpServer.on('error', (err) => {
  console.error('[ws] 服务启动失败：' + err.message);
  if (err.code === 'EADDRINUSE') {
    console.error('[ws] 端口被占用，请先关闭 DesktopLyrics.exe 或使用 --port 换端口。');
  }
  process.exit(1);
});

// 网页的歌词连接会挂很久，关闭 HTTP 请求超时，避免长连接被误杀
httpServer.requestTimeout = 0;

httpServer.listen(WS_PORT, '0.0.0.0', () => {
  console.log(`[ws] 监听 0.0.0.0:${WS_PORT}（网页连接 ws://127.0.0.1:${WS_PORT}）`);
});

// ==================== --demo 演示模式 ====================

/**
 * 演示序列：中文、日文、英文，带译文/不带译文，以及两次 clear。
 * 格式与网页一致：第 1 行译文、第 2 行原文；空串即清屏。
 */
const DEMO_SEQUENCE = [
  'The little yellow flower of the story\n故事的小黄花',
  '从出生那年就飘着',
  '',
  '想见你 想得快要落泪\n会いたくて 会いたくて',
  '君の名前を呼んでみた',
  '当我失意低落 灵魂疲惫不堪\nWhen I am down and, oh my soul, so weary',
  'Every step I take, I count the miles',
  '',
];

if (DEMO_MODE) {
  console.log(`[demo] 演示模式：每 2.5 秒循环推送 ${DEMO_SEQUENCE.length} 条示例（不依赖网页）`);
  let cursor = 0;
  const pushNext = () => {
    const raw = DEMO_SEQUENCE[cursor % DEMO_SEQUENCE.length];
    cursor += 1;
    console.log(`[demo] #${cursor} ${raw === '' ? '<clear>' : JSON.stringify(raw)}`);
    handleLyricText(raw);
  };
  setTimeout(() => {
    pushNext();
    setInterval(pushNext, 2500);
  }, 800);
}

// ==================== 启动信息与优雅退出 ====================

console.log('============================================================');
console.log(' GD 音乐台桌面歌词 → ESP32-P4 歌词屏 · 上位机服务');
console.log(` WebSocket : 0.0.0.0:${WS_PORT}（网页端 ws://127.0.0.1:${WS_PORT}）`);
console.log(` TCP       : 0.0.0.0:${TCP_PORT}（设备连入）`);
console.log(` UDP 发现  : 0.0.0.0:${UDP_PORT}（每 2 秒广播）`);
console.log(` 运行模式  : ${DEMO_MODE ? '--demo 演示' : '正式（等待网页推送）'}`);
console.log('============================================================');

let shuttingDown = false;

/**
 * Ctrl+C / 进程终止时，关闭监听与所有连接。
 * @param {string} signal
 */
function shutdown(signal) {
  if (shuttingDown) return;
  shuttingDown = true;
  console.log(`\n[server] 收到 ${signal}，正在退出……`);
  if (device && !device.socket.destroyed) device.socket.destroy();
  for (const conn of wsConnections) conn.socket.destroy();
  try {
    udpSocket.close();
  } catch {
    /* 未完成 bind 时 close 会抛错，忽略 */
  }
  httpServer.close();
  tcpServer.close();
  // 给 stdout/close 回调一点时间，再强制退出
  setTimeout(() => process.exit(0), 200).unref();
}

process.on('SIGINT', () => shutdown('SIGINT'));
process.on('SIGTERM', () => shutdown('SIGTERM'));
