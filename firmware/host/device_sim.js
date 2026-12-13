#!/usr/bin/env node
'use strict';

/**
 * 设备模拟器：代替 ESP32-P4 验证上位机。
 *
 * 行为：
 *   1. 监听 UDP 8618，等待上位机每 2 秒发出的 discover 广播；
 *   2. 从广播源地址拿到上位机 IP，连接其 TCP 8617；
 *   3. 按行解析服务端发来的换行分隔 JSON，并打印原始 JSON；
 *   4. 统计 hello / lyric / clear / ping 数量。
 *
 * 用法：
 *   node device_sim.js                    # 一直运行，Ctrl+C 退出
 *   node device_sim.js --timeout 15000    # 15 秒后自动汇总并退出
 *   node device_sim.js --udp-port 8618
 */

const dgram = require('node:dgram');
const net = require('node:net');

/** 读取 `--name value` 或 `--name=value`。 */
function readArg(name, fallback) {
  const argv = process.argv.slice(2);
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === name && i + 1 < argv.length) return argv[i + 1];
    if (argv[i].startsWith(name + '=')) return argv[i].slice(name.length + 1);
  }
  return fallback;
}

const UDP_PORT = Number(readArg('--udp-port', '8618'));
const TIMEOUT_MS = Number(readArg('--timeout', '0'));

if (!Number.isInteger(UDP_PORT) || UDP_PORT < 1 || UDP_PORT > 65535) {
  console.error(`[device] 无效 UDP 端口：${UDP_PORT}`);
  process.exit(1);
}
if (!Number.isFinite(TIMEOUT_MS) || TIMEOUT_MS < 0) {
  console.error(`[device] 无效 --timeout：${TIMEOUT_MS}`);
  process.exit(1);
}

const counts = { hello: 0, lyric: 0, clear: 0, ping: 0, other: 0, invalid: 0 };
/** 已打印过“发现”的地址，避免重复广播刷屏。 */
const discovered = new Set();
let currentSocket = null;
let connecting = false;
let connected = false;
let exiting = false;

// ---------- UDP 发现 ----------

const udpSocket = dgram.createSocket({ type: 'udp4', reuseAddr: true });

udpSocket.on('message', (msg, rinfo) => {
  const raw = msg.toString('utf8').trim();
  let obj = null;
  try {
    obj = JSON.parse(raw);
  } catch {
    return; // 非 JSON，忽略
  }
  if (!obj || obj.type !== 'discover') return;

  const tcpPort = Number(obj.tcp_port) || 8617;
  const key = `${rinfo.address}:${tcpPort}`;
  if (!discovered.has(key)) {
    discovered.add(key);
    console.log(`[device] 发现上位机 ${rinfo.address}，TCP 端口 ${tcpPort}`);
  }

  // 已经连接或正在连接时，忽略后续重复广播
  if (connecting || connected) return;
  connectTcp(rinfo.address, tcpPort);
});

udpSocket.on('error', (err) => {
  console.error('[device] UDP 错误：' + err.message);
  process.exit(1);
});

udpSocket.bind(UDP_PORT, '0.0.0.0', () => {
  udpSocket.setBroadcast(true);
  console.log(`[device] 监听 UDP ${UDP_PORT}，等待上位机 discover 广播……`);
});

// ---------- TCP 连接与按行解析 ----------

/**
 * 连接上位机并持续打印收到的 JSON 行。
 * @param {string} host 上位机 IP（取自 discover 报文的源地址）
 * @param {number} port 上位机 TCP 端口（取自 discover 报文 tcp_port）
 */
function connectTcp(host, port) {
  connecting = true;
  console.log(`[device] 连接 TCP ${host}:${port} ……`);

  const socket = net.createConnection({ host, port });
  currentSocket = socket;
  socket.setEncoding('utf8');
  let buffer = '';

  socket.on('connect', () => {
    connecting = false;
    connected = true;
    console.log(`[device] TCP 已连接 ${host}:${port}`);
  });

  socket.on('data', (chunk) => {
    buffer += chunk;
    let index;
    while ((index = buffer.indexOf('\n')) !== -1) {
      const line = buffer.slice(0, index).replace(/\r$/, '');
      buffer = buffer.slice(index + 1);
      if (!line) continue;

      // 原样打印服务端发来的 JSON，方便对照协议
      console.log(`[device] recv: ${line}`);

      let obj = null;
      try {
        obj = JSON.parse(line);
      } catch {
        counts.invalid += 1;
        continue;
      }
      const type = obj && obj.type;
      if (type === 'hello') counts.hello += 1;
      else if (type === 'lyric') counts.lyric += 1;
      else if (type === 'clear') counts.clear += 1;
      else if (type === 'ping') counts.ping += 1;
      else counts.other += 1;
    }
  });

  socket.on('error', (err) => {
    console.log(`[device] TCP 错误：${err.message}`);
  });

  socket.on('close', () => {
    if (currentSocket === socket) currentSocket = null;
    connecting = false;
    connected = false;
    console.log('[device] TCP 连接已关闭');
    if (!exiting) console.log('[device] 等待下一次 discover 广播后重连……');
  });
}

// ---------- 汇总与退出 ----------

function printSummary() {
  console.log(`[device] 汇总：${JSON.stringify(counts)}`);
}

function stop(reason) {
  if (exiting) return;
  exiting = true;
  console.log(`[device] ${reason}，退出`);
  printSummary();
  if (currentSocket) currentSocket.destroy();
  try {
    udpSocket.close();
  } catch {
    /* 未 bind 完成时忽略 */
  }
  setTimeout(() => process.exit(0), 100);
}

if (TIMEOUT_MS > 0) {
  setTimeout(() => stop(`到达 --timeout ${TIMEOUT_MS}ms`), TIMEOUT_MS);
}

process.on('SIGINT', () => stop('收到 SIGINT'));
process.on('SIGTERM', () => stop('收到 SIGTERM'));
