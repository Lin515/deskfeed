#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// 快照协议 v1：模型与严格校验。
//
// 这一层是纯逻辑：输入是响应正文的字节，输出是快照或一条拒绝原因；不联网、不碰窗口、
// 不读写磁盘。生产者、检查器、主进程的取数线程共用同一份校验，因此“什么算合法快照”
// 在公开工程里只有一处定义。
//
// 完整规范见 docs/protocol.md，机器可读的约束见 schema/snapshot-v1.schema.json。
// 本文件顶部的常量就是容量边界的唯一出处（schema 与文档必须与它一致）。
namespace deskfeed {

// 容量边界（见 docs/protocol.md 的“容量边界”）。
inline constexpr std::size_t kMaxBodyBytes = 1024 * 1024;  // 1 MiB
inline constexpr std::size_t kMaxItems = 64;
inline constexpr std::size_t kMaxIdBytes = 128;
inline constexpr std::size_t kMaxLabelBytes = 256;
inline constexpr std::size_t kMaxValueBytes = 1024;
inline constexpr std::size_t kMaxDetailBytes = 16384;
inline constexpr std::size_t kMaxJsonDepth = 32;
// 生产端菜单的容量边界。层级上限指“菜单根之下还能嵌几级”，所以显示上最多四级。
inline constexpr std::size_t kMaxMenus = 4;
inline constexpr std::size_t kMaxMenuNodes = 128;  // 含菜单根在内的全部节点
inline constexpr std::size_t kMaxMenuChildren = 32;  // 单层子项数
inline constexpr std::size_t kMaxMenuDepth = 3;
inline constexpr std::size_t kMaxCommandBytes = 1024;
inline constexpr std::size_t kMaxTokenBytes = 128;  // epoch / streamId / requestId，ASCII 标识
inline constexpr std::size_t kMaxMessageBytes = 256;  // command.result 的 message
inline constexpr long long kMaxSafeInteger = 9007199254740991LL;  // 2^53 - 1

enum class ItemState { Ok, Warn, Error };

char const* item_state_name(ItemState state);

// items[] 里的一项。文本是纯文本，不是 HTML / Markdown / XAML / 格式化指令。
struct SnapshotItem {
    std::string id;
    std::string label;
    std::string value;
    ItemState state = ItemState::Ok;
    std::string detail;
};

// 菜单树上的一个节点。**分组与叶子是两种形状**：带 children 的是分组（不能被点击，也不显示 √），
// 带 command 的是叶子（点中就把 command 原样送回生产端）。两者互斥，由 snapshot_validate 强制。
struct MenuNode {
    std::string id;
    std::string label;
    std::string command;               // 叶子：非空；分组：空
    bool checked = false;              // 只在叶子上有意义
    bool enabled = true;               // false 时置灰、不可点击（分组置灰则整棵子菜单不可达）
    std::vector<MenuNode> children;    // 分组：非空；叶子：空
    bool keep_open = false;            // 只允许叶子：点中后请消费端保持菜单打开；缺省 false
};

// 一棵生产端菜单：消费端菜单里的一个顶层子菜单，标题与内容都由生产端给。
struct Menu {
    std::string id;
    std::string label;
    std::vector<MenuNode> children;
};

// 菜单源每次下发的完整事件（docs/protocol.md 的“菜单源”）。menu_event_validate 逐条校验；
// “首条必须是 menu.snapshot”“同一连接的 revision 单调增长”由主进程跨事件判定，不在这里。
//   type == "menu.snapshot"：epoch / stream_id / revision / menus 有效；
//   type == "command.result"：request_id / status / message / revision 有效。
struct MenuEvent {
    std::string type;
    std::string epoch;
    std::string stream_id;
    std::string request_id;
    std::string status;
    std::string message;
    long long revision = 0;
    std::vector<Menu> menus;
};

struct Snapshot {
    long long version = 0;
    std::vector<SnapshotItem> items;
    bool has_expires_at = false;
    long long expires_at_ms = 0;  // Unix 毫秒

    bool expired_at(long long now_ms) const {
        return has_expires_at && now_ms >= expires_at_ms;
    }
};

// 拒绝原因的分类。展示层只关心“结构错误”与“业务 error”不同：
// 校验失败整份拒绝、没有条目可显示；而某一条的 state=error 是业务状态，不影响其他条目。
enum class ValidationKind {
    None,
    TooLarge,       // 正文超过 kMaxBodyBytes
    Encoding,       // 正文不是合法 UTF-8
    Parse,          // 不是合法 JSON
    Root,           // 根值不是对象
    Version,        // version 缺失、类型不对或不等于 1
    Items,          // items 缺失或不是数组
    ItemShape,      // items[] 的元素不是对象
    RequiredField,  // id / label / value 缺失
    FieldType,      // 已知字段类型不对（含用 null 代替可选字段）
    FieldLimit,     // 字符串超过对应字节上限
    ItemCount,      // 条目数超过 kMaxItems
    DuplicateId,    // 同一快照内 id 重复
    EmptyId,        // id 是空字符串
    InvalidState,   // state 不在 ok / warn / error 之内
    Blank,          // label 与 value 同时为空白
    SingleLine,     // label / value 含换行
    Expiry,         // expiresAtMs 不是非负安全整数
    MenuShape,      // 菜单节点形状不对：children 与 command 必须二选一，分组不能带 checked
    MenuLimit,      // 菜单的根数、节点总数、单层子项数或层级深度越界
    EventType,      // 菜单事件的 type 缺失、类型不对或不是已知事件
    Token,          // epoch / streamId / requestId 不是合法的 ASCII 标识
    Revision,       // revision 不是整数或不在非负安全整数范围
    Status,         // command.result 的 status 不在允许集合内
    Message,        // command.result 的 message 是空字符串
};

struct ValidationResult {
    bool ok = false;
    ValidationKind kind = ValidationKind::None;
    std::string message;  // 面向排障的一行说明（UTF-8）
};

// 正文 -> 快照。允许开头的 UTF-8 BOM；失败时 out 不被使用。
ValidationResult snapshot_validate(std::string_view body, Snapshot& out);

// 菜单源 SSE 的单个 data JSON -> 事件。版本、type 与对应字段的完整形状都按协议校验；
// 未知字段忽略。允许开头的 UTF-8 BOM；失败时 out 不被使用。
ValidationResult menu_event_validate(std::string_view body, MenuEvent& out);

// 便于日志与检查器统一措辞。
char const* validation_kind_name(ValidationKind kind);

}  // namespace deskfeed
