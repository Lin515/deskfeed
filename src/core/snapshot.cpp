#include "core/snapshot.h"

#include "core/json.h"
#include "core/utf8.h"

#include <utility>

namespace deskfeed {
namespace {

ValidationResult fail(ValidationKind kind, std::string message) {
    ValidationResult result;
    result.ok = false;
    result.kind = kind;
    result.message = std::move(message);
    return result;
}

ValidationResult pass() {
    ValidationResult result;
    result.ok = true;
    result.kind = ValidationKind::None;
    return result;
}

std::string item_prefix(std::size_t index) { return "items[" + std::to_string(index) + "]"; }

// 可选字段：允许省略，但不允许用 null 代替。
bool optional_string(JsonValue const& object, char const* name, bool* present, std::string* out,
                     ValidationKind* kind, std::string* message) {
    JsonValue const* member = object.member(name);
    if (member == nullptr) {
        *present = false;
        out->clear();
        return true;
    }
    if (member->is_null()) {
        *kind = ValidationKind::FieldType;
        *message = std::string(name) + " 不能用 null";
        return false;
    }
    if (!member->is_string()) {
        *kind = ValidationKind::FieldType;
        *message = std::string(name) + " 必须是字符串";
        return false;
    }
    *present = true;
    *out = member->text;
    return true;
}

// 可选布尔字段：允许省略，但不允许用 null 代替。缺省值由调用方先填好。
bool optional_bool(JsonValue const& object, char const* name, bool* present, bool* out,
                   ValidationKind* kind, std::string* message) {
    JsonValue const* member = object.member(name);
    if (member == nullptr) {
        *present = false;
        return true;
    }
    if (member->is_null()) {
        *kind = ValidationKind::FieldType;
        *message = std::string(name) + " 不能用 null";
        return false;
    }
    if (!member->is_bool()) {
        *kind = ValidationKind::FieldType;
        *message = std::string(name) + " 必须是布尔值";
        return false;
    }
    *present = true;
    *out = member->boolean;
    return true;
}

// 菜单解析的累计状态：节点总数与"跨层唯一"的 id 集合必须整棵树共用，所以提出来传。
// 上限是 kMaxMenuNodes，线性查重足够。
struct MenuScan {
    std::size_t nodes = 0;
    std::vector<std::string> ids;
    ValidationResult error;
};

// 解析菜单根的 id / label 这类单值文本字段（规则与叶子一致，错误码归到菜单这一层）。
bool parse_menu_text_field(JsonValue const& object, char const* name, std::string const& prefix,
                           bool reject_blank, MenuScan& scan, std::string& out) {
    auto fail_field = [&scan](ValidationKind kind, std::string message) {
        scan.error = fail(kind, std::move(message));
        return false;
    };

    JsonValue const* member = object.member(name);
    if (member == nullptr) return fail_field(ValidationKind::RequiredField, prefix + " 缺少 " + name);
    if (!member->is_string()) {
        return fail_field(ValidationKind::FieldType, prefix + "." + name + " 必须是字符串");
    }
    if (member->text.empty()) {
        return fail_field(ValidationKind::MenuShape, prefix + "." + name + " 不能是空字符串");
    }
    if (member->text.size() > kMaxLabelBytes) {
        return fail_field(ValidationKind::FieldLimit,
                          prefix + "." + name + " 有 " + std::to_string(member->text.size()) +
                              " 字节，超过 " + std::to_string(kMaxLabelBytes));
    }
    if (reject_blank && is_blank(member->text)) {
        return fail_field(ValidationKind::Blank, prefix + "." + name + " 不能全是空白");
    }
    if (has_line_break(member->text)) {
        return fail_field(ValidationKind::SingleLine, prefix + "." + name + " 必须是单行字符串");
    }
    out = member->text;
    return true;
}

// 解析菜单 id：规则与 items 的 id 相同，但查重跨整棵菜单树（菜单根与节点共用一个命名空间）。
bool parse_menu_id(JsonValue const& object, std::string const& prefix, MenuScan& scan,
                   std::string& out) {
    auto fail_id = [&scan](ValidationKind kind, std::string message) {
        scan.error = fail(kind, std::move(message));
        return false;
    };

    JsonValue const* member = object.member("id");
    if (member == nullptr) return fail_id(ValidationKind::RequiredField, prefix + " 缺少 id");
    if (!member->is_string()) return fail_id(ValidationKind::FieldType, prefix + ".id 必须是字符串");
    if (member->text.empty()) return fail_id(ValidationKind::EmptyId, prefix + ".id 不能是空字符串");
    if (member->text.size() > kMaxIdBytes) {
        return fail_id(ValidationKind::FieldLimit,
                       prefix + ".id 有 " + std::to_string(member->text.size()) + " 字节，超过 " +
                           std::to_string(kMaxIdBytes));
    }
    for (std::string const& existing : scan.ids) {
        if (existing == member->text) {
            return fail_id(ValidationKind::DuplicateId, prefix + ".id 与前面的菜单节点重复：" + member->text);
        }
    }
    scan.ids.push_back(member->text);
    out = member->text;
    return true;
}

// 解析一个菜单节点（分组或叶子）。返回 false 时 scan.error 是拒绝原因。
bool parse_menu_node(JsonValue const& element, std::string const& prefix, std::size_t depth,
                     MenuScan& scan, MenuNode& out) {
    auto fail_node = [&scan](ValidationKind kind, std::string message) {
        scan.error = fail(kind, std::move(message));
        return false;
    };

    if (!element.is_object()) return fail_node(ValidationKind::MenuShape, prefix + " 必须是对象");
    if (depth > kMaxMenuDepth) {
        return fail_node(ValidationKind::MenuLimit,
                         prefix + " 嵌得太深：菜单根之下最多再嵌 " +
                             std::to_string(kMaxMenuDepth) + " 级");
    }
    if (++scan.nodes > kMaxMenuNodes) {
        return fail_node(ValidationKind::MenuLimit,
                         "菜单节点超过 " + std::to_string(kMaxMenuNodes) + " 个");
    }

    std::string id;
    if (!parse_menu_id(element, prefix, scan, id)) return false;

    std::string label;
    if (!parse_menu_text_field(element, "label", prefix, true, scan, label)) return false;

    JsonValue const* children = element.member("children");
    JsonValue const* command = element.member("command");
    if (children == nullptr && command == nullptr) {
        return fail_node(ValidationKind::MenuShape,
                         prefix + " 必须带 children（分组）或 command（叶子）");
    }
    if (children != nullptr && command != nullptr) {
        return fail_node(ValidationKind::MenuShape, prefix + " 不能同时带 children 与 command");
    }

    ValidationKind kind = ValidationKind::None;
    std::string message;
    MenuNode node;
    node.id = std::move(id);
    node.label = std::move(label);

    bool enabled_present = false;
    bool enabled = true;
    if (!optional_bool(element, "enabled", &enabled_present, &enabled, &kind, &message)) {
        return fail_node(kind, prefix + "." + message);
    }
    node.enabled = enabled;

    if (children != nullptr) {
        // 分组：不能被点击，也就没有"状态"这回事——带 checked（哪怕是 false）一样拒绝。
        if (element.member("checked") != nullptr) {
            return fail_node(ValidationKind::MenuShape, prefix + " 是分组，不能带 checked");
        }
        if (element.member("keepOpen") != nullptr) {
            return fail_node(ValidationKind::MenuShape, prefix + " 是分组，不能带 keepOpen");
        }
        if (!children->is_array()) {
            return fail_node(ValidationKind::MenuShape, prefix + ".children 必须是数组");
        }
        if (children->items.empty()) {
            return fail_node(ValidationKind::MenuShape, prefix + ".children 不能是空数组");
        }
        if (children->items.size() > kMaxMenuChildren) {
            return fail_node(ValidationKind::MenuLimit,
                             prefix + ".children 有 " + std::to_string(children->items.size()) +
                                 " 项，超过 " + std::to_string(kMaxMenuChildren) + " 项上限");
        }
        node.children.reserve(children->items.size());
        for (std::size_t index = 0; index < children->items.size(); ++index) {
            std::string const child_prefix = prefix + ".children[" + std::to_string(index) + "]";
            MenuNode child;
            if (!parse_menu_node(children->items[index], child_prefix, depth + 1, scan, child)) {
                return false;
            }
            node.children.push_back(std::move(child));
        }
        out = std::move(node);
        return true;
    }

    // 叶子：必须带非空白的指令。
    if (!command->is_string()) {
        return fail_node(ValidationKind::FieldType, prefix + ".command 必须是字符串");
    }
    if (command->text.empty()) {
        return fail_node(ValidationKind::MenuShape, prefix + ".command 不能是空字符串");
    }
    if (command->text.size() > kMaxCommandBytes) {
        return fail_node(ValidationKind::FieldLimit,
                         prefix + ".command 有 " + std::to_string(command->text.size()) +
                             " 字节，超过 " + std::to_string(kMaxCommandBytes));
    }
    if (is_blank(command->text)) {
        return fail_node(ValidationKind::Blank, prefix + ".command 不能全是空白");
    }
    if (has_line_break(command->text)) {
        return fail_node(ValidationKind::SingleLine, prefix + ".command 必须是单行字符串");
    }
    node.command = command->text;

    bool checked_present = false;
    bool checked = false;
    if (!optional_bool(element, "checked", &checked_present, &checked, &kind, &message)) {
        return fail_node(kind, prefix + "." + message);
    }
    node.checked = checked_present && checked;

    bool keep_open_present = false;
    bool keep_open = false;
    if (!optional_bool(element, "keepOpen", &keep_open_present, &keep_open, &kind, &message)) {
        return fail_node(kind, prefix + "." + message);
    }
    node.keep_open = keep_open_present && keep_open;

    out = std::move(node);
    return true;
}

// 解析事件里的 menus 数组（必填、可空、整棵替换）。只由 menu_event_validate 调用；数据快照
// 不再有 menus 字段，旧数据里的 menus 按未知字段忽略。
ValidationResult parse_menus_array(JsonValue const& menus, std::vector<Menu>& out) {
    if (menus.is_null()) return fail(ValidationKind::MenuShape, "menus 不能用 null");
    if (!menus.is_array()) return fail(ValidationKind::MenuShape, "menus 必须是数组");
    if (menus.items.size() > kMaxMenus) {
        return fail(ValidationKind::MenuLimit,
                    "menus 有 " + std::to_string(menus.items.size()) + " 棵，超过 " +
                        std::to_string(kMaxMenus) + " 棵上限");
    }

    MenuScan scan;
    std::vector<Menu> parsed;
    parsed.reserve(menus.items.size());
    for (std::size_t index = 0; index < menus.items.size(); ++index) {
        JsonValue const& element = menus.items[index];
        std::string const prefix = "menus[" + std::to_string(index) + "]";
        if (!element.is_object()) {
            return fail(ValidationKind::MenuShape, prefix + " 必须是对象");
        }
        // 菜单根也是一个节点，计入总数与 id 命名空间。
        if (++scan.nodes > kMaxMenuNodes) {
            return fail(ValidationKind::MenuLimit,
                        "菜单节点超过 " + std::to_string(kMaxMenuNodes) + " 个");
        }

        Menu menu;
        if (!parse_menu_id(element, prefix, scan, menu.id)) return scan.error;
        if (!parse_menu_text_field(element, "label", prefix, true, scan, menu.label)) {
            return scan.error;
        }
        // 菜单根也是一棵子菜单：不能被点击，所以既不能带 command 也不能带 checked。
        if (element.member("command") != nullptr) {
            return fail(ValidationKind::MenuShape, prefix + " 是菜单根，不能带 command");
        }
        if (element.member("checked") != nullptr) {
            return fail(ValidationKind::MenuShape, prefix + " 是菜单根，不能带 checked");
        }
        if (element.member("keepOpen") != nullptr) {
            return fail(ValidationKind::MenuShape, prefix + " 是菜单根，不能带 keepOpen");
        }

        JsonValue const* children = element.member("children");
        if (children == nullptr) {
            return fail(ValidationKind::MenuShape, prefix + " 缺少 children");
        }
        if (!children->is_array()) {
            return fail(ValidationKind::MenuShape, prefix + ".children 必须是数组");
        }
        if (children->items.empty()) {
            return fail(ValidationKind::MenuShape, prefix + ".children 不能是空数组");
        }
        if (children->items.size() > kMaxMenuChildren) {
            return fail(ValidationKind::MenuLimit,
                        prefix + ".children 有 " + std::to_string(children->items.size()) +
                            " 项，超过 " + std::to_string(kMaxMenuChildren) + " 项上限");
        }
        menu.children.reserve(children->items.size());
        for (std::size_t child_index = 0; child_index < children->items.size(); ++child_index) {
            std::string const child_prefix =
                prefix + ".children[" + std::to_string(child_index) + "]";
            MenuNode child;
            if (!parse_menu_node(children->items[child_index], child_prefix, 1, scan, child)) {
                return scan.error;
            }
            menu.children.push_back(std::move(child));
        }
        parsed.push_back(std::move(menu));
    }
    out = std::move(parsed);
    return pass();
}

// 菜单标识：ASCII [A-Za-z0-9_-]{1,128}。epoch / streamId / requestId 共用这一条规则。
bool is_valid_menu_token(std::string const& text) {
    if (text.empty() || text.size() > kMaxTokenBytes) return false;
    for (unsigned char const byte : text) {
        bool const allowed = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                             (byte >= '0' && byte <= '9') || byte == '_' || byte == '-';
        if (!allowed) return false;
    }
    return true;
}

ValidationResult require_token(JsonValue const& object, char const* name, std::string& out) {
    JsonValue const* member = object.member(name);
    if (member == nullptr) return fail(ValidationKind::RequiredField, std::string("缺少 ") + name);
    if (!member->is_string()) {
        return fail(ValidationKind::FieldType, std::string(name) + " 必须是字符串");
    }
    if (!is_valid_menu_token(member->text)) {
        return fail(ValidationKind::Token,
                    std::string(name) + " 必须匹配 [A-Za-z0-9_-]{1," +
                        std::to_string(kMaxTokenBytes) + "}");
    }
    out = member->text;
    return pass();
}

ValidationResult require_revision(JsonValue const& object, long long& out) {
    JsonValue const* member = object.member("revision");
    if (member == nullptr) return fail(ValidationKind::RequiredField, "缺少 revision");
    long long value = 0;
    if (!member->is_number() || !json_number_as_integer(*member, value)) {
        return fail(ValidationKind::Revision, "revision 必须是非负安全整数");
    }
    if (value < 0 || value > kMaxSafeInteger) {
        return fail(ValidationKind::Revision, "revision 超出 0.." + std::to_string(kMaxSafeInteger));
    }
    out = value;
    return pass();
}

// 快照与菜单事件共用的正文外壳：大小、BOM、UTF-8、严格 JSON、根必须是对象。
ValidationResult parse_root_object(std::string_view body, JsonValue& root) {
    if (body.size() > kMaxBodyBytes) {
        return fail(ValidationKind::TooLarge,
                    "正文 " + std::to_string(body.size()) + " 字节，超过 " +
                        std::to_string(kMaxBodyBytes) + " 字节上限");
    }

    // 允许开头的 UTF-8 BOM（EF BB BF），其余位置出现 BOM 一律当普通字符交给 JSON 解析。
    std::string_view text = body;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }

    if (!utf8_validate(text)) {
        return fail(ValidationKind::Encoding, "正文不是合法 UTF-8");
    }

    std::string parse_error;
    if (!json_parse(text, root, parse_error, JsonParseLimits{kMaxJsonDepth})) {
        return fail(ValidationKind::Parse, parse_error);
    }
    if (!root.is_object()) {
        return fail(ValidationKind::Root, "根值必须是对象");
    }
    return pass();
}

}  // namespace

char const* item_state_name(ItemState state) {
    switch (state) {
        case ItemState::Ok: return "ok";
        case ItemState::Warn: return "warn";
        case ItemState::Error: return "error";
    }
    return "ok";
}

char const* validation_kind_name(ValidationKind kind) {
    switch (kind) {
        case ValidationKind::None: return "none";
        case ValidationKind::TooLarge: return "too-large";
        case ValidationKind::Encoding: return "encoding";
        case ValidationKind::Parse: return "parse";
        case ValidationKind::Root: return "root";
        case ValidationKind::Version: return "version";
        case ValidationKind::Items: return "items";
        case ValidationKind::ItemShape: return "item-shape";
        case ValidationKind::RequiredField: return "required-field";
        case ValidationKind::FieldType: return "field-type";
        case ValidationKind::FieldLimit: return "field-limit";
        case ValidationKind::ItemCount: return "item-count";
        case ValidationKind::DuplicateId: return "duplicate-id";
        case ValidationKind::EmptyId: return "empty-id";
        case ValidationKind::InvalidState: return "invalid-state";
        case ValidationKind::Blank: return "blank";
        case ValidationKind::SingleLine: return "single-line";
        case ValidationKind::Expiry: return "expiry";
        case ValidationKind::MenuShape: return "menu-shape";
        case ValidationKind::MenuLimit: return "menu-limit";
        case ValidationKind::EventType: return "event-type";
        case ValidationKind::Token: return "token";
        case ValidationKind::Revision: return "revision";
        case ValidationKind::Status: return "status";
        case ValidationKind::Message: return "message";
    }
    return "unknown";
}

ValidationResult snapshot_validate(std::string_view body, Snapshot& out) {
    JsonValue root;
    ValidationResult const root_result = parse_root_object(body, root);
    if (!root_result.ok) return root_result;

    Snapshot snapshot;

    JsonValue const* version = root.member("version");
    if (version == nullptr) {
        return fail(ValidationKind::Version, "缺少 version");
    }
    if (!version->is_number()) {
        return fail(ValidationKind::Version, "version 必须是数字 1");
    }
    if (version->number != 1.0) {
        return fail(ValidationKind::Version, "不支持的 version（只接受 1）");
    }
    snapshot.version = 1;

    JsonValue const* items = root.member("items");
    if (items == nullptr) {
        return fail(ValidationKind::Items, "缺少 items");
    }
    if (!items->is_array()) {
        return fail(ValidationKind::Items, "items 必须是数组");
    }
    if (items->items.size() > kMaxItems) {
        return fail(ValidationKind::ItemCount,
                    "items 有 " + std::to_string(items->items.size()) + " 项，超过 " +
                        std::to_string(kMaxItems) + " 项上限");
    }

    if (JsonValue const* expires = root.member("expiresAtMs"); expires != nullptr) {
        if (expires->is_null()) {
            return fail(ValidationKind::Expiry, "expiresAtMs 不能用 null");
        }
        // 按“数值”判断，不按写法：1000.0、1e3、9.007199254740991e15 都是合法整数，
        // 1e-3、1.5 以及超出安全整数范围的值整份拒绝。
        long long value = 0;
        if (!expires->is_number() || !json_number_as_integer(*expires, value)) {
            return fail(ValidationKind::Expiry,
                        "expiresAtMs 必须是非负安全整数（Unix 毫秒），当前不是一个整数");
        }
        if (value < 0 || value > kMaxSafeInteger) {
            return fail(ValidationKind::Expiry,
                        "expiresAtMs 超出 0.." + std::to_string(kMaxSafeInteger));
        }
        snapshot.has_expires_at = true;
        snapshot.expires_at_ms = value;
    }

    snapshot.items.reserve(items->items.size());
    for (std::size_t index = 0; index < items->items.size(); ++index) {
        JsonValue const& element = items->items[index];
        std::string const prefix = item_prefix(index);
        if (!element.is_object()) {
            return fail(ValidationKind::ItemShape, prefix + " 必须是对象");
        }

        SnapshotItem item;

        JsonValue const* id = element.member("id");
        if (id == nullptr) {
            return fail(ValidationKind::RequiredField, prefix + " 缺少 id");
        }
        if (!id->is_string()) {
            return fail(ValidationKind::FieldType, prefix + ".id 必须是字符串");
        }
        if (id->text.empty()) {
            return fail(ValidationKind::EmptyId, prefix + ".id 不能是空字符串");
        }
        if (id->text.size() > kMaxIdBytes) {
            return fail(ValidationKind::FieldLimit,
                        prefix + ".id 有 " + std::to_string(id->text.size()) + " 字节，超过 " +
                            std::to_string(kMaxIdBytes));
        }
        for (SnapshotItem const& existing : snapshot.items) {
            if (existing.id == id->text) {
                return fail(ValidationKind::DuplicateId, prefix + ".id 与前面的条目重复：" + id->text);
            }
        }
        item.id = id->text;

        JsonValue const* label = element.member("label");
        if (label == nullptr) {
            return fail(ValidationKind::RequiredField, prefix + " 缺少 label");
        }
        if (!label->is_string()) {
            return fail(ValidationKind::FieldType, prefix + ".label 必须是字符串");
        }
        if (label->text.size() > kMaxLabelBytes) {
            return fail(ValidationKind::FieldLimit,
                        prefix + ".label 有 " + std::to_string(label->text.size()) + " 字节，超过 " +
                            std::to_string(kMaxLabelBytes));
        }
        if (has_line_break(label->text)) {
            return fail(ValidationKind::SingleLine, prefix + ".label 必须是单行字符串");
        }
        item.label = label->text;

        JsonValue const* value = element.member("value");
        if (value == nullptr) {
            return fail(ValidationKind::RequiredField, prefix + " 缺少 value");
        }
        if (!value->is_string()) {
            return fail(ValidationKind::FieldType, prefix + ".value 必须是字符串");
        }
        if (value->text.size() > kMaxValueBytes) {
            return fail(ValidationKind::FieldLimit,
                        prefix + ".value 有 " + std::to_string(value->text.size()) + " 字节，超过 " +
                            std::to_string(kMaxValueBytes));
        }
        if (has_line_break(value->text)) {
            return fail(ValidationKind::SingleLine, prefix + ".value 必须是单行字符串");
        }
        item.value = value->text;

        if (is_blank(item.label) && is_blank(item.value)) {
            return fail(ValidationKind::Blank, prefix + " 的 label 与 value 不能同时为空白");
        }

        bool state_present = false;
        std::string state_text;
        ValidationKind kind = ValidationKind::None;
        std::string message;
        if (!optional_string(element, "state", &state_present, &state_text, &kind, &message)) {
            return fail(kind, prefix + "." + message);
        }
        if (state_present) {
            if (state_text == "ok") {
                item.state = ItemState::Ok;
            } else if (state_text == "warn") {
                item.state = ItemState::Warn;
            } else if (state_text == "error") {
                item.state = ItemState::Error;
            } else {
                return fail(ValidationKind::InvalidState,
                            prefix + ".state 只允许 ok / warn / error，收到 " + state_text);
            }
        }

        bool detail_present = false;
        std::string detail_text;
        if (!optional_string(element, "detail", &detail_present, &detail_text, &kind, &message)) {
            return fail(kind, prefix + "." + message);
        }
        if (detail_present) {
            if (detail_text.size() > kMaxDetailBytes) {
                return fail(ValidationKind::FieldLimit,
                            prefix + ".detail 有 " + std::to_string(detail_text.size()) +
                                " 字节，超过 " + std::to_string(kMaxDetailBytes));
            }
            item.detail = detail_text;
        }

        snapshot.items.push_back(std::move(item));
    }

    // 数据快照不再有 menus：旧生产端仍带 menus 时按未知字段忽略（不校验、不拒绝）。
    out = std::move(snapshot);
    return pass();
}

ValidationResult menu_event_validate(std::string_view body, MenuEvent& out) {
    JsonValue root;
    ValidationResult const root_result = parse_root_object(body, root);
    if (!root_result.ok) return root_result;

    JsonValue const* version = root.member("version");
    if (version == nullptr) return fail(ValidationKind::Version, "缺少 version");
    if (!version->is_number()) return fail(ValidationKind::Version, "version 必须是数字 1");
    if (version->number != 1.0) return fail(ValidationKind::Version, "不支持的 version（只接受 1）");

    JsonValue const* type = root.member("type");
    if (type == nullptr) return fail(ValidationKind::EventType, "缺少 type");
    if (!type->is_string()) return fail(ValidationKind::EventType, "type 必须是字符串");
    if (type->text != "menu.snapshot" && type->text != "command.result") {
        return fail(ValidationKind::EventType, "不支持的 type：" + type->text);
    }

    MenuEvent event;
    event.type = type->text;

    if (event.type == "menu.snapshot") {
        ValidationResult token = require_token(root, "epoch", event.epoch);
        if (!token.ok) return token;
        token = require_token(root, "streamId", event.stream_id);
        if (!token.ok) return token;
        ValidationResult revision = require_revision(root, event.revision);
        if (!revision.ok) return revision;
        JsonValue const* menus = root.member("menus");
        if (menus == nullptr) return fail(ValidationKind::RequiredField, "缺少 menus");
        ValidationResult parsed = parse_menus_array(*menus, event.menus);
        if (!parsed.ok) return parsed;
    } else {
        ValidationResult token = require_token(root, "requestId", event.request_id);
        if (!token.ok) return token;
        JsonValue const* status = root.member("status");
        if (status == nullptr) return fail(ValidationKind::RequiredField, "缺少 status");
        if (!status->is_string()) return fail(ValidationKind::Status, "status 必须是字符串");
        if (status->text != "committed" && status->text != "unchanged" &&
            status->text != "rejected" && status->text != "conflict" &&
            status->text != "failed") {
            return fail(ValidationKind::Status,
                        "status 只允许 committed / unchanged / rejected / conflict / failed，收到 " +
                            status->text);
        }
        event.status = status->text;
        ValidationResult revision = require_revision(root, event.revision);
        if (!revision.ok) return revision;
        if (JsonValue const* message = root.member("message"); message != nullptr) {
            if (message->is_null()) return fail(ValidationKind::FieldType, "message 不能用 null");
            if (!message->is_string()) return fail(ValidationKind::FieldType, "message 必须是字符串");
            if (message->text.empty()) return fail(ValidationKind::Message, "message 不能是空字符串");
            if (message->text.size() > kMaxMessageBytes) {
                return fail(ValidationKind::FieldLimit,
                            "message 有 " + std::to_string(message->text.size()) + " 字节，超过 " +
                                std::to_string(kMaxMessageBytes));
            }
            if (has_line_break(message->text)) {
                return fail(ValidationKind::SingleLine, "message 必须是单行字符串");
            }
            event.message = message->text;
        }
    }

    out = std::move(event);
    return pass();
}

}  // namespace deskfeed
