#!/usr/bin/env node
'use strict';

/**
 * WebSocket 客户端自测：模拟 GD 音乐台网页，向本机 8616 推送歌词。
 *
 * 使用 Node.js 24 内置的全局 WebSocket（零 npm 依赖），所以它同时也验证了
 * server.js 的 RFC6455 握手能被标准客户端接受。
 *
 * 用法：
 *   node test_client.js
 *   node test_client.js --port 8616 --host 127.0.0.1
 *
 * 发送顺序：
 *   1. 网页同款握手文本（服务端应忽略）
 *   2. "译文\n原文"        -> 设备收到 text=原文 trans=译文
 *   3. "只有原文没有译文"  -> 设备收到 text=只有原文没有译文 trans=""
 *   4. ""                  -> 设备收到 clear
 */

/** 读取 `--name value` 或 `--name=value`。 */
function readArg(name, fallback) {
  const argv = process.argv.slice(2);
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === name && i + 1 < argv.length) return argv[i + 1];
    if (argv[i].startsWith(name + '=')) return argv[i].slice(name.length + 1);
  }
  return fallback;
}

const HOST = readArg('--host', '127.0.0.1');
const PORT = Number(readArg('--port', '8616'));
if (!Number.isInteger(PORT) || PORT < 1 || PORT > 65535) {
  console.error(`[test-client] 无效端口：${PORT}`);
  process.exit(1);
}
const URL = `ws://${HOST}:${PORT}`;

/** 与 GD 网页实际发送的内容一致。 */
const MESSAGES = [
  'GD音乐台 - 桌面歌词已连接\nGDMusic - Desktop Lyrics Connected',
  '译文\n原文',
  '只有原文没有译文',
  '',
];

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function main() {
  console.log(`[test-client] 连接 ${URL} ……`);
  const ws = new WebSocket(URL);

  const opened = await new Promise((resolve) => {
    const timer = setTimeout(() => resolve(false), 5000);
    ws.addEventListener(
      'open',
      () => {
        clearTimeout(timer);
        console.log('[test-client] WebSocket 握手成功（101 Switching Protocols）');
        resolve(true);
      },
      { once: true },
    );
    ws.addEventListener(
      'error',
      () => {
        clearTimeout(timer);
        resolve(false);
      },
      { once: true },
    );
  });

  if (!opened) {
    console.error('[test-client] 连接失败：请先启动 node server.js，并确认端口未被占用');
    process.exitCode = 1;
    return;
  }

  // 连接建立后按网页节奏逐条发送
  for (const message of MESSAGES) {
    ws.send(message);
    console.log(`[test-client] -> ${JSON.stringify(message)}`);
    await sleep(800);
  }

  // 正常关闭握手；最多等 1.5 秒，避免服务端无响应时卡死
  await new Promise((resolve) => {
    const timer = setTimeout(resolve, 1500);
    ws.addEventListener(
      'close',
      () => {
        clearTimeout(timer);
        resolve();
      },
      { once: true },
    );
    ws.close(1000, 'test done');
  });

  console.log('[test-client] 全部消息发送完毕，连接已关闭');
}

main().catch((err) => {
  console.error('[test-client] 未预期错误：' + err.message);
  process.exitCode = 1;
});
