# DeskFeed

![image-20261022175451383](docs/demo.png)

DeskFeed 是一个通用的 Windows 桌面信息显示工具：它从一个可选的 HTTP/HTTPS 数据源轮询 JSON 快照，
把其中的条目按生产端给定的顺序与状态显示出来；也可以另配一个独立的、可选的**菜单源**，通过事件流
接收生产端菜单，并把用户点中的菜单指令以 POST 送回去。桌面悬浮窗与任务栏真嵌入组件是它的两个显示面。

DeskFeed 不解释业务数值。温度、百分比、币种、剩余量都只是生产端写好的文本，桌面端只负责
布局、主题、字号与失效呈现。桌面端只认协议里的 `id` / `label` / `value` / `state` / `detail` /
`expiresAtMs`，以及菜单树的结构化字段；运行期的取数、菜单连接与指令发送只由主进程负责。

本工具为消费端，需自行编写生产端，且因使用场景通常定制化需求较高，如有任何需求请自行定制。

## 运行前提

- Windows 10/11 **x64**（任务栏负载要与 64 位 `explorer.exe` 同位数）。
- 一个返回快照 JSON 的 HTTP/HTTPS 端点（可选；没有数据源时读数显示“未配置 URL”，菜单源仍可独立工作）。
- 可选：一个独立的菜单源（见“生产端菜单”一节）；不配置就没有任何菜单网络请求。
- 不需要安装 VC 运行库（静态 CRT），也不需要任何外部客户端或框架陪着跑：`--pid` 是**可选**的，
  只有想把自己的生命周期绑到某个生产端进程上时才用它。
- 任务栏组件要求主进程与 `explorer.exe` 同在中完整性。从管理员终端（或管理员权限的宿主）启动时，
  会碰任务栏的启动会自动以同一用户的普通（中）完整性重启自己；`--headless` / `--no-taskbar`
  不做这次重启。隔离实例可用 `DESKFEED_TEST_NO_DEELEVATE=1` 关闭它（生产实例不接受）。

## 快速开始

交付物是三个文件，放在同一个目录（例如 `%LOCALAPPDATA%\DeskFeed\`）：

```
deskfeed.exe            主进程：取数、菜单流、状态机、命令通道、两个显示面
deskfeed-payload.dll    任务栏负载（被注入 explorer.exe）
deskfeed-inject.exe     注入/卸载工具（主进程按需调用它）
```

第一次启动时指定数据源地址：

```
deskfeed.exe --url "https://example.com/snapshot"
```

同时使用独立的菜单源：

```
deskfeed.exe --url "https://example.com/snapshot" --menu-url "https://example.com/menu"
```

`--menu-url` 只能与 `--url` 一起使用，菜单源地址可以与数据源地址不同源；给出 `--url` 但省略
`--menu-url` 表示清空此前保存的菜单源。也可以直接在设置文件里写 `[menu] url`，它独立生效，
数据源未配置时不取读数但菜单照常可用（见 [docs/configuration.md](<docs/configuration.md>)）。

数据源只需返回一份合法快照。最小正文是 `{"version":1,"items":[]}`（合法的“空内容”，不是失败）；
一条带绝对到期时间的例子：

```json
{
  "version": 1,
  "expiresAtMs": 1791825470339,
  "items": [
    {
      "id": "cpu",
      "label": "CPU",
      "value": "54℃",
      "state": "ok",
      "detail": "最近一次采样结果"
    }
  ]
}
```

`expiresAtMs` 可选，是**绝对** Unix 毫秒时刻（不是相对时长）；省略时只按通信与校验的健康状态
判断失效。字段、容量边界与失效规则见 [docs/protocol.md](<docs/protocol.md>)。

### 生产端菜单

生产端菜单**不在快照里**，而由一个可选的独立菜单源提供，显示在悬浮窗与任务栏读数的右键菜单里。
DeskFeed **不认识菜单的含义**：它只把生产端给的标题、层级、√ 状态画出来；用户点中某一项时，把
那一项自带的指令原样 POST 回**菜单源地址**，由生产端自己解释。旧快照里如果还带 `menus` 字段，
按未知字段忽略，不会显示；菜单也永远不会 POST 回数据源地址。

菜单源是一个长连接事件流（SSE）：

- 对菜单源地址发 GET，接收 UTF-8 的 `text/event-stream`；每个事件是一行
  `data: <单行紧凑 JSON>` 后跟空行（不需要 `event` 字段）。注释行是心跳，生产端应每 15 秒发一次；
  单条 data JSON 上限 1 MiB。
- 一条连接上的**第一条事件必须是完整的菜单快照**，之后的事件仍是同形状的完整快照（整棵树替换，
  `menus: []` 表示没有菜单）。形状：

  ```json
  {"version":1,"type":"menu.snapshot","epoch":"e1","revision":1,"streamId":"s1","menus":[
    {"id":"demo","label":"示例菜单","children":[
      {"id":"opt-a","label":"选项 A","command":"action-a","checked":true}
    ]}
  ]}
  ```

  `epoch` 是生产端代次，`streamId` 每条连接唯一，两者都只含 ASCII `[A-Za-z0-9_-]`、长度
  1..128。`revision` 是非负安全整数，同一条连接内单调增长，只有新连接的首包才重置。
  `menus` 必填，允许空数组。
- 带 `children` 的是分组（再下一级子菜单，本身点不了），带 `command` 的是可点的叶子；叶子上的
  `checked` 就是那个 √，`enabled: false` 会置灰，`keepOpen: true` 表示点中后保持菜单打开。
- 所有菜单内容的含义都由生产端定义，DeskFeed 不解释、不判断"点了有没有用"。
- **菜单流与读数相互独立**：取数失败或快照过期不会让菜单失效，菜单流断开也不会让读数染红；
  没有配置菜单源时，主进程不会为菜单发起任何网络请求。
- **点击与结果**：点击叶子时，主进程向菜单源地址 POST
  `{"version":1,"streamId":"...","requestId":"...","menu":"...","item":"...","command":"..."}`，
  `streamId` 必须是当前连接的。`202` 只表示生产端已接收；执行结果只在**原连接**上以
  `{"version":1,"type":"command.result","requestId":"...","status":"committed","revision":2}`
  发送，`status` 为 `committed` / `unchanged` / `rejected` / `conflict` / `failed`，
  可带不超过 256 UTF-8 字节的单行纯文本 `message`。有变化时生产端先发改变后的完整菜单快照再发
  结果；没有变化时只发结果。两条请求都不跟随重定向。
- 点击后该项在结果回来前暂时禁点，**不会乐观翻勾**；勾选只随菜单快照事件变化。连接断开或等待
  结果超时都视为结果未知：不重试，重连后重新同步。连接断开时菜单树保留但整体置灰不可点；
  菜单源地址更换或被清空时旧菜单清空。
- 规则见 [docs/protocol.md](<docs/protocol.md>) 与 [docs/http.md](<docs/http.md>)。

查看运行状态、正常退出：

```
deskfeed.exe --inspect
deskfeed.exe --quit
```

调度默认值是 30 s 轮询、5 s 失败重试、8 s 请求超时；可用 `--poll-ms` / `--retry-ms` /
`--timeout-ms` 随 `--url` 一起提交，越界值夹到边界（范围与语义见 [docs/http.md](<docs/http.md>)）。

想把生命周期绑到生产端进程上时（可选，不带 `--pid` 就是独立运行）：

```
deskfeed.exe --url "https://example.com/snapshot" --pid 1234
```

`--quit` 默认只等到 IPC 确认，**确认不等于实例已经退出**；`--quit --wait-exit-ms 5000` 才等到
实例进程真的退出，拿不到这个证据时返回非 0，并且**不补杀、不重开、不另起一个实例**
（见 [docs/lifecycle.md](<docs/lifecycle.md>)）。

### 从源码构建

工具链要求与构建命令见 [docs/building.md](<docs/building.md>)；构建产物在 `.agent/build/debug/bin`。
只想离线校验一份快照、或量一次取数：

```
deskfeed-check.exe --file snapshot.json --report json
deskfeed-check.exe --url "https://example.com/snapshot" --report json
```

推送版本 tag（如 `v1.2.3`）后，GitHub Actions 会自动完成 x64 Release 构建、全量测试与 Release
发布；tag 规则、资产与本地打包方式见 [docs/building.md](<docs/building.md>)。

## 默认行为与验证现状

- **默认启动就会建立两个显示面**：桌面悬浮窗，以及任务栏组件。`[taskbar] component` 默认为
  `true`，主进程侧的任务栏编排因此会被武装，并按需调用 `deskfeed-inject.exe` 向当前任务栏属主
  进程装载负载。注入不是“需要额外打开”的能力，而是默认行为。
- **通知区域（系统托盘）里有一个 DeskFeed 图标**：右键弹出的是与悬浮窗**同一份**菜单——刷新、
  显示/隐藏悬浮窗、置顶、切换至详细/精简、任务栏组件、托盘屏幕，接着是生产端菜单（没有生产端菜单
  时这一组连同分隔线都不出现），最后是打开日志与退出；左键双击把悬浮窗叫出来，已经显示
  时把它抬到最前并尝试取得前台焦点，左键单击不触发任何动作。图标由悬浮窗窗口自己挂载，不新增
  线程或消息循环；`--hidden` 本次运行不挂图标。
- **任务栏托盘读数块可以同时显示在多块屏幕上**。托盘读数块或悬浮窗的右键菜单里有「托盘屏幕」勾选；
  `[taskbar] screens` 缺省或不存在时只在主屏显示，显式空值表示不在任何任务栏显示。启用的屏幕
  一块都不可用时只在主屏显示，**不改写配置**；只失效一部分时不退化。细节见
  [docs/taskbar-injection.md](<docs/taskbar-injection.md>) 的“多屏与退化”。
- 不要这两个显示面时：`--headless`（本次运行不显示悬浮窗、也不碰任务栏）、`--no-inject` /
  `--no-taskbar`（不碰任务栏）、`--hidden`（悬浮窗与通知区域图标都不显示，取数与任务栏组件照旧
  运行）；想持久关掉任务栏组件就写 `[taskbar] component=false`。命令行开关只对本次运行有效；
  `[taskbar] component` 与 `[taskbar] screens` 会落盘（见 [docs/configuration.md](<docs/configuration.md>)）。
- **自测与验收必须用隔离实例**：`--scope <名字>`（或 `--test-instance`，或环境变量
  `DESKFEED_SCOPE`）会隔开互斥体、控制窗口类名、设置文件与日志；再加 `--headless` 保证不碰界面
  与任务栏，生产实例与测试实例互不干扰。
- 已实现并有离线用例的：读数协议与严格校验、健康/缓存/到期状态机、独立菜单源（SSE 菜单快照与
  连接内指令结果）、单主进程与命令事务、显示帧与显示邮箱、负载 DLL（生产与同源自测两侧）、
  注入/卸载工具、自测宿主、桌面悬浮窗。
- 已独立验证的：**HTTPS 真实取数路径**（真实证书端点上的完整取数，含证书错误拒绝与跨跳重定向）。
  这是某个检查点上的结论，不是干净 checkout 上的发布验收。
- **尚未验收**的：真机 `explorer.exe` 接受、帧生产/消费路径在真实目标进程上的验收、干净 checkout
  上的 Release 构建与部署。检查点与证据记在 [docs/testing.md](<docs/testing.md>)，本文不复述。

## 文档

| 文档 | 内容 |
| --- | --- |
| [docs/protocol.md](<docs/protocol.md>) | 快照协议 v1（读数，不含菜单）：字段、容量边界、严格校验、完整替换、失效与到期；菜单流事件与指令回传协议 |
| [docs/lifecycle.md](<docs/lifecycle.md>) | 命令行、单实例、控制通道、配置事务、绑定与代次、退出码、`--inspect` |
| [docs/http.md](<docs/http.md>) | 取数规则（墙钟预算、有界重定向、200 才接纳、正文上限、错误分类）与菜单流的 SSE/POST 规则 |
| [docs/configuration.md](<docs/configuration.md>) | 设置文件、键与默认值、脱敏策略、隔离开关 |
| [docs/testing.md](<docs/testing.md>) | 构建与测试、离线检查器、**安全验收流程**与检查点证据 |
| [docs/building.md](<docs/building.md>) | 工具链要求、构建命令、产物与交付边界 |
| [docs/architecture.md](<docs/architecture.md>) | 六条 seam、模块划分、阶段路线 |
| [docs/taskbar-injection.md](<docs/taskbar-injection.md>) | 任务栏真嵌入与显示邮箱：实现状态、硬性安全约束、已知风险 |
| [docs/native-safety.md](<docs/native-safety.md>) | 原生侧安全：收尾门禁、进程守卫、`DeskFeedStop` 返回值、已接受的残余窗口 |
| [schema/snapshot-v1.schema.json](<schema/snapshot-v1.schema.json>) | 读数快照 v1 的机器可读约束 |
| [schema/menu-v1.schema.json](<schema/menu-v1.schema.json>) | 菜单源 v1 事件与指令回传的机器可读约束 |
| [examples/producer/](<examples/producer/README.md>) | 不依赖任何私有生产端或第三方依赖的生产端示例：只读读数源，以及带独立菜单源（SSE 与指令回传）的交互式示例 |

## 安全边界

- 任务栏组件会**向当前任务栏属主进程（`explorer.exe`）注入代码**，风险与限制见
  [docs/taskbar-injection.md](<docs/taskbar-injection.md>) 与 [docs/native-safety.md](<docs/native-safety.md>)。
  如上一节所述，**默认运行就会武装这条路径**；只有 `--headless` / `--no-inject`（或持久写
  `[taskbar] component=false`）才会让它一次动作都不发。不要在未授权的情况下运行默认实例。
- 负载 DLL 只做显示：它只读主进程发布的显示帧，**不做任何 HTTP、不解释业务语义、不自己判断
  健康与到期**。运行期取数、菜单流连接与指令发送只有主进程一条路径（`deskfeed-check.exe`
  是离线量具，不是常驻组件）。
- 命令确认不等于取数成功；IPC 超时只说明没收到确认，**不能**据此认为命令没有执行
  （见 [docs/lifecycle.md](<docs/lifecycle.md>) 的“返回值与不确定性”）。
- 地址里可能带上游密钥：日志与 `--inspect` 输出一律去掉 userinfo、查询串与片段；
  数据源与菜单源的地址都按此规则脱敏；实际保存与请求的地址保持原样
  （见 [docs/configuration.md](<docs/configuration.md>)）。

## 许可

MIT，见 [LICENSE](LICENSE)。
