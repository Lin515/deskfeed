// DeskFeed 最小只读生产端示例（不依赖任何私有生产端、无第三方依赖）。
//
// 只实现读数源：GET /snapshot 返回合法的 v1 读数快照。不接受任何指令 POST，
// 也不承载菜单；独立的菜单源见 interactive-producer.mjs。
//
//   node examples/producer/minimal-producer.mjs [--port 8099]
//
// 查询开关见 examples/producer/README.md：?clear=1 ?expired=1 ?no-expiry=1
// ?ttl-ms=<n> ?bad=1 ?status=<code> ?slow-headers=<ms> ?slow-chunk=<ms>。

import { createServer } from 'node:http';
import { listenLoopback, parsePort, sendJson, serveSnapshot } from './producer-common.mjs';

let port;
try {
  port = parsePort(process.argv.slice(2));
} catch (error) {
  console.error(error.message);
  process.exit(1);
}

const server = createServer(async (request, response) => {
  try {
    const url = new URL(request.url ?? '/', 'http://127.0.0.1');
    if (url.pathname !== '/snapshot') {
      sendJson(response, 404, { error: 'not found' });
      return;
    }
    if (request.method !== 'GET') {
      sendJson(response, 405, { error: 'GET only' }, { Allow: 'GET' });
      return;
    }
    await serveSnapshot(response, url.searchParams);
  } catch (error) {
    console.error(error);
    if (!response.headersSent) sendJson(response, 500, { error: 'internal error' });
    else if (!response.writableEnded) response.end();
  }
});

listenLoopback(server, port, () => {
  const actual = server.address().port;
  console.log(`deskfeed example producer listening on http://127.0.0.1:${actual}/snapshot`);
});
