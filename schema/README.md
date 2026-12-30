# schema

| 文件 | 作用 |
| --- | --- |
| `snapshot-v1.schema.json` | 数据快照 v1：数据源 GET 返回的 `{version: 1, items, expiresAtMs?}`。数据快照不再承载菜单，旧 `menus` 按未知字段忽略。 |
| `menu-v1.schema.json` | 菜单源 v1：SSE 的 `menu.snapshot` / `command.result` 事件与指令 POST 请求正文，含菜单树（`keepOpen` 只允许叶子）。 |

Schema 只表达字段类型、枚举、数量与数值范围；UTF-8 字节上限、跨层 id 唯一、菜单节点总数与
层级深度、单行/空白判据、解析器层拒绝、SSE 帧与连接级规则、HTTP 与状态机规则见
[docs/protocol.md](../docs/protocol.md) 与 `src/core/snapshot.h`。
