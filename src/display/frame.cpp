#include "display/frame.h"

// 线格式（全部小端、定长）：
//
//   前导：
//     u32 item_count
//     u32 kind            （0 waiting / 1 content / 2 error）
//     u32 alarm           （0 / 1）
//     u32 failure         （FailureKind 的稳定编号）
//     u32 reason_bytes
//     reason 的 UTF-8 字节
//     u32 screens_configured   （0 / 1）
//     u32 screen_count
//     每条屏幕一条：u32 id_bytes + id 的 UTF-8 字节
//   v3 起是菜单节：
//     u32 menu_count
//     每棵菜单一条：
//       u32 id_bytes
//       u32 label_bytes
//       u32 child_count
//       id / label 的 UTF-8 字节（按上面的顺序，无填充）
//       每个节点一条（前序遍历，父在子前，长度字段先于文本，与条目同一套约定）：
//         u32 flags           （bit0 √、bit1 表示 enabled、bit2 表示 keepOpen）
//         u32 id_bytes
//         u32 label_bytes
//         u32 command_bytes   （分组为 0）
//         u32 child_count     （叶子为 0）
//         id / label / command 的 UTF-8 字节（按上面的顺序，无填充）
//         子节点紧随其后
//   之后每条 item 一条记录：
//     u32 state           （0 ok / 1 warn / 2 error）
//     u32 id_bytes
//     u32 label_bytes
//     u32 value_bytes
//     u32 detail_bytes
//     id / label / value / detail 的 UTF-8 字节（按上面的顺序，无填充）
//
// 解码端逐项做边界检查：长度超过协议上限、枚举越界、游标越过 payload_bytes 都整帧拒绝。
// 这一层只处理字节，不碰共享内存，所以可以在普通用例里离线测。
//
// keepOpen 复用 v3 节点 flags 里原先未使用的 bit2：布局与版本号都不变，新读端读到旧帧
// （没有 bit2）时得到 keepOpen=false；旧读端遇到 bit2 会按未知 flags 拒绝整帧，不会把
// 它误读成别的含义。

namespace deskfeed {
namespace {

void put_u32(std::vector<unsigned char>& out, std::uint32_t value) {
    out.push_back(static_cast<unsigned char>(value & 0xFFu));
    out.push_back(static_cast<unsigned char>((value >> 8) & 0xFFu));
    out.push_back(static_cast<unsigned char>((value >> 16) & 0xFFu));
    out.push_back(static_cast<unsigned char>((value >> 24) & 0xFFu));
}

void put_bytes(std::vector<unsigned char>& out, std::string const& text) {
    out.insert(out.end(), text.begin(), text.end());
}

// 屏幕标识只允许可打印 ASCII 且不含配置分隔符 `;`。显示器接口路径正是这个形状；
// 这样读端不必为了一个内部标识把 UTF-8 校验器拉进 explorer。
bool screen_id_bytes_valid(std::string const& id) {
    if (id.empty() || id.size() > kMaxTaskbarScreenIdBytes) {
        return false;
    }
    for (unsigned char const ch : id) {
        if (ch < 0x20 || ch == 0x7F || ch == ';') {
            return false;
        }
    }
    return true;
}

bool u32_of_state(ItemState state, std::uint32_t& out) {
    switch (state) {
        case ItemState::Ok: out = 0; return true;
        case ItemState::Warn: out = 1; return true;
        case ItemState::Error: out = 2; return true;
    }
    return false;
}

bool u32_of_kind(ViewKind kind, std::uint32_t& out) {
    switch (kind) {
        case ViewKind::Waiting: out = 0; return true;
        case ViewKind::Content: out = 1; return true;
        case ViewKind::Error: out = 2; return true;
    }
    return false;
}

bool u32_of_failure(FailureKind failure, std::uint32_t& out) {
    switch (failure) {
        case FailureKind::None: out = 0; return true;
        case FailureKind::NoUrl: out = 1; return true;
        case FailureKind::Transport: out = 2; return true;
        case FailureKind::Timeout: out = 3; return true;
        case FailureKind::HttpStatus: out = 4; return true;
        case FailureKind::Redirect: out = 5; return true;
        case FailureKind::TooLarge: out = 6; return true;
        case FailureKind::Encoding: out = 7; return true;
        case FailureKind::Parse: out = 8; return true;
        case FailureKind::Validation: out = 9; return true;
        case FailureKind::Internal: out = 10; return true;
    }
    return false;
}

bool state_of_u32(std::uint32_t value, ItemState& out) {
    switch (value) {
        case 0: out = ItemState::Ok; return true;
        case 1: out = ItemState::Warn; return true;
        case 2: out = ItemState::Error; return true;
        default: return false;
    }
}

bool kind_of_u32(std::uint32_t value, ViewKind& out) {
    switch (value) {
        case 0: out = ViewKind::Waiting; return true;
        case 1: out = ViewKind::Content; return true;
        case 2: out = ViewKind::Error; return true;
        default: return false;
    }
}

bool failure_of_u32(std::uint32_t value, FailureKind& out) {
    switch (value) {
        case 0: out = FailureKind::None; return true;
        case 1: out = FailureKind::NoUrl; return true;
        case 2: out = FailureKind::Transport; return true;
        case 3: out = FailureKind::Timeout; return true;
        case 4: out = FailureKind::HttpStatus; return true;
        case 5: out = FailureKind::Redirect; return true;
        case 6: out = FailureKind::TooLarge; return true;
        case 7: out = FailureKind::Encoding; return true;
        case 8: out = FailureKind::Parse; return true;
        case 9: out = FailureKind::Validation; return true;
        case 10: out = FailureKind::Internal; return true;
        default: return false;
    }
}

// 只读游标：每一步都检查剩余长度，越界即失败，绝不越过 payload_bytes。
struct Cursor {
    unsigned char const* data = nullptr;
    std::size_t size = 0;
    std::size_t offset = 0;

    bool read_u32(std::uint32_t& out) {
        if (size - offset < sizeof(std::uint32_t)) {
            return false;
        }
        out = static_cast<std::uint32_t>(data[offset]) |
              (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
              (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
              (static_cast<std::uint32_t>(data[offset + 3]) << 24);
        offset += sizeof(std::uint32_t);
        return true;
    }

    bool read_text(std::size_t count, std::size_t limit, std::string& out) {
        if (count > limit || size - offset < count) {
            return false;
        }
        out.assign(reinterpret_cast<char const*>(data + offset), count);
        offset += count;
        return true;
    }
};

// ---------- 生产端菜单（v3） ----------
//
// 线上只承载形状与文本，不加任何语义。编码与解码都按协议容量边界拒绝越界，并且都强制
// “分组与叶子二选一”这一条形状规则——读端拿到的每个节点要么带子项、要么带指令。

std::uint32_t menu_node_flags(bool checked, bool enabled, bool keep_open) {
    return (checked ? 1u : 0u) | (enabled ? 2u : 0u) | (keep_open ? 4u : 0u);
}

bool menu_text_valid(std::string const& text, std::size_t limit, bool required) {
    if (text.size() > limit) {
        return false;
    }
    return !required || !text.empty();
}

// 分组（有子项）不能带指令、√ 或 keepOpen；叶子（有指令）不能带子项；两个都不带同样不合法。
bool menu_node_shape_valid(bool has_children, bool has_command, bool checked, bool keep_open) {
    if (has_children == has_command) {
        return false;
    }
    return !(has_children && (checked || keep_open));
}

bool encode_menu_node(MenuNode const& node, std::size_t depth, std::size_t& node_budget,
                      std::vector<unsigned char>& out) {
    if (depth > kMaxMenuDepth || node_budget == 0) {
        return false;
    }
    if (!menu_node_shape_valid(!node.children.empty(), !node.command.empty(), node.checked,
                               node.keep_open)) {
        return false;
    }
    if (!menu_text_valid(node.id, kMaxIdBytes, true) ||
        !menu_text_valid(node.label, kMaxLabelBytes, true) ||
        node.command.size() > kMaxCommandBytes ||
        node.children.size() > kMaxMenuChildren) {
        return false;
    }
    --node_budget;
    // 与条目那一节同一套约定：先写这一条的全部长度字段，再写文本。分组与叶子的区别只在
    // command_bytes / child_count 的取值上，读端不需要回溯。
    put_u32(out, menu_node_flags(node.checked, node.enabled, node.keep_open));
    put_u32(out, static_cast<std::uint32_t>(node.id.size()));
    put_u32(out, static_cast<std::uint32_t>(node.label.size()));
    put_u32(out, static_cast<std::uint32_t>(node.command.size()));
    put_u32(out, static_cast<std::uint32_t>(node.children.size()));
    put_bytes(out, node.id);
    put_bytes(out, node.label);
    put_bytes(out, node.command);
    for (MenuNode const& child : node.children) {
        if (!encode_menu_node(child, depth + 1, node_budget, out)) {
            return false;
        }
    }
    return true;
}

bool encode_menu(Menu const& menu, std::size_t& node_budget, std::vector<unsigned char>& out) {
    if (node_budget == 0) {
        return false;
    }
    if (!menu_text_valid(menu.id, kMaxIdBytes, true) ||
        !menu_text_valid(menu.label, kMaxLabelBytes, true) || menu.children.empty() ||
        menu.children.size() > kMaxMenuChildren) {
        return false;
    }
    --node_budget;  // 菜单根也算一个节点（协议的节点总数含菜单根）
    put_u32(out, static_cast<std::uint32_t>(menu.id.size()));
    put_u32(out, static_cast<std::uint32_t>(menu.label.size()));
    put_u32(out, static_cast<std::uint32_t>(menu.children.size()));
    put_bytes(out, menu.id);
    put_bytes(out, menu.label);
    for (MenuNode const& child : menu.children) {
        if (!encode_menu_node(child, 1, node_budget, out)) {
            return false;
        }
    }
    return true;
}

bool decode_menu_node(Cursor& cursor, std::size_t depth, std::size_t& node_budget, MenuNode& out) {
    if (depth > kMaxMenuDepth || node_budget == 0) {
        return false;
    }
    std::uint32_t flags = 0;
    std::uint32_t id_bytes = 0;
    std::uint32_t label_bytes = 0;
    std::uint32_t command_bytes = 0;
    std::uint32_t child_count = 0;
    if (!cursor.read_u32(flags) || !cursor.read_u32(id_bytes) || !cursor.read_u32(label_bytes) ||
        !cursor.read_u32(command_bytes) || !cursor.read_u32(child_count)) {
        return false;
    }
    if (flags > 7u || child_count > kMaxMenuChildren) {
        return false;
    }
    if (!cursor.read_text(id_bytes, kMaxIdBytes, out.id) || out.id.empty()) {
        return false;
    }
    if (!cursor.read_text(label_bytes, kMaxLabelBytes, out.label) || out.label.empty()) {
        return false;
    }
    if (!cursor.read_text(command_bytes, kMaxCommandBytes, out.command)) {
        return false;
    }
    out.checked = (flags & 1u) != 0;
    out.enabled = (flags & 2u) != 0;
    out.keep_open = (flags & 4u) != 0;
    --node_budget;
    if (!menu_node_shape_valid(child_count != 0, !out.command.empty(), out.checked,
                               out.keep_open)) {
        return false;
    }
    out.children.reserve(child_count);
    for (std::uint32_t index = 0; index < child_count; ++index) {
        MenuNode child;
        if (!decode_menu_node(cursor, depth + 1, node_budget, child)) {
            return false;
        }
        out.children.push_back(std::move(child));
    }
    return true;
}

bool decode_menu(Cursor& cursor, std::size_t& node_budget, Menu& out) {
    if (node_budget == 0) {
        return false;
    }
    std::uint32_t id_bytes = 0;
    std::uint32_t label_bytes = 0;
    std::uint32_t child_count = 0;
    if (!cursor.read_u32(id_bytes) || !cursor.read_u32(label_bytes) ||
        !cursor.read_u32(child_count)) {
        return false;
    }
    if (child_count == 0 || child_count > kMaxMenuChildren) {
        return false;
    }
    if (!cursor.read_text(id_bytes, kMaxIdBytes, out.id) || out.id.empty()) {
        return false;
    }
    if (!cursor.read_text(label_bytes, kMaxLabelBytes, out.label) || out.label.empty()) {
        return false;
    }
    --node_budget;
    out.children.reserve(child_count);
    for (std::uint32_t index = 0; index < child_count; ++index) {
        MenuNode child;
        if (!decode_menu_node(cursor, 1, node_budget, child)) {
            return false;
        }
        out.children.push_back(std::move(child));
    }
    return true;
}

}  // namespace

Frame frame_from_view(View const& view) {
    Frame frame;
    frame.kind = view.kind;
    frame.alarm = view.alarm;
    frame.failure = view.failure;
    frame.reason = view.reason;
    frame.menus = view.menus;
    frame.items.reserve(view.items.size());
    for (ViewItem const& item : view.items) {
        FrameItem out;
        out.id = item.id;
        out.label = item.label;
        out.value = item.value;
        out.state = item.state;
        out.detail = item.detail;
        frame.items.push_back(std::move(out));
    }
    return frame;
}

bool frame_encode(Frame const& frame, std::vector<unsigned char>& out) {
    if (frame.items.size() > kMaxItems || frame.reason.size() > kFrameMaxReasonBytes) {
        return false;
    }
    if (frame.screens.size() > kMaxTaskbarScreens) {
        return false;
    }
    if (frame.menus.size() > kMaxMenus) {
        return false;
    }
    if (!frame.screens_configured && !frame.screens.empty()) {
        return false;  // 未配置时不许夹带屏幕表：读端只按 configured 解释它
    }
    std::uint32_t kind = 0;
    std::uint32_t failure = 0;
    if (!u32_of_kind(frame.kind, kind) || !u32_of_failure(frame.failure, failure)) {
        return false;
    }

    out.clear();
    out.reserve(256);
    put_u32(out, static_cast<std::uint32_t>(frame.items.size()));
    put_u32(out, kind);
    put_u32(out, frame.alarm ? 1u : 0u);
    put_u32(out, failure);
    put_u32(out, static_cast<std::uint32_t>(frame.reason.size()));
    put_bytes(out, frame.reason);

    put_u32(out, frame.screens_configured ? 1u : 0u);
    put_u32(out, static_cast<std::uint32_t>(frame.screens.size()));
    for (std::string const& screen : frame.screens) {
        if (!screen_id_bytes_valid(screen)) {
            out.clear();
            return false;
        }
        put_u32(out, static_cast<std::uint32_t>(screen.size()));
        put_bytes(out, screen);
    }

    put_u32(out, static_cast<std::uint32_t>(frame.menus.size()));
    std::size_t node_budget = kMaxMenuNodes;
    for (Menu const& menu : frame.menus) {
        if (!encode_menu(menu, node_budget, out)) {
            out.clear();
            return false;
        }
    }

    for (FrameItem const& item : frame.items) {
        if (item.id.size() > kMaxIdBytes || item.label.size() > kMaxLabelBytes ||
            item.value.size() > kMaxValueBytes || item.detail.size() > kMaxDetailBytes) {
            out.clear();
            return false;
        }
        std::uint32_t state = 0;
        if (!u32_of_state(item.state, state)) {
            out.clear();
            return false;
        }
        put_u32(out, state);
        put_u32(out, static_cast<std::uint32_t>(item.id.size()));
        put_u32(out, static_cast<std::uint32_t>(item.label.size()));
        put_u32(out, static_cast<std::uint32_t>(item.value.size()));
        put_u32(out, static_cast<std::uint32_t>(item.detail.size()));
        put_bytes(out, item.id);
        put_bytes(out, item.label);
        put_bytes(out, item.value);
        put_bytes(out, item.detail);
    }

    if (out.size() > kFramePayloadCapacity) {
        out.clear();
        return false;
    }
    return true;
}

bool frame_decode(unsigned char const* payload, std::size_t payload_bytes, Frame& out) {
    if (payload == nullptr) {
        return false;
    }
    Cursor cursor{payload, payload_bytes, 0};

    std::uint32_t item_count = 0;
    std::uint32_t kind = 0;
    std::uint32_t alarm = 0;
    std::uint32_t failure = 0;
    std::uint32_t reason_bytes = 0;
    if (!cursor.read_u32(item_count) || !cursor.read_u32(kind) || !cursor.read_u32(alarm) ||
        !cursor.read_u32(failure) || !cursor.read_u32(reason_bytes)) {
        return false;
    }
    if (item_count > kMaxItems || alarm > 1) {
        return false;
    }
    Frame decoded;
    if (!kind_of_u32(kind, decoded.kind) || !failure_of_u32(failure, decoded.failure)) {
        return false;
    }
    if (!cursor.read_text(reason_bytes, kFrameMaxReasonBytes, decoded.reason)) {
        return false;
    }
    decoded.alarm = alarm != 0;

    std::uint32_t screens_configured = 0;
    std::uint32_t screen_count = 0;
    if (!cursor.read_u32(screens_configured) || !cursor.read_u32(screen_count)) {
        return false;
    }
    if (screens_configured > 1 || screen_count > kMaxTaskbarScreens ||
        (screens_configured == 0 && screen_count != 0)) {
        return false;
    }
    decoded.screens_configured = screens_configured != 0;
    decoded.screens.reserve(screen_count);
    for (std::uint32_t index = 0; index < screen_count; ++index) {
        std::uint32_t bytes = 0;
        if (!cursor.read_u32(bytes)) {
            return false;
        }
        std::string screen;
        if (!cursor.read_text(bytes, kMaxTaskbarScreenIdBytes, screen) ||
            !screen_id_bytes_valid(screen)) {
            return false;
        }
        decoded.screens.push_back(std::move(screen));
    }

    std::uint32_t menu_count = 0;
    if (!cursor.read_u32(menu_count) || menu_count > kMaxMenus) {
        return false;
    }
    std::size_t node_budget = kMaxMenuNodes;
    decoded.menus.reserve(menu_count);
    for (std::uint32_t index = 0; index < menu_count; ++index) {
        Menu menu;
        if (!decode_menu(cursor, node_budget, menu)) {
            return false;
        }
        decoded.menus.push_back(std::move(menu));
    }

    decoded.items.reserve(item_count);
    for (std::uint32_t index = 0; index < item_count; ++index) {
        std::uint32_t state = 0;
        std::uint32_t id_bytes = 0;
        std::uint32_t label_bytes = 0;
        std::uint32_t value_bytes = 0;
        std::uint32_t detail_bytes = 0;
        if (!cursor.read_u32(state) || !cursor.read_u32(id_bytes) || !cursor.read_u32(label_bytes) ||
            !cursor.read_u32(value_bytes) || !cursor.read_u32(detail_bytes)) {
            return false;
        }
        FrameItem item;
        if (!state_of_u32(state, item.state)) {
            return false;
        }
        if (!cursor.read_text(id_bytes, kMaxIdBytes, item.id) ||
            !cursor.read_text(label_bytes, kMaxLabelBytes, item.label) ||
            !cursor.read_text(value_bytes, kMaxValueBytes, item.value) ||
            !cursor.read_text(detail_bytes, kMaxDetailBytes, item.detail)) {
            return false;
        }
        decoded.items.push_back(std::move(item));
    }

    // 载荷必须被完整消费；尾巴上多出来的字节说明双方对格式的理解已经不一致。
    if (cursor.offset != payload_bytes) {
        return false;
    }
    out = std::move(decoded);
    return true;
}

char const* frame_view_kind_name(ViewKind kind) {
    switch (kind) {
        case ViewKind::Waiting: return "waiting";
        case ViewKind::Content: return "content";
        case ViewKind::Error: return "error";
    }
    return "unknown";
}

char const* frame_failure_name(FailureKind failure) {
    switch (failure) {
        case FailureKind::None: return "none";
        case FailureKind::NoUrl: return "no-url";
        case FailureKind::Transport: return "transport";
        case FailureKind::Timeout: return "timeout";
        case FailureKind::HttpStatus: return "http-status";
        case FailureKind::Redirect: return "redirect";
        case FailureKind::TooLarge: return "too-large";
        case FailureKind::Encoding: return "encoding";
        case FailureKind::Parse: return "parse";
        case FailureKind::Validation: return "validation";
        case FailureKind::Internal: return "internal";
    }
    return "unknown";
}

char const* frame_item_state_name(ItemState state) {
    switch (state) {
        case ItemState::Ok: return "ok";
        case ItemState::Warn: return "warn";
        case ItemState::Error: return "error";
    }
    return "unknown";
}

}  // namespace deskfeed
