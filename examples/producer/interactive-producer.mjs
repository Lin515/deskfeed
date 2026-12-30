// DeskFeed 交互式生产端示例（不依赖任何私有生产端或第三方依赖）。
//
//   node examples/producer/interactive-producer.mjs [--port 8099]
//
// 两个相互独立的源（同一菜单 URL 同时承担 GET SSE 与 POST 指令）：
//   GET  /snapshot  只读读数快照，支持与 minimal-producer.mjs 相同的故障开关
//   GET  /menu      SSE：首条完整 menu.snapshot，之后每次变化向全部连接广播完整快照
//   POST /menu      指令：202 只表示接收；执行后只向原连接发送 command.result
//
// 菜单内容只是通用示例：在“模式 A / 模式 B”之间选择，或切换“开关”；不依赖特定宿主。

import { randomBytes } from 'node:crypto';
import { createServer } from 'node:http';
import { listenLoopback, parsePort, readBody, sendJson, serveSnapshot } from './producer-common.mjs';

const HEARTBEAT_MS = 15_000;
const TOKEN = /^[A-Za-z0-9_-]{1,128}$/;
const token = () => randomBytes(12).toString('base64url');

const epoch = `epoch_${token()}`;
let revision = 0;
const state = { mode: 'a', flag: false };
const connections = new Map(); // streamId -> connection

function menuTree() {
  return [
    {
      id: 'example-menu',
      label: '示例菜单',
      children: [
        { id: 'mode-a', label: '模式 A', command: 'select:mode-a', checked: state.mode === 'a' },
        { id: 'mode-b', label: '模式 B', command: 'select:mode-b', checked: state.mode === 'b' },
        { id: 'toggle-flag', label: '开关', command: 'toggle:flag', checked: state.flag, keepOpen: true },
      ],
    },
  ];
}

function sendEvent(connection, event) {
  if (connection.closed || connection.response.destroyed || connection.response.writableEnded) return;
  // JSON.stringify 产出单行紧凑 JSON；每个事件一个 data 行，空行结束。
  connection.response.write(`data: ${JSON.stringify(event)}\n\n`);
}

function sendSnapshot(connection) {
  sendEvent(connection, {
    version: 1,
    type: 'menu.snapshot',
    epoch,
    revision,
    streamId: connection.streamId,
    menus: menuTree(),
  });
}

function openMenuStream(request, response) {
  const streamId = `stream_${token()}`;
  const connection = { streamId, response, closed: false, heartbeat: null };
  connections.set(streamId, connection);
  response.writeHead(200, {
    'Content-Type': 'text/event-stream; charset=utf-8',
    'Cache-Control': 'no-cache',
    Connection: 'keep-alive',
  });
  response.flushHeaders();
  request.socket?.setNoDelay(true);

  const cleanup = () => {
    if (connection.closed) return;
    connection.closed = true;
    clearInterval(connection.heartbeat);
    connections.delete(streamId);
    console.log(`[menu] connection closed; open=${connections.size}`);
  };
  response.on('close', cleanup);
  response.on('error', cleanup);

  connection.heartbeat = setInterval(() => {
    if (!connection.closed) response.write(': heartbeat\n\n');
  }, HEARTBEAT_MS);
  connection.heartbeat.unref();

  sendSnapshot(connection); // 首条事件必须是完整 menu.snapshot
  console.log(`[menu] connection opened; open=${connections.size}`);
}

function findLeaf(node, itemId) {
  if (typeof node.command === 'string') return node.id === itemId ? node : null;
  for (const child of node.children ?? []) {
    const found = findLeaf(child, itemId);
    if (found) return found;
  }
  return null;
}

function applyCommand(payload) {
  const root = menuTree().find((menu) => menu.id === payload.menu);
  const leaf = root ? findLeaf(root, payload.item) : null;
  if (!leaf) return { status: 'rejected', message: 'unknown menu item' };
  if (leaf.command !== payload.command) return { status: 'rejected', message: 'command does not match item' };
  if (leaf.enabled === false) return { status: 'rejected', message: 'item is disabled' };
  if (payload.command === 'select:mode-a' || payload.command === 'select:mode-b') {
    const next = payload.command === 'select:mode-a' ? 'a' : 'b';
    if (state.mode === next) return { status: 'unchanged' };
    state.mode = next;
    return { status: 'committed', changed: true };
  }
  if (payload.command === 'toggle:flag') {
    state.flag = !state.flag;
    return { status: 'committed', changed: true };
  }
  return { status: 'rejected', message: 'unknown command' };
}

function validateCommandRequest(payload) {
  if (!payload || typeof payload !== 'object' || Array.isArray(payload)) return 'body must be a JSON object';
  if (payload.version !== 1) return 'version must be 1';
  if (typeof payload.streamId !== 'string' || !TOKEN.test(payload.streamId)) return 'invalid streamId';
  if (typeof payload.requestId !== 'string' || !TOKEN.test(payload.requestId)) return 'invalid requestId';
  for (const field of ['menu', 'item', 'command']) {
    if (typeof payload[field] !== 'string' || payload[field].length === 0) return `invalid ${field}`;
  }
  return null;
}

function hasJsonContentType(request) {
  const raw = request.headers['content-type'];
  if (typeof raw !== 'string') return false;
  const [mediaType, ...params] = raw.split(';').map((part) => part.trim());
  if (mediaType.toLowerCase() !== 'application/json') return false;
  for (const param of params) {
    const match = /^charset\s*=\s*(?:"([^"]+)"|([^;\s]+))$/i.exec(param);
    if (!match) return false;
    const charset = (match[1] ?? match[2]).toLowerCase();
    if (charset !== 'utf-8' && charset !== 'utf8') return false;
  }
  return true;
}

function executeCommand(origin, payload) {
  // 断线后不再启动尚未开始的指令；结果未知由消费端重新同步。
  if (origin.closed) {
    console.log('[menu] command skipped; connection closed');
    return;
  }
  const outcome = applyCommand(payload);
  if (outcome.changed) {
    revision += 1;
    for (const connection of connections.values()) sendSnapshot(connection);
  }
  // 有变化时上面的广播已经把新全树发给原连接；结果只发给提交指令的原连接。
  if (!origin.closed) {
    const event = {
      version: 1,
      type: 'command.result',
      requestId: payload.requestId,
      status: outcome.status,
      revision,
    };
    if (outcome.message) event.message = outcome.message;
    sendEvent(origin, event);
  }
  console.log(`[menu] command ${outcome.status}; revision=${revision}`);
}

async function acceptCommand(request, response) {
  if (!hasJsonContentType(request)) {
    request.resume();
    sendJson(response, 415, { error: 'Content-Type must be application/json' });
    return;
  }
  let text;
  try {
    text = await readBody(request, 64 * 1024);
  } catch (error) {
    if (!response.destroyed) sendJson(response, error.code === 'TOO_LARGE' ? 413 : 400, { error: error.message });
    return;
  }
  let payload;
  try {
    payload = JSON.parse(text);
  } catch {
    sendJson(response, 400, { error: 'invalid JSON' });
    return;
  }
  const problem = validateCommandRequest(payload);
  if (problem) {
    sendJson(response, 400, { error: problem });
    return;
  }
  const origin = connections.get(payload.streamId);
  if (!origin) {
    sendJson(response, 409, { error: 'streamId is not a current connection' });
    return;
  }
  // 202 只表示接收；执行与回执放到响应写出之后。
  response.writeHead(202);
  response.end();
  setImmediate(() => executeCommand(origin, payload));
}

async function handleRequest(request, response) {
  const url = new URL(request.url ?? '/', 'http://127.0.0.1');
  if (url.pathname === '/snapshot') {
    if (request.method !== 'GET') {
      sendJson(response, 405, { error: 'GET only' }, { Allow: 'GET' });
      return;
    }
    await serveSnapshot(response, url.searchParams);
    return;
  }
  if (url.pathname === '/menu') {
    if (request.method === 'GET') {
      openMenuStream(request, response);
      return;
    }
    if (request.method === 'POST') {
      await acceptCommand(request, response);
      return;
    }
    sendJson(response, 405, { error: 'GET or POST only' }, { Allow: 'GET, POST' });
    return;
  }
  sendJson(response, 404, { error: 'not found' });
}

let port;
try {
  port = parsePort(process.argv.slice(2));
} catch (error) {
  console.error(error.message);
  process.exit(1);
}

const server = createServer((request, response) => {
  handleRequest(request, response).catch((error) => {
    console.error(error);
    if (!response.headersSent && !response.destroyed) sendJson(response, 500, { error: 'internal error' });
    else response.destroy();
  });
});

listenLoopback(server, port, () => {
  const actual = server.address().port;
  console.log(`deskfeed example (interactive) listening on http://127.0.0.1:${actual}`);
  console.log(`  snapshot URL: http://127.0.0.1:${actual}/snapshot`);
  console.log(`  menu URL:     http://127.0.0.1:${actual}/menu`);
});
