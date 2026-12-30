# 本仓库文件索引（面向 Agent）

本文件说明仓库根目录与各子目录的用途；子目录内部文件的说明放在各自的 `README.md`。
面向用户的说明在 [README.md](README.md)。

## 根目录

- `CMakeLists.txt` — 全部构建目标：`deskfeed_base`、`deskfeed_core`（含只做 UTF-8 转换的
  `deskfeed_core_text`）、`deskfeed_platform`、`deskfeed_symbols`、`deskfeed_net`、`deskfeed_ipc`
  （含控制通道线格式的 `deskfeed_control_wire` / `deskfeed_control_wire_send`）、`deskfeed_display`、
  `deskfeed_payload`（`deskfeed-payload.dll`，注入 `explorer.exe`）与 `deskfeed_payload_test`
  （`deskfeed-payload-test.dll`，同源、只多 `DESKFEED_DLL_TEST_API`）、`deskfeed`（主进程）、
  `deskfeed-check`、`deskfeed_inject_support` / `deskfeed-inject`、`deskfeed-probe`、
  `deskfeed_widget`。测试与夹具目标：`deskfeed-tests`、`deskfeed-native-tests`、
  `deskfeed-tools-tests`、`deskfeed-supervisor-tests`、`deskfeed-widget-tests`、
  `deskfeed-widget-window-tests`、`deskfeed-reg-hook-caller`、`deskfeed-test-remote-writer`、
  `deskfeed-test-fixture-payload`、`deskfeed-tools-fixture-host`、`deskfeed-fake-injector`
  （后三者与 remote-writer 一样只服务工具用例：不部署、不安装、不进交付物）。Windows / MSVC /
  x64、C++20、静态 CRT；CTest 注册 8 条用例（含生产/测试两条成品 DLL 审计）。
- `README.md` — 面向用户的说明：运行前提、快速开始（数据源与独立菜单源）、默认行为与验证现状、安全边界、许可。
- `AGENTS.md` — 本文件。
- `LICENSE` — MIT，版权署名 Lin515。
- `.gitignore` — 忽略 `build*/`、`.agent/`、`dist/`、编辑器与调试产物。
- `.github/` — 发布自动化：`workflows/release.yml` 在版本 tag 上构建并发布 x64 Release，
  `scripts/package-release.ps1` 负责打包与 AMD64 校验；两个子目录各有一份 `README.md`。
- `assets/` — 品牌资源（应用图标 SVG/ICO 与 EXE 资源脚本），见 `assets/README.md`。
- `docs/` — 长期有效的协议、生命周期、配置、测试、构建与架构文档，入口见 `docs/README.md`。
- `schema/` — 协议的 JSON Schema：读数快照 `snapshot-v1.schema.json`、菜单源 `menu-v1.schema.json`。
- `examples/` — 不依赖任何私有生产端的最小生产端示例。
- `src/` — 全部 C++ 源码，按层分目录，入口见 `src/README.md`。
- `tests/` — 离线用例，入口见 `tests/README.md`。

## 硬性规则

1. **协议是冻结的**：任何字段、容量边界、校验与失效规则的改动都要同时更新
   `docs/protocol.md`、`schema/snapshot-v1.schema.json` 与 `src/core/snapshot.h`（容量常量只有这一处）。
   菜单流事件（`menu.snapshot` / `command.result`）与指令回传的改动同样要同步 `docs/protocol.md`、
   `docs/http.md`、`schema/menu-v1.schema.json` 与 `MenuEvent` / `menu_event_validate`，并保持 `Snapshot` 不含菜单。
2. **公开工程里不得出现私有生产端的名称、凭据、来源语义或领域字段**。桌面端只认协议里的
   `id` / `label` / `value` / `state` / `detail` / `expiresAtMs`，以及菜单树的结构化字段
   `menus` / `children` / `command` / `checked` / `enabled` / `keepOpen` 与菜单事件字段
   （`type` / `epoch` / `revision` / `streamId` / `requestId` / `status` / `message`）——
   菜单的内容、含义与指令文本全部由生产端定义，本仓库不解释、不判断、不写死任何具体措辞。
3. **PID、进程句柄、绑定代次与缓存内容一律不落盘**；设置文件里只放数据源 URL、菜单源 URL、
   调度配置，以及明确授权的界面偏好（悬浮窗位置/展开/置顶/隐藏、任务栏组件开关与托盘屏幕）。
4. **任何打印出去的地址都必须先脱敏**（`url_redact`）：去掉 userinfo、查询串与片段；数据源与
   菜单源地址都适用。实际保存与请求的地址保持原样。
5. **读数源与菜单源相互独立，快照不再携带菜单**：
   - GET 快照只承载读数；旧正文里附带的 `menus` 按未知字段忽略，不得重新解析回快照。
   - 菜单只来自独立的可选菜单源（`--menu-url` 配合 `--url`，或手写 `[menu] url`；省略
     `--menu-url` 清空）。同一菜单地址同时承担 SSE GET（UTF-8 `text/event-stream`，每行
     `data: <单行紧凑 JSON>`，注释心跳，单条 data ≤ 1 MiB，不重定向）与指令 POST（不重定向）；
     没有菜单源就不发起任何菜单网络请求。菜单不受读数健康影响。
   - 指令只 POST 到菜单地址并携带当前连接 `streamId` 与 `requestId`；不得 POST 回数据源地址，
     也不得在点击后补取或比较菜单。结果只从原连接上的 `command.result` 事件读取：有变化时新全树
     先于结果到达；`202` 只表示接收。点击后不得乐观改勾选，同项 pending 期间禁点；结果未知
     （断开/超时）不重试、不排队，重连后重新同步。连接断开时菜单树保留并置灰，换掉/清空菜单源时
     清空。
   - 菜单流事件校验只有一个入口：`MenuEvent` 与 `menu_event_validate()`（`src/core/snapshot.h`）；
     SSE 读取只有一个入口：`http_sse()`（`src/net/http_client.h`，阻塞单连接、回调收到每条完整
     data JSON、返回 false 停止）。主进程把菜单合成进 `View.menus`，不得塞回 `Snapshot`。
6. **验收与测试必须用隔离实例**：`--scope <名字>`（或 `--test-instance`，或环境变量
   `DESKFEED_SCOPE`）会隔开互斥体、控制窗口类名、设置文件与日志；再加 `--headless`
   保证不碰界面与任务栏。生产实例与测试实例互不干扰。
7. **默认运行就会请求注入 `explorer.exe`**：`[taskbar] component` 缺省为 `true`，主进程启动后会
   武装任务栏编排并按需调用 `deskfeed-inject.exe`。所以任何自测/验收都必须带 `--scope <名字>`，
   并带 `--headless`（或 `--no-inject`）——**没有明确授权就不要跑默认实例**。授权之后也必须按
   下面的纪律做：
   - 先用自测宿主（不起窗口、不注入 explorer 的离线用例与 `deskfeed-probe.exe` 的
     `--cores 1/2/3` 矩阵）验，再按“注入 → 观察 → 立刻 stop”逐轮做真机实验；每轮开始前确认上一轮的
     守护进程与后台进程都已结束，日志先复制走（负载日志每注入一次截断一次）。
   - 卸载只有一条合法路径：负载导出的 `DeskFeedStop` 返回“可以卸载”，**并且**调用它的远程线程已经
     退出。返回“未退休”（超时、有悬挂、导入表没恢复）时**绝不** `FreeLibrary`，也不按镜像名杀进程；
     稍后重试即可。门禁与原因见 `docs/native-safety.md`。
   - 不替换任何窗口过程（尤其不碰 `Shell_TrayWnd`），不在拆除时调用
     `DispatcherQueueController::ShutdownQueueAsync()`，不把“清理事件已触发”“`running = false`”
     当成线程已退出。
   - 历史上一例 explorer 在 `Windows.UI.Xaml.dll` 里崩溃时负载并不在那个进程：**既不能归因，也不能
     排除**。不要宣称注入绝对安全；导入表改写那一层还有一个明确接受的残余窗口（见
     `docs/native-safety.md`）。
8. 健康/到期用**墙钟 Unix 毫秒**（快照里的绝对时间），调度与超时用**单调时钟**，两者不得混用。
9. **负载的进程守卫只有一个出处**：`src/payload/guard_record.h`（40 字节记录布局、状态值、对象名
   格式、恢复判定）。工具侧只 `include` 它并用别名，**不得**复制布局或常量。`DeskFeedStop` 返回 0 时
   注入器**必须保留映射**（不得 `FreeLibrary`、不得按镜像名杀进程）；负载侧永不置、永不清那个粘性
   不确定事件，也永不读 actor 快照（`[8,40)`）。这套门只对本协议的合作参与者成立，**不要**据此宣称
   "整进程任意第三方线程都安全"。
10. **跑 CTest 一律带 `-j 8`**：`ctest --test-dir <构建目录> -j 8 --output-on-failure`。8 条用例之间
   不共享 scope、临时目录、窗口类与邮箱名，可以并行（串行整轮约 54 s，`-j 8` 约 23 s）。要看单条
   用例的耗时，用 `deskfeed-tests.exe --timing`（`deskfeed-supervisor-tests.exe` 同样支持）；
   耗时构成与并行前提见 `docs/testing.md` 的“用例耗时与并行”。
11. **任务栏交互要求主进程与 `explorer.exe` 同在中完整性**：负载在 explorer 里（中完整性），主进程
    更高时 UIPI 会把负载发回的 `WM_COPYDATA` 拦成 `ERROR_ACCESS_DENIED`——日志是
    `SendMessageTimeout 失败: 0x5`，表现是任务栏菜单点了没反应（托盘菜单不受影响）。碰任务栏的启动
    会在拿互斥体之前降权重启（`src/ipc/deelevation.*`）；`--headless` / `--no-taskbar` 与“已有实例
    在监听”的转发命令都不重启。离线用例用 `DESKFEED_TEST_NO_DEELEVATE=1`（只对 `--scope` 生效）
    关掉它，生产实例不接受这个开关。

## 目录

- `docs/` — 见 `docs/README.md`。
- `examples/` — 见 `examples/README.md`。
- `schema/` — `snapshot-v1.schema.json`（读数快照）与 `menu-v1.schema.json`（菜单源事件与指令回传），协议约束的机器可读版本。
- `src/` — 见 `src/README.md`（在 `src/` 下按 `core` / `platform` / `net` / `ipc` / `display` /
  `payload` / `master` / `tools` / `inject` / `probe` / `widget` 分层）。
- `tests/` — 见 `tests/README.md`。
