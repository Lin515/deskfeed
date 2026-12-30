// 两个生产端示例共用的小工具：命令行端口解析、回环监听、读数快照与故障开关、
// 请求正文读取与 JSON 应答。只使用 Node.js 内置模块，不读取任何私有仓库、凭据或上游服务。

export function parsePort(argv) {
  let raw = process.env.PORT ?? '8099';
  for (let index = 0; index < argv.length; index += 1) {
    const arg = argv[index];
    if (arg === '--port') {
      if (index + 1 >= argv.length) throw new Error('--port 需要一个端口值');
      raw = argv[index + 1];
      index += 1;
    } else if (arg.startsWith('--port=')) {
      raw = arg.slice('--port='.length);
    } else {
      throw new Error(`未知参数：${arg}`);
    }
  }
  if (String(raw).trim() === '') throw new Error('端口不能为空');
  const port = Number(raw);
  if (!Number.isInteger(port) || port < 0 || port > 65535) {
    throw new Error('端口必须是 0 到 65535 的整数');
  }
  return port;
}

export function listenLoopback(server, port, onListening) {
  server.once('error', (error) => {
    console.error(`无法在 127.0.0.1:${port} 监听：${error.message}`);
    process.exitCode = 1;
  });
  server.listen(port, '127.0.0.1', onListening);
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, Number(ms) || 0));

function snapshot(now, queries) {
  const ttl = Number(queries.get('ttl-ms') ?? 60000);
  const expires = queries.get('expired') === '1' ? now - 1000 : now + ttl;
  const items = [
    { id: 'cpu', label: 'CPU', value: '54℃', state: 'ok', detail: '最近一次采样结果' },
    { id: 'disk', label: '磁盘', value: '剩余 68%', state: 'warn' },
  ];
  const body = { version: 1, items };
  if (queries.get('no-expiry') !== '1') body.expiresAtMs = expires;
  return body;
}

// GET /snapshot 的唯一实现：只读读数；不读取、不返回任何菜单状态。
export async function serveSnapshot(response, queries) {
  if (queries.has('status')) {
    response.writeHead(Number(queries.get('status')), { 'Content-Type': 'text/plain' });
    response.end();
    return;
  }
  if (queries.get('slow-headers')) await sleep(queries.get('slow-headers'));

  let text;
  if (queries.get('clear') === '1') {
    text = JSON.stringify({ version: 1, items: [] });
  } else if (queries.get('bad') === '1') {
    text = JSON.stringify({ version: 2, items: [] });
  } else {
    text = JSON.stringify(snapshot(Date.now(), queries));
  }

  response.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
  const slowChunk = queries.get('slow-chunk');
  if (slowChunk) {
    const chunk = Math.max(1, Math.ceil(text.length / 4));
    for (let offset = 0; offset < text.length; offset += chunk) {
      response.write(text.slice(offset, offset + chunk));
      await sleep(slowChunk);
    }
    response.end();
    return;
  }
  response.end(text);
}

export function sendJson(response, status, body, extraHeaders = {}) {
  const text = JSON.stringify(body);
  response.writeHead(status, {
    'Content-Type': 'application/json; charset=utf-8',
    'Content-Length': Buffer.byteLength(text),
    ...extraHeaders,
  });
  response.end(text);
}

export function readBody(request, limit = 64 * 1024) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    let tooLarge = false;
    request.on('data', (chunk) => {
      size += chunk.length;
      if (size > limit) {
        if (!tooLarge) {
          tooLarge = true;
          const error = new Error('请求正文过大');
          error.code = 'TOO_LARGE';
          reject(error);
        }
        return;
      }
      chunks.push(chunk);
    });
    request.on('end', () => {
      if (!tooLarge) resolve(Buffer.concat(chunks).toString('utf8'));
    });
    request.on('error', reject);
  });
}
