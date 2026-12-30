# 命令、单实例与生命周期

## 命令行

冻结的四种形式：

```text
deskfeed.exe --url "<URL>" --pid <PID>   设置/切换地址，并绑定指定生产者进程（默认允许接管现有实例）
deskfeed.exe --url "<URL>"               设置/切换地址，同时解除原来的 PID 绑定，转为独立生命周期
deskfeed.exe --quit-if-bound <PID>       仅当前绑定 PID 匹配时正常退出
deskfeed.exe                             无参数：已有实例不接管；否则用最后保存的地址独立启动
```

行为：

- `--pid` 必须与 `--url` 同时使用；单独的 `--pid` 拒绝。`--pid` 等于调用方自己的 PID、`0`
  或 `4`（System）都拒绝。
- 单实例范围是**同一 Windows 用户、同一登录会话**，由命名互斥体仲裁；第二个进程只转发命令或
  失败退出，不做取数、不注入、不启动任何常驻工作。
- 已有实例时通过 IPC 转发**原始命令参数**；接收端重新校验并提交，不在窗口消息处理器里等待网络。
- 默认允许抢占，以最后一份有效接管请求为准，不弹确认。
- URL 按完整输入字符串比较：不猜测大小写、转义或尾斜杠是否等价。**带 PID 的命令即使 URL 相同也
  必须实际执行重绑**。
- `--menu-url` 必须与 `--url` 一起使用；省略 `--menu-url` 会清空已保存的菜单源（接管把
  `[menu] url` 写成空值），显式空地址属于用法错误。菜单源地址与数据源地址可以不同源。
- 数据源地址与菜单源地址各自按完整输入字符串比较。只改数据源 URL 而菜单源地址不变时，菜单连接与
  当前菜单保持不变；菜单源地址更换或被清空时，旧连接与旧菜单独立换代、清空。
- 两个地址在命令被成功接纳时一并持久化；PID、进程句柄、绑定代次**永不持久化**。
- 设置文件里手写的 `[menu] url` 独立生效：即使没有数据源地址（读数显示“未配置 URL”），菜单源
  仍会连接并提供菜单。
- PID 不存在、已退出、无法访问或不合法时，拒绝**整条命令**；保持原磁盘 URL、运行时 URL、绑定与
  缓存不变。首次启动同样报错并退出。
- URL 或菜单源地址校验失败、保存失败都会拒绝整条接管，原配置、绑定、缓存与菜单均不变。
- 绑定用进程句柄等待退出（`SYNCHRONIZE`），不轮询 PID，也不自动绑定短命的转发进程。
- 新绑定生效后，旧生产者退出不得关闭当前实例；旧 HTTP 请求迟到也不得覆盖新源。

### 附加开关（实施层，不改变上面四种形式）

| 开关 | 作用 |
| --- | --- |
| `--quit` | 无条件正常退出运行中的实例。 |
| `--wait-exit-ms <1..60000>` | 只与 `--quit` / `--quit-if-bound` 同用：确认被接受后**等到实例进程真的退出**才返回 0。缺省 0 = 旧语义（只等 IPC 确认）。见下面“条件退出与等到实例真的退出”。 |
| `--inspect` / `--dump-state` | 查询运行中的实例并打印一行 JSON；不会新建实例。 |
| `--poll-ms` / `--retry-ms` / `--timeout-ms <毫秒>` | 随 `--url` 一起提交调度配置；越界值夹到边界。 |
| `--menu-url <URL>` | 随 `--url` 一起提交独立的菜单源地址（可与数据源不同源）；只能与 `--url` 同用，省略即清空已保存的菜单源，显式空地址是用法错误。菜单源与读数源相互独立，见下面“菜单源连接与指令回传”。 |
| `--scope <名字>` / `--test-instance <名字>` | 隔离命名空间（互斥体、控制窗口类名、设置文件、日志）。名字限 `[A-Za-z0-9_-]`、长度 1..32，其它一律用法错误；显式空串也拒绝。环境变量 `DESKFEED_SCOPE` / `DESKFEED_TEST_INSTANCE` 提供同样的作用（开关优先）。 |
| `--state-dir <目录>` | 本次运行改用该目录下的 `settings.ini`。 |
| `--headless` | 本次运行既不显示悬浮窗，也不做任何任务栏/注入工作（不落盘）。 |
| `--no-inject` / `--no-taskbar` | 本次运行不碰任务栏（不落盘）。 |
| `--hidden` | 本次运行悬浮窗保持隐藏（不落盘）。 |
| `--mock` | 只是 `--headless` 的别名；**不伪造、不改变任何数据行为**。 |
| `--frame-mailbox` | 按 `--scope` 建一块隔离的显示邮箱，**只给离线验收用**：必须与 `--scope` 以及 `--headless` / `--no-inject` 同时出现；它只建命名对象，不碰界面。建不起来就是启动失败（不静默继续）。 |
| `-h` / `--help` / `/?` | 打印用法。 |

隔离实例永远不会打开生产命名空间的对象，所以既不会抢生产实例的单例，也不会被它挡住。

## 启动顺序（不得颠倒）

1. 仲裁单实例（命名互斥体）。
2. 建立并接好控制窗口（接收端就绪）。
3. 才截断日志、写运行状态、启动取数线程与（已配置时的）菜单源连接。

在接收端就绪之前不做第 3 步，是为了让第二个实例的转发命令不会撞上一个还没准备好接收的实例。

## 控制通道

- 命名互斥体仲裁单实例；一个稳定的隐藏窗口接受 `WM_COPYDATA`；发送端用有界的
  `SendMessageTimeoutW`。
- 载荷是“协议版本 + 操作码 + 发送方 PID + 参数表”的二进制形式，**不包含发送进程的私有地址**；
  接收端在窗口消息处理器里把参数复制出来，绝不保存 `lpData` 指针。
- 载荷长度、参数个数、参数长度都有上限（64 KiB / 64 项 / 每项 4 KiB），越界即拒绝。
- 动作请求（立刻刷新、叫出悬浮窗、保存托盘屏幕集合、**回传生产端菜单指令**）与命令行共用同一条
  通道与同一份命名；接收端核对发送方 PID 是不是当前任务栏属主。`Accepted` 只表示请求已排进主进程
  的消息队列，不表示指令 POST 已经发到菜单源、更不表示生产端已经处理完；指令结果只由主进程从原
  菜单连接读取。
- 命令与接收端都只按**同一 Windows 用户**工作：命名对象带当前用户 SID 的短哈希并只授权给当前
  用户；接收端还会核对发送方进程的属主与自身一致。
- **与 `explorer.exe` 同在中完整性**：任务栏负载运行在 `explorer.exe`（中完整性）里，它发回的
  `WM_COPYDATA` 只在主进程不高于中完整性时才不会被 UIPI 拒绝。所以会碰任务栏的启动（`Start` /
  `Apply`，且没有 `--headless` / `--no-taskbar`）一旦发现自己高于中完整性（典型情形：被管理员权限
  的宿主拉起），会在拿单实例互斥体**之前**用同一用户、同一会话的中完整性令牌重启自己，然后以 `0`
  退出；已经有实例在监听时这条命令只是转发，不做这次重启。`--headless` / `--no-taskbar` 根本不碰
  任务栏，按原完整性运行。降权只是把完整性放到与交互桌面一致，令牌仍属于同一用户，不是权限绕过。
  隔离实例（`--scope`）可以用 `DESKFEED_TEST_NO_DEELEVATE=1` 关掉这次重启（离线用例的宿主可能
  本身是管理员）；生产实例（scope 为空）不接受这个开关。

## 配置事务与失败顺序

一次接管按固定顺序提交：

1. 校验数据源 URL 与（给出时）菜单源 URL（都只接受 http/https，且主机名非空）；`--menu-url` 不与
   `--url` 同用是用法错误。
2. 打开生产者进程句柄并**准备**等待者（此阶段失败不碰旧绑定）。
3. 把数据源 URL、菜单源 URL（省略 `--menu-url` 时写成空值）与随命令给出的调度值写进设置文件
   （同目录临时文件 + 刷盘 + 原子替换）。失败则放弃准备阶段，旧绑定、旧运行时状态与旧菜单不变。
4. 提交运行时：数据源 URL 更换时递增数据源代次、清空旧源缓存、取消旧源在途取数并立刻取新源；
   菜单源 URL 更换时递增菜单代次、关闭旧菜单连接、清空当前菜单与旧连接上的未决指令并按新地址重连，
   清空菜单源时只关闭并清空、不建立新连接，菜单源 URL 不变时保留现有连接、当前菜单与在途指令
   （只换数据源不影响菜单）；然后提交绑定（或解除绑定）。

设置文件写入只改自己负责的那一行，其它栏目、键、注释与顺序原样保留（见
[configuration.md](configuration.md)）。

## 绑定与代次

- 绑定持 `SYNCHRONIZE` 句柄等待退出，等待线程只负责在退出时投递一条带**绑定代次**的消息。
- 主进程只认当前代次：旧绑定的退出回调不会关闭已经切到新生产者的实例。
- 数据源也有代次：换源时递增，旧源迟到的 HTTP 结果按代次丢弃，不会覆盖新源。
- 菜单源也有代次：换掉或清空菜单源时递增；旧连接迟到的事件、结果与未决指令按代次丢弃，不会串到
  新连接（新连接有新的 `streamId`）。
- 绑定到同一个 PID 的“进程已退出”竞态：准备阶段会再确认一次；若进程恰好在提交后立刻退出，
  按“生产者已退出”正常收尾，而不是假装绑定成功。

## 菜单源连接与指令回传

菜单源是读数源之外的可选网络源，只在主进程里连接，显示面不直连。

- **连接形态**：对菜单源地址原样发 GET，接收 UTF-8 的 `text/event-stream`，不跟随重定向。每条
  事件是一行 `data: <单行紧凑 JSON>` 加空行，不需要 `event` 字段；注释行是心跳（生产端每
  15 秒发一次）；单条 data JSON 上限 1 MiB。读取入口是 `http_sse`：阻塞单次连接，回调每次拿到
  一条完整 data JSON，返回 false 停止。
- **菜单快照事件**：
  `{"version":1,"type":"menu.snapshot","epoch":...,"revision":...,"streamId":...,"menus":[...]}`。
  连接上的第一条事件必须是完整的菜单快照，后续事件仍是同形状的全量替换。`epoch` 是生产端代次；
  `streamId` 每条连接唯一；`revision` 是非负安全整数，同一条连接内单调增长，只有新连接的首包
  才重置；`epoch` / `streamId` / `requestId` 都是 ASCII `[A-Za-z0-9_-]`、长度 1..128。
  `menus` 必填，允许空数组，菜单树形状与 `keepOpen` 等字段见 [protocol.md](protocol.md)。
- **校验失败**：畸形事件、非法字段或超限视为连接失效，断开后重连；同一条连接上重复或旧的
  `revision` 丢弃，不重复应用。主进程还判定连接级规则：首条必须是 `menu.snapshot`、同一连接内
  `revision` 单调增长且 `epoch` / `streamId` 不变、`command.result` 的 `requestId` 对应本连接上
  pending 的指令。
- **与读数独立**：菜单不随读数请求失败、快照过期或读数源切换而失效；菜单断连也不改变读数健康。
  没有菜单源时不建立任何菜单连接，也不发送任何菜单指令。
- **断开与重连**：连接断开时当前菜单树保留但整体置灰不可点；重连成功后以新连接的首个菜单快照重新
  同步并恢复可点。结果未知的指令不会重放。
- **点击与指令**：用户点中菜单叶子后，主进程把当前连接的 `streamId` 与一个 `requestId` 连同
  `menu`（菜单根 id）、`item`（被点节点 id）、`command`（指令原文）POST 到同一菜单源地址，
  正文是
  `{"version":1,"streamId":...,"requestId":...,"menu":...,"item":...,"command":...}`；
  不跟随重定向。`202` 只表示生产端已接收，执行结果只从**原连接**上的
  `{"version":1,"type":"command.result","requestId":...,"status":...,"revision":...,"message":...}`
  读取；`status` 为 `committed` / `unchanged` / `rejected` / `conflict` / `failed`，
  `message` 可选、非空单行纯文本、不超过 256 UTF-8 字节。若结果前先发了菜单快照，结果的
  `revision` 与该快照相同。
- **顺序与显示**：指令有变化时，生产端先在该连接发改变后的完整菜单快照，再发结果；没有变化时只发
  结果。主进程只在收到菜单快照事件时更新菜单树与勾选；结果不携带菜单内容。
- **pending 与失败**：同一条指令在结果回来前，对应菜单项暂时禁点，不乐观翻勾；断开或等待结果超时
  都视为结果未知——不重试、不排队、不补取、不比较菜单，也不改勾选；重连后重新同步。更换菜单源或
  退出时丢弃旧连接上的未决指令。
- **授权与日志**：指令原文原样写入本机日志，不做遮蔽；菜单源地址在日志与 `--inspect` 中脱敏。

## 返回值与不确定性

| 退出码 | 含义 |
| ---: | --- |
| 0 | 命令已被接受，或条件退出无需操作（`--quit-if-bound` 不匹配、没有实例等），或带 `--wait-exit-ms` 时**已确认实例进程真的退出**。 |
| 2 | 用法错误（未知参数、`--pid` 或 `--menu-url` 缺 `--url`、空地址、非法实例名、`--wait-exit-ms` 越界或与别的命令同用等）。 |
| 3 | PID 不合法（保留给更细的 PID 分类；当前实现把 PID 问题统一归到 6）。 |
| 4 | 配置保存失败。 |
| 5 | IPC 超时、没有实例（`--inspect`），或**拿不到/等不到“实例真的退出”的证据**（`--wait-exit-ms`）。 |
| 6 | 命令被拒绝（地址非法、PID 不存在/已退出、绑定失败、正在收尾的实例拒绝接管等）。 |
| 7 | 内部错误（含互斥体仲裁失败、`--inspect` 结果文件读不到）。 |

- **接受命令不等于取数成功**：确认不等待 GET 完成，也不等待菜单连接建立或菜单指令结果。
- **IPC 超时说明没有收到确认，不能保证命令没有执行**。不能因此强杀、重开或制造第二个常驻实例。
- `--quit-if-bound` 在没有实例、没有绑定或 PID 不匹配时**成功返回**，且不启动接收窗口或数据进程。

### 条件退出与“等到实例真的退出”

缺省（`wait_exit_ms == 0`）时 `--quit` / `--quit-if-bound` 只等 IPC 确认。**确认不等于实例已经退出**：
接收端应答 `Accepted` 之后还要停取数、释放绑定、关控制窗口、退进程。

`--wait-exit-ms <1..60000>` 走一条刻意 fail closed 的路径，它只对 `--quit` / `--quit-if-bound` 生效
（与别的命令同用是用法错误）：

1. 发送**之前**从控制窗口属主取一个 `SYNCHRONIZE` 句柄，并在真正发送前再核一次“窗口还在、属主还是同一个
   PID、句柄还没触发”——防止 `HWND` 被复用之后把请求发给另一个实例；
2. 找不到控制窗口、属主不合法、`OpenProcess(SYNCHRONIZE)` 失败、或发送前身份发生变化 ⇒ **返回 5 且
   **不**发送 IPC**：没有任何“实例是否真的退出”的证据，绝不退化成“只等确认”；
3. 收到 `Accepted` 之后才等那个**发送前捕获的**句柄：在期限内触发 ⇒ 返回 0；到点仍未触发 ⇒ 返回 5
   （命令已被接受、实例可能稍后退出），**绝不补杀、绝不重开、绝不制造第二个常驻实例**；
4. `NotBound`（条件不匹配）⇒ 返回 0 且不等待；`Rejected` / `BadRequest` ⇒ 返回 6。

没有实例时（互斥体没被占）`--quit` / `--quit-if-bound` 一律返回 0 且什么都不做；持有互斥体但控制窗口
已经不在（实例正在收尾：收尾顺序是先关窗口再退进程）时返回 5。这条等待路径**不套用**“窗口不在就当成
没有实例”的启发式——窗口不在不代表进程已经退出。条件退出的接受端还会按**绑定代次**重新核验：投递之后
若已经有新的生产者接管，那条条件退出被丢弃（不退出）。

`--wait-exit-ms` 是通用的“等目标进程结束”开关，不绑定任何私有调用方；不写它时行为与从前逐字一致。

## `--inspect` 输出

`--inspect` 通过同一条控制通道查询运行中的实例；主进程把结果写成
`%LOCALAPPDATA%\DeskFeed[\test-<scope>]\inspect-<发送方 PID>.json`，客户端读完即删。
主进程不会按客户端给的任意路径写文件。

```json
{"instance":"acc1","masterPid":1234,
 "runtimeUrl":"http://127.0.0.1:8099/snapshot","runtimeUrlRedacted":false,
 "diskUrl":"http://127.0.0.1:8099/snapshot","configured":true,
 "menuUrl":"http://127.0.0.1:8099/menu","menuConfigured":true,"menuGeneration":1,
 "menuConnection":"connected","menuRevision":2,"menuPendingCount":0,
 "menuFeedback":null,"menuRootCount":1,
 "boundPid":null,"sourceGeneration":2,"bindingGeneration":1,
 "schedule":{"pollMs":30000,"retryMs":5000,"timeoutMs":8000},
 "nextFetchInMs":12500,
 "taskbarScreens":{"configured":true,"enabled":["\\\\?\\DISPLAY#PHLC226#5&81de98e&0&UID8451#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"]},
 "view":{"kind":"content","alarm":false,"failure":"none","reason":"",
         "items":[{"id":"cpu","label":"CPU","value":"54℃","state":"ok","detail":""}]},
 "hasSnapshot":true,"expired":false,"receivedAtMs":1791825410342,"expiresAtMs":1791825470339}
```

- `view.kind`：`waiting` / `content` / `error`。`content` 表示**已经接纳一份快照**；`view.items`
  在 `waiting` / `error` 下恒为空数组，而合法的 `items: []` 仍然是 `content`（清空内容不算失败）。
- `view.alarm`：整个视图处于失效/红色呈现时为 `true`，即 `view.failure != "none"` 或
  `expired == true`；健康时为 `false`。
- `view.failure`：`none` / `no-url` / `transport` / `timeout` / `http-status` / `redirect` /
  `too-large` / `encoding` / `parse` / `validation` / `internal`。它**不是**检查器输出的 `kind`：
  检查器按取数层的原因分类（`invalid-url` / `connect` / `send` / `receive` / `empty` /
  `aborted` …，表见 [http.md](http.md)），两者按下面的规则对应——
  `invalid-url` / `connect` / `send` / `receive` → `transport`；`timeout` → `timeout`；
  `redirect` → `redirect`；`http-status` → `http-status`；`too-large` → `too-large`；
  `empty` → `validation`；`aborted` → `none`（主动取消不算失败）；
  校验类原因 `encoding` / `parse` / `too-large` 原样保留，其余归到 `validation`。
- `boundPid`、`receivedAtMs`、`expiresAtMs` 不适用时为 `null`。
- `taskbarScreens` 是 `[taskbar] screens` 的**持久配置**：`configured=false` 表示键不存在
  （运行期按仅主屏处理），`enabled` 是显式启用的屏幕标识表；它不包含本次退化后的实际落点。
- `menuUrl` 是脱敏后的菜单源地址（未配置时为空字符串），`menuConfigured` 表示是否配置了菜单源；
  `menuGeneration` 是菜单源代次（菜单源地址更换或清空时递增）。
- `menuConnection`：`disabled` / `connecting` / `connected` / `disconnected`；
  `menuRevision` 是当前连接的菜单快照 revision（尚未收到快照时为 `null`）；
  `menuRootCount` 是当前菜单根数。它们与 `view` 相互独立：菜单断连不影响读数健康，读数失败或
  过期也不影响菜单。
- `menuPendingCount` 是等待结果的指令数；`menuFeedback` 为 `null` 或只含 `status` 的对象
  （如 `{"status":"rejected"}`；`rejected` / `conflict` / `failed`，结果未知时为 `unknown`），
  成功的 `committed` / `unchanged` 会清掉它。观察字段不包含 `streamId`、指令文本、菜单内容或
  结果里的原始 `message`。
- **地址一律脱敏**：去掉 userinfo、查询串与片段；`runtimeUrlRedacted` 记录是否删过东西，菜单源
  地址同样只报告脱敏后的 `menuUrl`。实际保存与请求的地址保持原样。
- `--inspect` 的退出码：0 收到应答；2 用法错误；5 IPC 超时/没有实例；6 请求被拒绝；7 内部错误。
  `deskfeed.exe` 本身**不使用**退出码 1；`deskfeed-check.exe` 用 1 表示用法/内部错误。

## 崩溃与收尾

- 生产者进程异常退出且没有走卸载回调时，由 PID 绑定等待兜底：实例正常收尾。
- 用户主动退出 DeskFeed 后，生产端不应反复拉起它；桌面端也不会反向启动生产端。
- 收尾顺序：停取数线程 → 断开菜单连接并丢弃未决指令 → 释放绑定 → 关闭控制窗口 → 关日志。
  任何一步失败都只记日志，不阻塞退出。
