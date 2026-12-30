# 生产端示例

本目录有两个可以独立启动的通用生产端示例，只依赖 Node.js 内置模块，不依赖任何特定宿主、
私有生产端、凭据或上游服务。两者都只监听 `127.0.0.1`；`--port` 支持 `0`（由系统分配端口，
启动后打印实际端口），缺省端口是 `8099`，也可用环境变量 `PORT` 指定。

| 文件 | 作用 |
| --- | --- |
| `minimal-producer.mjs` | 最小只读读数源：只有 `GET /snapshot`，用于展示最小成功读数与故障开关。 |
| `interactive-producer.mjs` | 交互式示例：`GET /snapshot` 读数源，加上独立的 `GET /menu`（SSE 菜单流）与 `POST /menu`（指令回传）。 |
| `producer-common.mjs` | 两个示例共用的端口解析、回环监听、`/snapshot` 读数快照与故障开关、请求正文读取与 JSON 应答辅助函数。 |

## 启动

在仓库根目录：

```powershell
node examples\producer\minimal-producer.mjs --port 0
node examples\producer\interactive-producer.mjs --port 0
```

启动日志会打印实际地址，例如：

```text
deskfeed example (interactive) listening on http://127.0.0.1:51234
  snapshot URL: http://127.0.0.1:51234/snapshot
  menu URL:     http://127.0.0.1:51234/menu
```

## 最小只读读数源

`minimal-producer.mjs` 只处理 `GET /snapshot`：返回一份合法的 v1 读数快照，不接受指令
`POST`（返回 405），也不包含任何菜单字段。菜单由 `interactive-producer.mjs` 的独立菜单源演示。

快照字段与失效规则见 [docs/protocol.md](../../docs/protocol.md)；`/snapshot` 的查询开关：

| 参数 | 行为 |
| --- | --- |
| `?clear=1` | 返回 `{"version":1,"items":[]}`：合法清空，不是失败。 |
| `?expired=1` | 带条目，但 `expiresAtMs` 已经是过去时间（验证“首份即过期也接纳内容并染红”）。 |
| `?no-expiry=1` | 不带 `expiresAtMs`（验证“不从快照年龄推断失效”）。 |
| `?ttl-ms=<n>` | 本次快照的存活时间，默认 60000 ms。 |
| `?bad=1` | 返回 `version: 2` 的非法正文（应当整份拒绝）。 |
| `?status=<code>` | 直接返回该状态码（例如 `?status=204`），不带快照正文。 |
| `?slow-headers=<ms>` | 延迟写响应头（慢头部）。 |
| `?slow-chunk=<ms>` | 分块发送正文，每块之间等待（慢滴流）。 |

`slow-*` 两个开关专门给“整次取数的墙钟预算”做压力验证。相同的 `/snapshot` 行为也由
`interactive-producer.mjs` 提供。

## 交互式生产端

`interactive-producer.mjs` 在一个回环监听上提供两个相互独立的源：

- `GET /snapshot`：与最小示例相同的只读读数快照；读数的失败、过期与恢复不影响菜单。
- `GET /menu` → SSE 菜单流；`POST /menu` → 指令回传。同一个菜单 URL 同时承担这两种请求，
  示例不返回任何重定向。

### SSE 菜单流

`GET /menu` 返回 `200` 与 `Content-Type: text/event-stream; charset=utf-8`。每个事件是
`data: <单行紧凑 JSON>` 加一个空行，没有 `event` 字段；每 15 秒发送一次 `: heartbeat` 注释行。

- 连接建立后的第一条事件必为完整的 `menu.snapshot`。
- 菜单变化时向**所有当前连接**广播改变后的完整菜单树（同形状）；`revision` 随每次变化递增。
- `epoch` 在本进程启动时生成；`streamId` 每条连接都不同，且只含 `[A-Za-z0-9_-]`。

示例菜单只有一棵根「示例菜单」：

| id | label | command | 含义 |
| --- | --- | --- | --- |
| `mode-a` | 模式 A | `select:mode-a` | 选中模式 A（√ 随当前选择移动） |
| `mode-b` | 模式 B | `select:mode-b` | 选中模式 B |
| `toggle-flag` | 开关 | `toggle:flag` | 切换一个布尔开关；`keepOpen: true`，点击后保持菜单打开 |

### 指令回传

`POST /menu` 接收与 `GET /menu` 相同的 URL、原始 UTF-8 正文，并要求 `Content-Type: application/json`
（可带 `charset=utf-8`）：

```json
{"version":1,"streamId":"stream_xxx","requestId":"req-1","menu":"example-menu","item":"mode-b","command":"select:mode-b"}
```

- 缺少或不匹配的 `Content-Type`：返回 `415`，不产生事件。
- 请求正文不合法（不是 JSON、`version` 不是 1、标识格式不对、缺字段等）：返回 `400`，不产生事件。
- `streamId` 不是当前打开的连接：返回 `409`，不产生事件。
- 请求合法且属于当前连接：先返回 `202`（只表示接收），随后才执行：
  - 选择另一个模式或切换开关：`revision` 加一，先向所有连接广播新的完整 `menu.snapshot`，
    再只向提交该指令的**原连接**发送 `command.result`，`status: "committed"`。
  - 选择当前已选中的模式：菜单不变，只向原连接发送 `command.result`，`status: "unchanged"`。
  - 菜单项不存在、`command` 与该项当前指令不一致、或指令不认识：菜单不变，只向原连接发送
    `command.result`，`status: "rejected"`，并带一行简短的 `message`。
- 其他连接可能只收到广播的菜单快照，绝不会收到属于别人的 `command.result`。
- 连接断开后该 `streamId` 立即失效：心跳定时器被清除、连接从广播集合移除。

完整规则见 [docs/protocol.md](../../docs/protocol.md) 的「菜单源」与
[docs/http.md](../../docs/http.md) 的「菜单 SSE」与「指令回传」。

## 配合 DeskFeed 使用

以下启动命令都使用**隔离实例**：`--scope` 隔开互斥体、控制窗口类名、设置与日志，`--headless`
保证不碰界面与任务栏。运行 DeskFeed 前先按 [docs/building.md](../../docs/building.md) 构建；
验证时任选一个示例，把启动日志打印的实际端口填入 URL。

```powershell
# 只读读数源（另开一个窗口）
node examples\producer\minimal-producer.mjs --port 8099

# 隔离实例：--scope 与 --headless 必须同时带上
.\.agent\build\debug\bin\deskfeed.exe --scope demo --headless --url "http://127.0.0.1:8099/snapshot"
.\.agent\build\debug\bin\deskfeed.exe --scope demo --inspect
.\.agent\build\debug\bin\deskfeed.exe --scope demo --quit
```

交互式示例同时演示独立的菜单源；菜单源地址可以与读数地址不同源，未配置时不建立任何菜单连接：

```powershell
# 交互式示例（另开一个窗口）
node examples\producer\interactive-producer.mjs --port 8099

# 隔离实例：--url 是读数源，--menu-url 是独立的菜单源
.\.agent\build\debug\bin\deskfeed.exe --scope demo --headless `
  --url "http://127.0.0.1:8099/snapshot" --menu-url "http://127.0.0.1:8099/menu"
.\.agent\build\debug\bin\deskfeed.exe --scope demo --inspect
.\.agent\build\debug\bin\deskfeed.exe --scope demo --quit
```

`--headless` 可换成 `--no-inject`（同样隔离、不碰任务栏）；未明确授权时不要省略这两类隔离开关。
`--inspect` 的退出码与输出要用 `Start-Process -Wait -PassThru -RedirectStandardOutput ...`
获取，见 [docs/testing.md](../../docs/testing.md)。

只量一次 HTTP 取数（不建互斥体、不开窗口、不注入）：

```powershell
.\.agent\build\debug\bin\deskfeed-check.exe --url "http://127.0.0.1:8099/snapshot" --report json
```
