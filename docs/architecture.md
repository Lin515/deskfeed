# 架构与阶段路线

## 一个主进程，两个显示面

DeskFeed 只有一个取数与状态决策的地方：主进程 `deskfeed.exe`。它负责读数源的 HTTP、解析、严格校验、
缓存、到期与整体失效判断，也负责独立菜单源的 SSE 连接、菜单事件校验与指令回传。主进程把读数与
当前菜单树合成同一个 `View` 交给各个显示面。桌面悬浮窗与任务栏组件因此不可能对同一份数据给出
不同解释。

读数与菜单相互独立：取数失败或快照过期不会让菜单失效或消失，菜单流断开也不会改变读数健康。
主进程是唯一发起 HTTP 的地方——读数 GET、菜单 SSE、菜单指令 POST 都只在这里。没有配置菜单源时，
主进程不会为菜单发起任何网络请求。

桌面悬浮窗还挂一个通知区域（系统托盘）图标：右键弹出的是悬浮窗那一份菜单，左键双击把窗口
叫出来并在已显示时抬到最前，左键单击不动作。图标挂在悬浮窗自己的 HWND 上，不新增线程。

## 默认行为与开关

- 主进程**默认就建两个显示面**：桌面悬浮窗，以及任务栏组件。`[taskbar] component` 缺省为
  `true`，所以任务栏编排启动时就是“开”的目标状态。
- 任务栏编排（`src/master/taskbar_supervisor.*`）本身**不注入**：它只按一份有界的命令行契约异步
  调用 `deskfeed-inject.exe`，真正找任务栏属主、装载/卸载负载的能力都在注入器里。
- 本次运行的开关：`--headless`（不显示悬浮窗、也不碰任务栏）、`--no-inject` / `--no-taskbar`
  （不碰任务栏）、`--hidden`（悬浮窗与通知区域图标都不显示，取数与任务栏组件照旧）。持久关闭
  任务栏组件写 `[taskbar] component=false`。这些开关都**不落盘**，只有 `[taskbar] component` 落盘。
- 没有显示邮箱就不武装编排层：邮箱建不起来时一次注入动作都不会发（不“盲装”负载）。
- 菜单源是可选的独立配置：`--menu-url` 只随 `--url` 一起提交，省略即清空；手写 `[menu] url`
  同样生效。菜单源与读数源可以不同源，菜单连接不依赖读数健康。
- 自测与验收必须用隔离实例（`--scope` 等），见 [testing.md](testing.md) 的安全验收流程。

## 六条 seam

| seam | 方向 | 定义处 |
| --- | --- | --- |
| 生产者 → 快照 | HTTP 200 + JSON 正文（不含菜单） | `src/core/snapshot.*`、`src/core/json.*` |
| 菜单源 → 菜单树 | SSE 的 `menu.snapshot` 事件（每条都是完整的单行 JSON） | `src/core/snapshot.*`（`MenuEvent` / `menu_event_validate`）、`src/net/http_client.*`（`http_sse`）、`src/master/*` |
| 菜单指令 → 菜单源 | POST + JSON 正文，打到菜单源地址 | `src/net/http_client.*`（POST 通道）、`src/master/*` |
| 快照与菜单 → 显示模型 | 校验后的快照 + 现在时刻 + 主进程合成的菜单树 | `src/core/health.*`（`HealthState::view()`）、`src/master/*`（合成 `View.menus`） |
| 命令 → 运行配置 | 原始命令行参数 | `src/ipc/command.*`、`src/ipc/settings.*`、`src/ipc/*` |
| 主进程 → 显示邮箱 | 最新完整显示帧 | `src/display/frame.*`（线格式）、`src/display/mailbox.*`（共享内存 + 事件）；主进程是唯一生产者，任务栏负载 DLL 只读最新一帧 |

快照与菜单是两条独立的输入：快照只描述读数，不再携带 `menus`；菜单只来自可选的菜单源事件流。
菜单指令是一条**写**通道：消费端不认识指令，生产端不解释显示。它只在用户点中菜单叶子时使用，
且只 POST 到菜单源地址，并携带当前连接的 `streamId` 与一个 `requestId`；`202` 只表示生产端接收了
这条指令，结果只从原连接的 `command.result` 事件读取（有变化时改变后的完整菜单树先到）。规则见
[http.md](http.md) 与 [protocol.md](protocol.md)。

原有 seam 都已经落地：主进程发布显示帧、隔离验收通道 `--frame-mailbox` 可用，任务栏负载
（生产 `deskfeed-payload.dll` + 同源自测 `deskfeed-payload-test.dll`）与注入/探针工具都已实现并有
离线用例。**真机那条路**（真 `explorer.exe` 接受、真 XAML 走查、`--cores 1/2/3` 矩阵）**尚未验收**，
注入必须按 [native-safety.md](native-safety.md) 的纪律逐轮做。

## 模块

| 目录 | 目标 | 内容 |
| --- | --- | --- |
| `src/core/` | `deskfeed_core` | 纯逻辑：严格 JSON、读数快照模型与校验、菜单流事件模型与校验（`MenuEvent` / `menu_event_validate`）、健康/缓存/到期状态机、调度、UTF-8 判据。不碰窗口与网络。 |
| `src/platform/` | `deskfeed_platform`、`deskfeed_symbols` | 日志、Win32 帮手、用户范围路径与安全描述符、控制台输出；符号解析（注入器与命令行工具用，负载一行都不碰）。 |
| `src/net/` | `deskfeed_net` | 唯一的取数入口 `http_get`、菜单流入口 `http_sse`（阻塞单次连接，回调逐条收到完整 data JSON，返回 false 停止）与地址处理（解析、相对解析、脱敏）。 |
| `src/display/` | `deskfeed_display` | 显示帧的有界线格式（`frame.*`）、显示邮箱（`mailbox.*`）与纯读数格式化器（`reading.*`）：主进程是唯一生产者，任务栏负载 DLL 只读最新一帧。这一层是主进程与负载共用的 seam。 |
| `src/ipc/` | `deskfeed_ipc` | 命令行、控制通道（互斥体 + 隐藏窗口 + `WM_COPYDATA`）、设置落盘、进程绑定与代次，以及启动完整性（任务栏要求中完整性，高于它时降权重启）。 |
| `src/master/` | `deskfeed` | 单实例生命周期、命令事务、读数取数调度、菜单源连接与事件处理（首连/重连、菜单置灰与清空、pending 禁点与指令结果）、到期定时器、消息循环、显示面接线（悬浮窗 + 显示邮箱 + 任务栏编排）、把含菜单的显示模型发布出去。 |
| `src/payload/` | `deskfeed_payload`、`deskfeed_payload_test` | 注入 `explorer.exe` 的任务栏负载：只读最新显示帧、渲染进任务栏 XAML 树、带可证明的拆除门禁与进程守卫（见 [native-safety.md](native-safety.md)）。两个产物同源，只差 `DESKFEED_DLL_TEST_API`。 |
| `src/inject/`、`src/probe/` | `deskfeed_inject_support`、`deskfeed-inject`、`deskfeed-probe` | 注入/卸载工具与自测宿主（探针自带 Win32 窗口与系统 XAML 岛，**绝不注入 explorer**）。 |
| `src/widget/` | `deskfeed_widget` | 桌面悬浮窗（窗口、主题、文本度量、界面偏好、全屏判定）与通知区域图标；托盘右键复用窗口菜单，菜单里除内置项外还有主进程合成的生产端菜单（每次弹出前按最新显示帧重建）。 |
| `src/tools/check/` | `deskfeed-check` | 离线协议检查器与 HTTP 量具。 |
| `tests/` | `deskfeed-tests` 等 | 离线用例（见 [testing.md](testing.md)）。 |

## 时钟域

- **墙钟 Unix 毫秒**（`FILETIME`）：只用于快照里的绝对时间——`expiresAtMs`、`receivedAtMs`、
  到期判定。
- **单调时钟**（`GetTickCount64`）：只用于调度、超时与连接等待——轮询/重试到期、整次取数预算、
  菜单 SSE 连接与等待指令结果的上限、收尾等待。

两者不得混用；到期时间在参与等待计算时会先换算成相对时长。

## 阶段路线

| 阶段 | 内容 | 实现 | 验证 |
| --- | --- | --- | --- |
| Phase 1 | 协议与严格校验、健康/到期状态机、单主进程与命令事务、绑定与代次、取数规则（含整次墙钟取消）、离线检查器与用例、公开文档/Schema/示例 | 已完成 | 离线用例 |
| Phase 2 | 显示邮箱（主进程发布“最新完整帧”，`--frame-mailbox` 隔离验收通道）、负载 DLL（生产 + 同源自测）、注入/卸载工具、自测宿主、进程守卫与收尾门禁、两侧成品 DLL 审计 | 已完成 | 离线与自测宿主范围已验证；**真机注入尚未验收** |
| Phase 3 | 桌面悬浮窗：位置/展开/置顶/隐藏/全屏让位、任务栏组件开关、状态即时落盘 | 已完成 | 离线与隐藏窗口用例已验证；**未做真实桌面目视验收** |
| Phase 4 | 生产端菜单的初版：菜单随快照下发、悬浮窗与任务栏两处渲染、点击回传、内置「打开日志」项 | 已完成，由 Phase 5 取代菜单传输 | 相关离线用例；**真机菜单未验收** |
| Phase 5 | 独立菜单源：SSE 菜单流（`menu.snapshot` 的 `epoch` / `revision` / `streamId`）、连接内的 `command.result`、pending 禁点、断开置灰、换源清空、指令不重试；快照移除 `menus`，取消数据源地址 POST 与点击后补取/比较 | 已完成 | 离线用例；**真机菜单未验收** |

## 验证现状

“已验证/未验证”的结论只在 [testing.md](testing.md) 记检查点（写清依据的 commit 或产物标识），
本节只给方向，不复制会过期的数字：

- 已独立验证：**HTTPS 真实取数路径**（真实证书端点上的完整取数，含证书错误拒绝与跨跳重定向）。
- 尚未验收：真机 `explorer.exe` 接受、帧生产/消费的 R5 目标修正、干净 checkout 上的 Release
  构建与部署。检查点结论不等于正式发布验收。

Phase 2 的硬性约束与安全边界见 [taskbar-injection.md](taskbar-injection.md) 与
[native-safety.md](native-safety.md)。
