// 全部离线用例：协议解析与校验、健康/到期状态机、调度、命令行、控制通道线格式、
// 地址处理、设置落盘、进程绑定、以及回环 mock 生产端上的 HTTP 墙钟预算与取消。
// 不读凭据、不连外网、不注入 explorer、不碰用户正在跑的实例。
//
// 运行：build/bin/deskfeed-tests.exe [--filter <子串>] [--timing]

// winsock2.h 必须先于 windows.h（否则 windows.h 会先拉进 winsock 1 的头）。
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/health.h"
#include "core/json.h"
#include "core/schedule.h"
#include "core/snapshot.h"
#include "core/utf8.h"
#include "display/frame.h"
#include "display/mailbox.h"
#include "display/taskbar_layout.h"
#include "ipc/binding.h"
#include "ipc/command.h"
#include "ipc/control_channel.h"
#include "ipc/deelevation.h"
#include "ipc/settings.h"
#include "net/http_client.h"
#include "net/url.h"
#include "platform/console.h"
#include "platform/paths.h"
#include "platform/shell_open.h"
#include "tests/test_support.h"

using namespace deskfeed;

namespace testing {

std::vector<Case>& cases() {
    static std::vector<Case> instance;
    return instance;
}

[[noreturn]] void report_failure(std::string message) { throw Failure{std::move(message)}; }

}  // namespace testing

namespace {

// ---- 小工具 ----------------------------------------------------------------

// 单调时钟，只用于用例里的“不许拖过预算”这类计时断言。
long long tick_ms() { return static_cast<long long>(::GetTickCount64()); }

// `--timing`：给每条用例的输出补上耗时（毫秒）。默认关闭，输出与以前一致。
bool g_case_timing = false;

std::string timing_suffix(long long started) {
    if (!g_case_timing) {
        return std::string();
    }
    return "  [" + std::to_string(::GetTickCount64() - started) + " ms]";
}

// 墙钟 Unix 毫秒：协议里的 expiresAtMs 就是这个域。与进程内的绝对时间比较必须用它，
// 不能拿单调时钟凑（两者不能互相换算）。
long long unix_ms() {
    FILETIME file_time{};
    ::GetSystemTimeAsFileTime(&file_time);
    ULARGE_INTEGER value{};
    value.LowPart = file_time.dwLowDateTime;
    value.HighPart = file_time.dwHighDateTime;
    return static_cast<long long>(value.QuadPart / 10000ULL) - 11644473600000LL;
}

std::string body_with(std::string const& items, std::string const& extra = std::string()) {
    return "{\"version\":1,\"items\":" + items + extra + "}";
}

// 一份仍带旧 menus 字段的数据快照正文：读数留空，menus 原样拼接（现在按未知字段忽略）。
std::string body_with_legacy_menus(std::string const& menus) {
    return "{\"version\":1,\"items\":[],\"menus\":" + menus + "}";
}

// 一条完整的 menu.snapshot 事件正文（SSE 单个 data JSON 的形状）。
std::string menu_snapshot_body(std::string const& menus, std::string const& epoch = "e1",
                               std::string const& stream_id = "s1", long long revision = 1) {
    return "{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"" + epoch +
           "\",\"revision\":" + std::to_string(revision) + ",\"streamId\":\"" + stream_id +
           "\",\"menus\":" + menus + "}";
}

MenuEvent must_accept_menu(std::string const& body) {
    MenuEvent event;
    ValidationResult const result = menu_event_validate(body, event);
    if (!result.ok) {
        testing::report_failure("expected menu event accept, got " +
                                std::string(validation_kind_name(result.kind)) + ": " +
                                result.message);
    }
    return event;
}

ValidationKind must_reject_menu(std::string const& body) {
    MenuEvent event;
    ValidationResult const result = menu_event_validate(body, event);
    if (result.ok) {
        testing::report_failure("expected menu event reject, got accept");
    }
    return result.kind;
}

Snapshot must_accept(std::string const& body) {
    Snapshot snapshot;
    ValidationResult const result = snapshot_validate(body, snapshot);
    if (!result.ok) {
        testing::report_failure("expected accept, got " +
                                std::string(validation_kind_name(result.kind)) + ": " +
                                result.message);
    }
    return snapshot;
}

ValidationKind must_reject(std::string const& body) {
    Snapshot snapshot;
    ValidationResult const result = snapshot_validate(body, snapshot);
    if (result.ok) {
        testing::report_failure("expected reject, got accept");
    }
    return result.kind;
}

std::string one_item(std::string const& id = "cpu", std::string const& label = "CPU",
                     std::string const& value = "54") {
    return "[{\"id\":\"" + id + "\",\"label\":\"" + label + "\",\"value\":\"" + value + "\"}]";
}

std::wstring temp_directory() {
    wchar_t buffer[MAX_PATH]{};
    DWORD const chars = ::GetTempPathW(static_cast<DWORD>(std::size(buffer)), buffer);
    std::wstring base = chars > 0 ? std::wstring(buffer, chars) : std::wstring(L".\\");
    if (!base.empty() && base.back() == L'\\') {
        base.pop_back();
    }
    static int counter = 0;
    return base + L"\\deskfeed-tests-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
           std::to_wstring(++counter);
}

}  // namespace

// ---- JSON ------------------------------------------------------------------

TEST(json_basic_values) {
    JsonValue value;
    std::string error;
    CHECK(json_parse("{\"a\":1,\"b\":[true,null,\"x\"]}", value, error));
    CHECK(value.is_object());
    CHECK_EQ(value.members.size(), static_cast<std::size_t>(2));
    CHECK(value.member("a") != nullptr);
    CHECK(value.member("a")->is_number());
    CHECK_EQ(value.member("a")->number_token, std::string("1"));
    CHECK(value.member("missing") == nullptr);
}

TEST(json_rejects_trailing_content) {
    JsonValue value;
    std::string error;
    CHECK(!json_parse("{} {}", value, error));
    CHECK(!json_parse("1 2", value, error));
}

TEST(json_rejects_duplicate_keys) {
    JsonValue value;
    std::string error;
    CHECK(!json_parse("{\"a\":1,\"a\":2}", value, error));
}

TEST(json_depth_limit) {
    std::string deep;
    for (int index = 0; index < 40; ++index) {
        deep += "[";
    }
    for (int index = 0; index < 40; ++index) {
        deep += "]";
    }
    JsonValue value;
    std::string error;
    CHECK(!json_parse(deep, value, error, JsonParseLimits{32}));

    std::string exact;
    for (int index = 0; index < 32; ++index) {
        exact += "[";
    }
    for (int index = 0; index < 32; ++index) {
        exact += "]";
    }
    CHECK(json_parse(exact, value, error, JsonParseLimits{32}));
}

TEST(json_string_escapes_and_surrogates) {
    JsonValue value;
    std::string error;
    CHECK(json_parse("\"\\u0041\\u00e9\\ud83d\\ude00\"", value, error));
    CHECK_EQ(value.text, std::string("A\xc3\xa9\xf0\x9f\x98\x80"));
    CHECK(!json_parse("\"\\ud83d\"", value, error));      // 孤立高代理项
    CHECK(!json_parse("\"\\udc00\"", value, error));      // 孤立低代理项
    CHECK(!json_parse("\"a\nb\"", value, error));         // 裸控制字符
}

TEST(json_rejects_invalid_utf8) {
    JsonValue value;
    std::string error;
    std::string const invalid = "\"\xC3\x28\"";
    CHECK(!json_parse(invalid, value, error));
}

TEST(json_exact_integer_semantics) {
    JsonValue value;
    std::string error;
    long long out = 0;

    CHECK(json_parse("1e3", value, error));
    CHECK(json_number_as_integer(value, out));
    CHECK_EQ(out, 1000LL);

    CHECK(json_parse("1000.0", value, error));
    CHECK(json_number_as_integer(value, out));
    CHECK_EQ(out, 1000LL);

    CHECK(json_parse("9.007199254740991e15", value, error));
    CHECK(json_number_as_integer(value, out));
    CHECK_EQ(out, 9007199254740991LL);

    CHECK(json_parse("9007199254740992", value, error));
    CHECK(json_number_as_integer(value, out));
    CHECK_EQ(out, 9007199254740992LL);  // 是整数，超出安全范围由协议层拒绝

    CHECK(json_parse("1e-3", value, error));
    CHECK(!json_number_as_integer(value, out));

    CHECK(json_parse("1.5", value, error));
    CHECK(!json_number_as_integer(value, out));

    CHECK(json_parse("-0", value, error));
    CHECK(json_number_as_integer(value, out));
    CHECK_EQ(out, 0LL);
}

// ---- 快照协议 --------------------------------------------------------------

TEST(snapshot_accepts_minimal) {
    Snapshot const snapshot = must_accept(body_with(one_item()));
    CHECK_EQ(snapshot.version, 1LL);
    CHECK_EQ(snapshot.items.size(), static_cast<std::size_t>(1));
    CHECK_EQ(snapshot.items[0].id, std::string("cpu"));
    CHECK(snapshot.items[0].state == ItemState::Ok);
    CHECK(!snapshot.has_expires_at);
}

TEST(snapshot_accepts_empty_items) {
    Snapshot const snapshot = must_accept(body_with("[]"));
    CHECK(snapshot.items.empty());
}

TEST(snapshot_accepts_bom) {
    Snapshot const snapshot = must_accept("\xEF\xBB\xBF" + body_with(one_item()));
    CHECK_EQ(snapshot.items.size(), static_cast<std::size_t>(1));
}

TEST(snapshot_ignores_unknown_fields) {
    Snapshot const snapshot = must_accept(
        "{\"version\":1,\"extra\":{\"deep\":[1,2,3]},\"items\":[{\"id\":\"a\",\"label\":\"L\","
        "\"value\":\"V\",\"unknown\":true}]}");
    CHECK_EQ(snapshot.items.size(), static_cast<std::size_t>(1));
}

TEST(snapshot_required_fields_and_types) {
    CHECK(must_reject("{\"items\":[]}") == ValidationKind::Version);
    CHECK(must_reject("{\"version\":2,\"items\":[]}") == ValidationKind::Version);
    CHECK(must_reject("{\"version\":\"1\",\"items\":[]}") == ValidationKind::Version);
    CHECK(must_reject("{\"version\":1}") == ValidationKind::Items);
    CHECK(must_reject("{\"version\":1,\"items\":{}}") == ValidationKind::Items);
    CHECK(must_reject("{\"version\":1,\"items\":[1]}") == ValidationKind::ItemShape);
    CHECK(must_reject(body_with("[{\"label\":\"L\",\"value\":\"V\"}]")) ==
          ValidationKind::RequiredField);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"value\":\"V\"}]")) ==
          ValidationKind::RequiredField);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\"}]")) ==
          ValidationKind::RequiredField);
    CHECK(must_reject(body_with("[{\"id\":1,\"label\":\"L\",\"value\":\"V\"}]")) ==
          ValidationKind::FieldType);
}

TEST(snapshot_ids_and_states) {
    CHECK(must_reject(body_with("[{\"id\":\"\",\"label\":\"L\",\"value\":\"V\"}]")) ==
          ValidationKind::EmptyId);
    CHECK(must_reject(body_with(
              "[{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\"},"
              "{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\"}]")) == ValidationKind::DuplicateId);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\",\"state\":\"bad\"}]")) ==
          ValidationKind::InvalidState);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\",\"state\":null}]")) ==
          ValidationKind::FieldType);
    Snapshot const snapshot = must_accept(
        body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\",\"state\":\"error\"}]"));
    CHECK(snapshot.items[0].state == ItemState::Error);
}

TEST(snapshot_capacity_limits) {
    CHECK(must_reject(body_with("[{\"id\":\"" + std::string(kMaxIdBytes + 1, 'a') +
                                "\",\"label\":\"L\",\"value\":\"V\"}]")) ==
          ValidationKind::FieldLimit);
    must_accept(body_with("[{\"id\":\"" + std::string(kMaxIdBytes, 'a') +
                          "\",\"label\":\"L\",\"value\":\"V\"}]"));

    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"" +
                                std::string(kMaxLabelBytes + 1, 'l') + "\",\"value\":\"V\"}]")) ==
          ValidationKind::FieldLimit);
    must_accept(body_with("[{\"id\":\"a\",\"label\":\"" + std::string(kMaxLabelBytes, 'l') +
                          "\",\"value\":\"V\"}]"));

    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"" +
                                std::string(kMaxValueBytes + 1, 'v') + "\"}]")) ==
          ValidationKind::FieldLimit);

    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\",\"detail\":\"" +
                                std::string(kMaxDetailBytes + 1, 'd') + "\"}]")) ==
          ValidationKind::FieldLimit);

    std::string items = "[";
    for (std::size_t index = 0; index < kMaxItems + 1; ++index) {
        if (index > 0) {
            items += ",";
        }
        items += "{\"id\":\"i" + std::to_string(index) + "\",\"label\":\"L\",\"value\":\"V\"}";
    }
    items += "]";
    CHECK(must_reject(body_with(items)) == ValidationKind::ItemCount);

    std::string const huge(kMaxBodyBytes + 1, 'x');
    CHECK(must_reject(huge) == ValidationKind::TooLarge);
}

TEST(snapshot_blank_and_single_line) {
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"  \",\"value\":\"\\t \"}]")) ==
          ValidationKind::Blank);
    must_accept(body_with("[{\"id\":\"a\",\"label\":\"\",\"value\":\"V\"}]"));
    must_accept(body_with("[{\"id\":\"a\",\"label\":\"\\u3000\",\"value\":\"V\"}]"));
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"\\u3000\",\"value\":\"\\u00a0\"}]")) ==
          ValidationKind::Blank);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"a\\nb\",\"value\":\"V\"}]")) ==
          ValidationKind::SingleLine);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"a\\u2028b\"}]")) ==
          ValidationKind::SingleLine);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"a\\u0085b\"}]")) ==
          ValidationKind::SingleLine);
    // 垂直制表（U+000B）与换页（U+000C）同样是硬换行。
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"a\\u000bb\",\"value\":\"V\"}]")) ==
          ValidationKind::SingleLine);
    CHECK(must_reject(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"a\\u000cb\"}]")) ==
          ValidationKind::SingleLine);
    // 制表符不算换行。
    must_accept(body_with("[{\"id\":\"a\",\"label\":\"L\\t\",\"value\":\"V\"}]"));
}

TEST(utf8_line_break_predicate_covers_unicode_hard_breaks) {
    // 谓词本身逐项钉住：CR / LF / VT / FF / NEL / LS / PS 是硬换行。
    CHECK(has_line_break("\r"));
    CHECK(has_line_break("\n"));
    CHECK(has_line_break("\v"));
    CHECK(has_line_break("\f"));
    CHECK(has_line_break("a\xC2\x85z"));      // U+0085 NEL
    CHECK(has_line_break("a\xE2\x80\xA8z"));  // U+2028 LINE SEPARATOR
    CHECK(has_line_break("a\xE2\x80\xA9z"));  // U+2029 PARAGRAPH SEPARATOR
    // 制表符、空格、空串都不是换行。
    CHECK(!has_line_break("\t"));
    CHECK(!has_line_break("plain text"));
    CHECK(!has_line_break(""));
    // 不是合法 UTF-8 时退回 ASCII 兜底：明显的 CR / LF 仍判为换行，其余不误判。
    CHECK(has_line_break("a\xFF\r" "b"));
    CHECK(!has_line_break("a\xFF" "b"));
}

TEST(snapshot_expiry_field) {
    Snapshot const snapshot = must_accept(body_with(one_item(), ",\"expiresAtMs\":1000"));
    CHECK(snapshot.has_expires_at);
    CHECK_EQ(snapshot.expires_at_ms, 1000LL);

    must_accept(body_with(one_item(), ",\"expiresAtMs\":1000.0"));
    must_accept(body_with(one_item(), ",\"expiresAtMs\":1e3"));
    must_accept(body_with(one_item(), ",\"expiresAtMs\":9007199254740991.0"));

    CHECK(must_reject(body_with(one_item(), ",\"expiresAtMs\":1e-3")) == ValidationKind::Expiry);
    CHECK(must_reject(body_with(one_item(), ",\"expiresAtMs\":1.5")) == ValidationKind::Expiry);
    CHECK(must_reject(body_with(one_item(), ",\"expiresAtMs\":9007199254740992")) ==
          ValidationKind::Expiry);
    CHECK(must_reject(body_with(one_item(), ",\"expiresAtMs\":-1")) == ValidationKind::Expiry);
    CHECK(must_reject(body_with(one_item(), ",\"expiresAtMs\":null")) == ValidationKind::Expiry);
}

// ---- 健康 / 到期状态机 ------------------------------------------------------

TEST(menu_snapshot_accepts_tree) {
    MenuEvent const event = must_accept_menu(menu_snapshot_body(
        "[{\"id\":\"sample-menu\",\"label\":\"示例菜单\",\"children\":["
        "{\"id\":\"sample-item-1\",\"label\":\"选项一\",\"command\":\"do-action-1\","
        "\"checked\":true,\"keepOpen\":true},"
        "{\"id\":\"sample-item-2\",\"label\":\"选项二\",\"command\":\"do-action-2\","
        "\"keepOpen\":false},"
        "{\"id\":\"sample-more\",\"label\":\"更多\",\"enabled\":false,\"children\":["
        "{\"id\":\"sample-item-3\",\"label\":\"选项三\",\"command\":\"do-action-3\"}]}]}]"));
    CHECK(event.type == "menu.snapshot");
    CHECK(event.epoch == "e1");
    CHECK(event.stream_id == "s1");
    CHECK_EQ(event.revision, 1LL);
    CHECK_EQ(event.menus.size(), 1u);
    Menu const& menu = event.menus[0];
    CHECK(menu.id == "sample-menu");
    CHECK(menu.label == "示例菜单");
    CHECK_EQ(menu.children.size(), 3u);
    // 叶子：指令原样保留，√ 照收到的样子记。
    CHECK(menu.children[0].command == "do-action-1");
    CHECK(menu.children[0].checked);
    CHECK(menu.children[0].keep_open);
    CHECK(!menu.children[1].checked);
    CHECK(menu.children[1].enabled);
    CHECK(!menu.children[1].keep_open);
    // 分组：没有指令、有子项，enabled 可以是 false。
    CHECK(menu.children[2].command.empty());
    CHECK(!menu.children[2].enabled);
    CHECK(!menu.children[2].keep_open);
    CHECK_EQ(menu.children[2].children.size(), 1u);
    CHECK(!menu.children[2].children[0].keep_open);

    // menus 必填但允许空数组：空菜单数组表示当前没有菜单。
    CHECK(must_accept_menu(menu_snapshot_body("[]")).menus.empty());
    // 未知字段在各层仍被忽略（菜单也不破例）。
    CHECK_EQ(must_accept_menu(menu_snapshot_body(
                 "[{\"id\":\"m\",\"label\":\"L\",\"whatever\":1,\"children\":["
                 "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\",\"future\":true}]}]"))
                 .menus.size(),
             1u);
}

TEST(menu_snapshot_shape_rules) {
    // 分组与叶子必须二选一。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\"}]}]")) ==
          ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\","
              "\"children\":[{\"id\":\"o\",\"label\":\"O\",\"command\":\"D\"}]}]}]")) ==
          ValidationKind::MenuShape);
    // 分组不能带 checked（带 false 也不行：分组没有"状态"这回事）。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"checked\":false,"
              "\"children\":[{\"id\":\"o\",\"label\":\"O\",\"command\":\"D\"}]}]}]")) ==
          ValidationKind::MenuShape);
    // 菜单根也是一棵子菜单：必须有非空 children，且不能带 command。
    CHECK(must_reject_menu(menu_snapshot_body("[{\"id\":\"m\",\"label\":\"L\"}]")) == ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body("[{\"id\":\"m\",\"label\":\"L\",\"children\":[]}]")) ==
          ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"command\":\"C\","
              "\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"D\"}]}]")) ==
          ValidationKind::MenuShape);
    // 类型层面。
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\","
              "\"revision\":1,\"menus\":null}") == ValidationKind::MenuShape);
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\","
              "\"revision\":1,\"menus\":{}}") == ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body("[1]")) == ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":1}]}]")) ==
          ValidationKind::FieldType);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\",\"checked\":null}]}]")) ==
          ValidationKind::FieldType);
    // keepOpen 只允许出现在叶子上：根与分组带（true 或 false）都拒绝；叶子类型不对也拒绝。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"keepOpen\":true,\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) == ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"keepOpen\":false,\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) == ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"g\",\"label\":\"G\",\"keepOpen\":true,\"children\":["
              "{\"id\":\"o\",\"label\":\"O\",\"command\":\"D\"}]}]}]")) ==
          ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"g\",\"label\":\"G\",\"keepOpen\":false,\"children\":["
              "{\"id\":\"o\",\"label\":\"O\",\"command\":\"D\"}]}]}]")) ==
          ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\",\"keepOpen\":null}]}]")) ==
          ValidationKind::FieldType);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\",\"keepOpen\":\"true\"}]}]")) ==
          ValidationKind::FieldType);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\",\"keepOpen\":1}]}]")) ==
          ValidationKind::FieldType);
    // menus 必填（可空数组，但不能省略、null 或对象）。
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\","
              "\"revision\":1}") == ValidationKind::RequiredField);
}

TEST(menu_snapshot_limits) {
    // 根数上限。
    {
        std::string menus;
        for (std::size_t index = 0; index < kMaxMenus + 1; ++index) {
            if (!menus.empty()) menus += ",";
            menus += "{\"id\":\"m" + std::to_string(index) + "\",\"label\":\"L\",\"children\":["
                     "{\"id\":\"n" + std::to_string(index) + "\",\"label\":\"N\",\"command\":\"C\"}]}";
        }
        CHECK(must_reject_menu(menu_snapshot_body("[" + menus + "]")) == ValidationKind::MenuLimit);
    }
    // 单层子项数上限。
    {
        std::string children;
        for (std::size_t index = 0; index < kMaxMenuChildren + 1; ++index) {
            if (!children.empty()) children += ",";
            children += "{\"id\":\"n" + std::to_string(index) + "\",\"label\":\"N\",\"command\":\"C\"}";
        }
        CHECK(must_reject_menu(menu_snapshot_body(
                  "[{\"id\":\"m\",\"label\":\"L\",\"children\":[" + children + "]}]")) ==
              ValidationKind::MenuLimit);
    }
    // 层级深度：菜单根之下最多 kMaxMenuDepth 级。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":["
              "{\"id\":\"d1\",\"label\":\"1\",\"children\":["
              "{\"id\":\"d2\",\"label\":\"2\",\"children\":["
              "{\"id\":\"d3\",\"label\":\"3\",\"children\":["
              "{\"id\":\"d4\",\"label\":\"4\",\"command\":\"C\"}]}]}]}]}]")) == ValidationKind::MenuLimit);
    // 节点总数上限：菜单根也计入，所以 4 棵 × 每棵 32 个子项（共 132 个）越界，
    // 4 棵 × 每棵 31 个（共 128 个）正好是上限。
    {
        auto menus_with = [](std::size_t children_per_menu) {
            std::string menus;
            for (std::size_t menu_index = 0; menu_index < kMaxMenus; ++menu_index) {
                std::string children;
                for (std::size_t index = 0; index < children_per_menu; ++index) {
                    if (!children.empty()) children += ",";
                    children += "{\"id\":\"n" + std::to_string(menu_index) + "_" +
                                std::to_string(index) + "\",\"label\":\"N\",\"command\":\"C\"}";
                }
                if (!menus.empty()) menus += ",";
                menus += "{\"id\":\"m" + std::to_string(menu_index) + "\",\"label\":\"L\",\"children\":[" +
                         children + "]}";
            }
            return "[" + menus + "]";
        };
        CHECK(must_reject_menu(menu_snapshot_body(menus_with(kMaxMenuChildren))) == ValidationKind::MenuLimit);
        CHECK_EQ(must_accept_menu(menu_snapshot_body(menus_with(kMaxMenuChildren - 1))).menus.size(), kMaxMenus);
    }
    // 字段上限：id / label / command。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"" + std::string(kMaxIdBytes + 1, 'i') +
              "\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) ==
          ValidationKind::FieldLimit);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"" + std::string(kMaxLabelBytes + 1, 'l') +
              "\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) ==
          ValidationKind::FieldLimit);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"" +
              std::string(kMaxCommandBytes + 1, 'c') + "\"}]}]")) == ValidationKind::FieldLimit);
    // 上限本身是合法的。
    CHECK_EQ(must_accept_menu(menu_snapshot_body(
                 "[{\"id\":\"" + std::string(kMaxIdBytes, 'i') + "\",\"label\":\"" +
                 std::string(kMaxLabelBytes, 'l') + "\",\"children\":[{\"id\":\"n\",\"label\":\"N\","
                 "\"command\":\"" + std::string(kMaxCommandBytes, 'c') + "\"}]}]"))
                 .menus.size(),
             1u);
}

TEST(menu_snapshot_text_rules) {
    // 标签与指令都不能是空白或空串——空白的菜单标题在界面上没有意义。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) ==
          ValidationKind::MenuShape);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\" \\t \",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) ==
          ValidationKind::Blank);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"  \"}]}]")) ==
          ValidationKind::Blank);
    // 单行判据与 items 一致：含 VT/NEL/LS 等硬换行都拒。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"a\\nb\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) ==
          ValidationKind::SingleLine);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"a\\u2028b\",\"command\":\"C\"}]}]")) ==
          ValidationKind::SingleLine);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"a\\u2029b\"}]}]")) ==
          ValidationKind::SingleLine);
    // id 跨层唯一：菜单根与节点共用一个命名空间。
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"dup\",\"label\":\"L\",\"children\":[{\"id\":\"dup\",\"label\":\"N\",\"command\":\"C\"}]}]")) ==
          ValidationKind::DuplicateId);
    CHECK(must_reject_menu(menu_snapshot_body(
              "[{\"id\":\"m1\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]},"
              "{\"id\":\"m2\",\"label\":\"L\",\"children\":[{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\"}]}]")) ==
          ValidationKind::DuplicateId);
}

TEST(menu_event_envelope_rules) {
    auto snapshot_with = [](std::string const& epoch, std::string const& stream_id,
                           std::string const& revision, std::string const& menus) {
        return "{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"" + epoch +
               "\",\"streamId\":\"" + stream_id + "\",\"revision\":" + revision +
               ",\"menus\":" + menus + "}";
    };

    // 版本：与数据快照同一条按数值判定的规则。
    CHECK_EQ(must_accept_menu(menu_snapshot_body("[]", "e", "s", 0)).revision, 0LL);
    CHECK_EQ(must_accept_menu(snapshot_with("e", "s", "1.0", "[]")).revision, 1LL);
    CHECK_EQ(must_accept_menu(snapshot_with("e", "s", "1e0", "[]")).revision, 1LL);
    CHECK_EQ(must_accept_menu(snapshot_with("e", "s", "9007199254740991", "[]")).revision,
          kMaxSafeInteger);
    CHECK(must_reject_menu("{\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\","
              "\"revision\":1,\"menus\":[]}") == ValidationKind::Version);
    CHECK(must_reject_menu("{\"version\":2,\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\","
              "\"revision\":1,\"menus\":[]}") == ValidationKind::Version);
    CHECK(must_reject_menu("{\"version\":\"1\",\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\","
              "\"revision\":1,\"menus\":[]}") == ValidationKind::Version);

    // type 必填且只认两种事件。
    CHECK(must_reject_menu("{\"version\":1,\"epoch\":\"e\",\"streamId\":\"s\",\"revision\":1,\"menus\":[]}") ==
          ValidationKind::EventType);
    CHECK(must_reject_menu("{\"version\":1,\"type\":1,\"epoch\":\"e\",\"streamId\":\"s\",\"revision\":1,\"menus\":[]}") ==
          ValidationKind::EventType);
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.other\",\"epoch\":\"e\",\"streamId\":\"s\",\"revision\":1,\"menus\":[]}") ==
          ValidationKind::EventType);

    // 正文外壳：BOM 允许；大小、UTF-8、JSON、根类型与数据快照共用判据。
    CHECK(must_accept_menu(std::string("\xEF\xBB\xBF") + menu_snapshot_body("[]")).menus.empty());
    CHECK(must_reject_menu(std::string(kMaxBodyBytes + 1, ' ')) == ValidationKind::TooLarge);
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"\xFF\"}") == ValidationKind::Encoding);
    CHECK(must_reject_menu("{") == ValidationKind::Parse);
    CHECK(must_reject_menu("[]") == ValidationKind::Root);

    // epoch / streamId：必填、ASCII [A-Za-z0-9_-]{1,128}。
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.snapshot\",\"streamId\":\"s\",\"revision\":1,\"menus\":[]}") ==
          ValidationKind::RequiredField);
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"revision\":1,\"menus\":[]}") ==
          ValidationKind::RequiredField);
    CHECK(must_reject_menu(snapshot_with("", "s", "1", "[]")) == ValidationKind::Token);
    CHECK(must_reject_menu(snapshot_with("bad epoch", "s", "1", "[]")) == ValidationKind::Token);
    CHECK(must_reject_menu(snapshot_with("bad/epoch", "s", "1", "[]")) == ValidationKind::Token);
    CHECK(must_reject_menu(snapshot_with("中文", "s", "1", "[]")) == ValidationKind::Token);
    CHECK(must_reject_menu(snapshot_with(std::string(kMaxTokenBytes + 1, 'e'), "s", "1", "[]")) ==
          ValidationKind::Token);
    CHECK(must_reject_menu(snapshot_with("e", "bad id", "1", "[]")) == ValidationKind::Token);
    CHECK(must_reject_menu(snapshot_with("e", std::string(kMaxTokenBytes + 1, 's'), "1", "[]")) ==
          ValidationKind::Token);
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":1,\"streamId\":\"s\",\"revision\":1,\"menus\":[]}") ==
          ValidationKind::FieldType);
    // 上限本身合法：128 个字母数字下划线连字符。
    std::string const long_token = "A" + std::string(kMaxTokenBytes - 1, 'z');
    CHECK_EQ(must_accept_menu(snapshot_with(long_token, long_token, "1", "[]")).epoch.size(),
             kMaxTokenBytes);
    CHECK_EQ(must_accept_menu(snapshot_with(long_token, long_token, "1", "[]")).stream_id.size(),
             kMaxTokenBytes);

    // revision：必填、非负安全整数，按数值判定。
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\",\"menus\":[]}") ==
          ValidationKind::RequiredField);
    CHECK(must_reject_menu(snapshot_with("e", "s", "-1", "[]")) == ValidationKind::Revision);
    CHECK(must_reject_menu(snapshot_with("e", "s", "1.5", "[]")) == ValidationKind::Revision);
    CHECK(must_reject_menu(snapshot_with("e", "s", "9007199254740992", "[]")) ==
          ValidationKind::Revision);
    CHECK(must_reject_menu(snapshot_with("e", "s", "\"1\"", "[]")) == ValidationKind::Revision);
    CHECK(must_reject_menu(snapshot_with("e", "s", "null", "[]")) == ValidationKind::Revision);

    // 未知字段忽略（顶层与菜单树内）。
    MenuEvent const extra = must_accept_menu(
        "{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"e\",\"streamId\":\"s\","
        "\"revision\":1,\"menus\":[],\"future\":{\"x\":1},\"requestId\":\"ignored\",\"status\":\"failed\"}");
    CHECK(extra.request_id.empty());
    CHECK(extra.status.empty());
    CHECK(extra.menus.empty());
}

TEST(command_result_event_rules) {
    auto body = [](std::string const& fields) {
        return "{\"version\":1,\"type\":\"command.result\"," + fields + "}";
    };
    MenuEvent const committed = must_accept_menu(
        body("\"requestId\":\"req_1\",\"status\":\"committed\",\"revision\":7"));
    CHECK(committed.type == "command.result");
    CHECK(committed.request_id == "req_1");
    CHECK(committed.status == "committed");
    CHECK_EQ(committed.revision, 7LL);
    CHECK(committed.message.empty());
    CHECK(committed.epoch.empty());
    CHECK(committed.stream_id.empty());
    CHECK(committed.menus.empty());

    // 五种 status 都接纳；message 可选，原样保留。
    CHECK(must_accept_menu(body("\"requestId\":\"r\",\"status\":\"unchanged\",\"revision\":0")).status ==
          "unchanged");
    CHECK(must_accept_menu(body("\"requestId\":\"r\",\"status\":\"rejected\",\"revision\":1")).status ==
          "rejected");
    CHECK(must_accept_menu(body("\"requestId\":\"r\",\"status\":\"conflict\",\"revision\":2")).status ==
          "conflict");
    CHECK(must_accept_menu(body("\"requestId\":\"r\",\"status\":\"failed\",\"revision\":3")).status ==
          "failed");
    CHECK(must_accept_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":3,\"message\":\"上游拒绝\""))
              .message == "上游拒绝");
    // 未知字段忽略：command.result 不读取 epoch / streamId / menus。
    MenuEvent const extra = must_accept_menu(body(
        "\"requestId\":\"r\",\"status\":\"committed\",\"revision\":1,"
        "\"epoch\":\"e\",\"streamId\":\"s\",\"menus\":[]"));
    CHECK(extra.epoch.empty());
    CHECK(extra.stream_id.empty());
    CHECK(extra.menus.empty());

    // 包络字段缺失与非法。
    CHECK(must_reject_menu("{\"version\":1,\"type\":\"command.result\",\"status\":\"committed\",\"revision\":1}") ==
          ValidationKind::RequiredField);
    CHECK(must_reject_menu(body("\"requestId\":\"r\",\"revision\":1")) == ValidationKind::RequiredField);
    CHECK(must_reject_menu(body("\"requestId\":\"r\",\"status\":\"committed\"")) ==
          ValidationKind::RequiredField);
    CHECK(must_reject_menu(body("\"requestId\":\"r\",\"status\":\"done\",\"revision\":1")) ==
          ValidationKind::Status);
    CHECK(must_reject_menu(body("\"requestId\":\"r\",\"status\":1,\"revision\":1")) ==
          ValidationKind::Status);
    CHECK(must_reject_menu(body("\"requestId\":\"\",\"status\":\"committed\",\"revision\":1")) ==
          ValidationKind::Token);
    CHECK(must_reject_menu(body("\"requestId\":\"bad id\",\"status\":\"committed\",\"revision\":1")) ==
          ValidationKind::Token);
    CHECK(must_reject_menu(body("\"requestId\":\"bad/id\",\"status\":\"committed\",\"revision\":1")) ==
          ValidationKind::Token);
    CHECK(must_reject_menu(body("\"requestId\":\"" + std::string(kMaxTokenBytes + 1, 'r') +
              "\",\"status\":\"committed\",\"revision\":1")) == ValidationKind::Token);
    CHECK(must_reject_menu(body("\"requestId\":\"r\",\"status\":\"committed\",\"revision\":-1")) ==
          ValidationKind::Revision);
    CHECK(must_reject_menu(body("\"requestId\":\"r\",\"status\":\"committed\",\"revision\":1.5")) ==
          ValidationKind::Revision);
    CHECK(must_reject_menu(body("\"requestId\":\"r\",\"status\":\"committed\",\"revision\":9007199254740992")) ==
          ValidationKind::Revision);

    // message 可选：非空、单行、纯文本，UTF-8 字节不超过 kMaxMessageBytes。
    CHECK_EQ(must_accept_menu(body(
                 "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":\"" +
                 std::string(kMaxMessageBytes, 'm') + "\""))
                 .message.size(),
             kMaxMessageBytes);
    CHECK(must_reject_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":\"\"")) ==
          ValidationKind::Message);
    CHECK(must_reject_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":\"" +
              std::string(kMaxMessageBytes + 1, 'm') + "\"")) == ValidationKind::FieldLimit);
    CHECK(must_reject_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":\"a\\nb\"")) ==
          ValidationKind::SingleLine);
    CHECK(must_reject_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":\"a\\u2028b\"")) ==
          ValidationKind::SingleLine);
    CHECK(must_reject_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":null")) ==
          ValidationKind::FieldType);
    CHECK(must_reject_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":1")) ==
          ValidationKind::FieldType);
    // 多字节 UTF-8 按字节数计：85 个汉字是 255 字节（合法），86 个是 258 字节（超限）。
    std::string chinese_ok;
    for (int index = 0; index < 85; ++index) chinese_ok += "汉";
    CHECK_EQ(must_accept_menu(body(
                 "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":\"" +
                 chinese_ok + "\""))
                 .message.size(),
             std::size_t(255));
    std::string const chinese_too_long = chinese_ok + "汉";
    CHECK(must_reject_menu(body(
              "\"requestId\":\"r\",\"status\":\"failed\",\"revision\":1,\"message\":\"" +
              chinese_too_long + "\"")) == ValidationKind::FieldLimit);
}

TEST(snapshot_ignores_legacy_menus_field) {
    // 原 version:1 数据 GET 保持：menus 现在是未知字段，旧形状（甚至非法形状）不再校验。
    CHECK_EQ(must_accept(body_with(one_item(), ",\"menus\":null")).items.size(), 1u);
    must_accept(body_with(one_item(), ",\"menus\":{}"));
    Snapshot const snapshot = must_accept(body_with(
        one_item(),
        ",\"menus\":[{\"id\":\"m\",\"label\":\"L\",\"children\":["
        "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\",\"keepOpen\":true}]}]"));
    CHECK_EQ(snapshot.items.size(), 1u);
    CHECK_EQ(snapshot.version, 1LL);
}

TEST(health_view_leaves_menus_to_the_menu_source) {
    HealthState health;
    health.set_configured(true);
    // 数据快照不再承载菜单：旧正文带 menus 也只是忽略，health 不会把它放进 View。
    health.apply_snapshot(must_accept(body_with_legacy_menus(
        "[{\"id\":\"m\",\"label\":\"L\",\"children\":[{\"id\":\"a\",\"label\":\"A\",\"command\":\"C\"}]}]")), 1000);
    CHECK(health.view().menus.empty());
    // 失败只染红读数；菜单源独立于读数健康，由主进程把当前菜单树合成进 View.menus。
    health.apply_failure(FailureKind::Transport, "连不上", 2000);
    View const failed = health.view();
    CHECK(failed.alarm);
    CHECK(failed.menus.empty());
    health.apply_snapshot(must_accept(body_with(one_item())), 3000);
    CHECK(health.view().menus.empty());
}

TEST(health_recovery_restores_per_item_state) {
    HealthState health;
    health.set_configured(true);
    health.apply_snapshot(must_accept(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\","
                                                "\"state\":\"warn\"}]")),
                          1000);
    health.apply_failure(FailureKind::Timeout, "超时", 2000);
    CHECK(health.view().alarm);

    health.apply_snapshot(must_accept(body_with("[{\"id\":\"a\",\"label\":\"L\",\"value\":\"V\","
                                                "\"state\":\"warn\"}]")),
                          3000);
    View const view = health.view();
    CHECK(!view.alarm);
    CHECK(view.items[0].state == ItemState::Warn);
}

TEST(health_empty_items_clear_then_failure_is_error) {
    HealthState health;
    health.set_configured(true);
    health.apply_snapshot(must_accept(body_with(one_item())), 1000);
    health.apply_snapshot(must_accept(body_with("[]")), 2000);
    View const cleared = health.view();
    CHECK(cleared.kind == ViewKind::Content);
    CHECK(cleared.items.empty());
    CHECK(!cleared.alarm);

    health.apply_failure(FailureKind::Transport, "连不上", 3000);
    View const failed = health.view();
    CHECK(failed.kind == ViewKind::Error);
    CHECK(failed.items.empty());
}

TEST(health_expiry_is_independent_and_not_renewed) {
    std::string const body = body_with(one_item(), ",\"expiresAtMs\":5000");
    HealthState health;
    health.set_configured(true);
    health.apply_snapshot(must_accept(body), 1000);
    CHECK(!health.expired());
    CHECK_EQ(health.next_expiry_ms(), 5000LL);

    health.tick(5000);
    CHECK(health.expired());
    View const expired = health.view();
    CHECK(expired.kind == ViewKind::Content);
    CHECK(expired.alarm);
    CHECK_EQ(expired.reason, std::string("快照已过期"));

    // 同一份旧快照再以 200 返回，不延长到期时间。
    health.apply_snapshot(must_accept(body), 6000);
    CHECK(health.expired());
    CHECK(health.view().alarm);
}

TEST(health_first_snapshot_already_expired_is_kept_red) {
    HealthState health;
    health.set_configured(true);
    health.apply_snapshot(must_accept(body_with(one_item(), ",\"expiresAtMs\":500")), 1000);
    View const view = health.view();
    CHECK(view.kind == ViewKind::Content);
    CHECK(view.alarm);
    CHECK_EQ(view.items.size(), static_cast<std::size_t>(1));
    CHECK(health.expired());
}

TEST(health_no_expiry_never_infers_age) {
    HealthState health;
    health.set_configured(true);
    health.apply_snapshot(must_accept(body_with(one_item())), 1000);
    health.tick(24LL * 60 * 60 * 1000);
    CHECK(!health.expired());
    CHECK(!health.view().alarm);
}

// ---- 调度 ------------------------------------------------------------------

TEST(schedule_defaults_and_clamps) {
    CHECK_EQ(schedule_clamp_poll(0).value, 30000LL);
    CHECK(schedule_clamp_poll(0).used_default);
    CHECK_EQ(schedule_clamp_poll(500).value, 1000LL);
    CHECK(schedule_clamp_poll(500).clamped);
    CHECK_EQ(schedule_clamp_poll(999999999999LL).value, schedule_bounds().poll_max);
    CHECK_EQ(schedule_clamp_retry(-5).value, 5000LL);
    CHECK_EQ(schedule_clamp_timeout(100).value, 1000LL);
    CHECK_EQ(schedule_clamp_timeout(100000).value, schedule_bounds().timeout_max);

    FetchScheduler scheduler;
    ScheduleConfig config;
    scheduler.set_config(config);
    scheduler.reset(1000);
    CHECK_EQ(scheduler.due_ms(), 1000LL);
    scheduler.on_result(true, 1000);
    CHECK_EQ(scheduler.due_ms(), 31000LL);
    scheduler.on_result(false, 1000);
    CHECK_EQ(scheduler.due_ms(), 6000LL);
}

// ---- 命令行 ----------------------------------------------------------------

TEST(command_basic_forms) {
    Command command;
    std::wstring error;

    CHECK(command_parse({}, command, error));
    CHECK(command.kind == CommandKind::Start);

    CHECK(command_parse({L"--url", L"http://127.0.0.1/s"}, command, error));
    CHECK(command.kind == CommandKind::Apply);
    CHECK_EQ(command.url, std::wstring(L"http://127.0.0.1/s"));
    CHECK(!command.has_pid);

    CHECK(command_parse({L"--url", L"http://x/", L"--pid", L"1234"}, command, error));
    CHECK(command.has_pid);
    CHECK_EQ(command.pid, 1234UL);

    CHECK(command_parse({L"--quit-if-bound", L"99"}, command, error));
    CHECK(command.kind == CommandKind::QuitIfBound);
    CHECK_EQ(command.pid, 99UL);
    CHECK_EQ(command.wait_exit_ms, 0UL);  // 缺省：只等 IPC 确认

    CHECK(command_parse({L"--quit-if-bound", L"99", L"--wait-exit-ms", L"60000"}, command, error));
    CHECK_EQ(command.wait_exit_ms, 60000UL);
    CHECK(command_parse({L"--quit", L"--wait-exit-ms", L"1"}, command, error));
    CHECK_EQ(command.wait_exit_ms, 1UL);
}

TEST(command_menu_url_requires_url_and_omission_clears) {
    Command command;
    std::wstring error;

    // 菜单源与快照源可以不同源；菜单参数顺序不影响结果。
    CHECK(command_parse({L"--url", L"http://snap/snapshot", L"--menu-url",
                         L"http://menu/events"},
                        command, error));
    CHECK(command.kind == CommandKind::Apply);
    CHECK_EQ(command.url, std::wstring(L"http://snap/snapshot"));
    CHECK_EQ(command.menu_url, std::wstring(L"http://menu/events"));

    CHECK(command_parse({L"--menu-url", L"http://menu/events", L"--url",
                         L"http://snap/snapshot"},
                        command, error));
    CHECK_EQ(command.menu_url, std::wstring(L"http://menu/events"));

    // 省略 --menu-url 表示清空菜单源：解析结果为空，调用方据此写回空值。
    CHECK(command_parse({L"--url", L"http://snap/snapshot"}, command, error));
    CHECK(command.menu_url.empty());

    // --menu-url 必须与 --url 一起使用；显式空地址与 --url 一样拒绝。
    CHECK(!command_parse({L"--menu-url", L"http://menu/events"}, command, error));
    CHECK(!command_parse({L"--url", L"http://snap/snapshot", L"--menu-url"}, command, error));
    CHECK(!command_parse({L"--url", L"http://snap/snapshot", L"--menu-url", L""}, command, error));
    CHECK(!command_parse({L"--quit", L"--menu-url", L"http://menu/events"}, command, error));
}

TEST(command_rejects_bad_forms) {
    Command command;
    std::wstring error;
    CHECK(!command_parse({L"--pid", L"123"}, command, error));
    CHECK(!command_parse({L"--url", L""}, command, error));
    CHECK(!command_parse({L"--scope", L""}, command, error));
    CHECK(!command_parse({L"--url", L"http://x", L"--quit"}, command, error));
    CHECK(!command_parse({L"--nope"}, command, error));
    CHECK(!command_parse({L"--pid", L"abc", L"--url", L"http://x"}, command, error));
    // --wait-exit-ms 只对退出类命令有效，且范围是 1..60000。
    CHECK(!command_parse({L"--url", L"http://x", L"--wait-exit-ms", L"100"}, command, error));
    CHECK(!command_parse({L"--quit", L"--wait-exit-ms", L"0"}, command, error));
    CHECK(!command_parse({L"--quit", L"--wait-exit-ms", L"60001"}, command, error));
    CHECK(!command_parse({L"--quit", L"--wait-exit-ms"}, command, error));
    CHECK(!command_parse({L"--quit-if-bound", L"9", L"--wait-exit-ms", L"abc"}, command, error));
}

TEST(command_isolation_flags) {
    Command command;
    std::wstring error;
    CHECK(command_parse({L"--headless", L"--scope", L"acc1"}, command, error));
    CHECK(command.headless);
    CHECK(command.no_taskbar);
    CHECK(command.hidden);
    CHECK_EQ(command.scope, std::wstring(L"acc1"));

    CHECK(command_parse({L"--no-inject"}, command, error));
    CHECK(command.no_taskbar);
    CHECK(!command.hidden);
}

TEST(command_integrity_requirement_only_for_taskbar_runs) {
    Command command;
    command.kind = CommandKind::Apply;
    command.has_url = true;
    command.url = L"http://127.0.0.1/snapshot";

    // 高（0x3000）与系统（0x4000）要降到中完整性；中、低不需要。
    CHECK(command_needs_medium_integrity(command, 0x3000u));
    CHECK(command_needs_medium_integrity(command, 0x4000u));
    CHECK(!command_needs_medium_integrity(command, kMediumIntegrityRid));
    CHECK(!command_needs_medium_integrity(command, 0x1000u));

    // 不碰任务栏的运行不需要降权：--headless 与 --no-inject/--no-taskbar。
    command.headless = true;
    CHECK(!command_interacts_with_taskbar(command));
    CHECK(!command_needs_medium_integrity(command, 0x3000u));
    command.headless = false;
    command.no_taskbar = true;
    CHECK(!command_needs_medium_integrity(command, 0x3000u));
    command.no_taskbar = false;

    // 只有会变成主进程的启动命令才值得重启；查询/退出类只是短命客户端。
    command.kind = CommandKind::Start;
    CHECK(command_needs_medium_integrity(command, 0x3000u));
    command.kind = CommandKind::Inspect;
    CHECK(!command_needs_medium_integrity(command, 0x3000u));
    command.kind = CommandKind::Quit;
    CHECK(!command_interacts_with_taskbar(command));
}

TEST(scope_validation) {
    std::wstring error;
    CHECK(scope_validate(L"", error));
    CHECK(scope_validate(L"acc-1_x", error));
    CHECK(!scope_validate(L"../evil", error));
    CHECK(!scope_validate(L"a\\b", error));
    CHECK(!scope_validate(std::wstring(33, L'a'), error));
    CHECK(!scope_validate(std::wstring(200, L'a'), error));
}

TEST(scope_env_oversized_is_rejected_not_silently_production) {
    // 超长/非法的环境变量实例名必须原样读出来并被拒绝；
    // 若被悄悄当成空串，测试就会落到生产命名空间上。
    ::SetEnvironmentVariableW(L"DESKFEED_SCOPE", std::wstring(200, L'a').c_str());
    std::wstring const oversized = instance_suffix();
    std::wstring error;
    CHECK_EQ(oversized.size(), static_cast<std::size_t>(200));
    CHECK(!scope_validate(oversized, error));

    ::SetEnvironmentVariableW(L"DESKFEED_SCOPE", L"bad/name");
    CHECK(!scope_validate(instance_suffix(), error));

    ::SetEnvironmentVariableW(L"DESKFEED_SCOPE", L"ok-1");
    CHECK(scope_validate(instance_suffix(), error));

    ::SetEnvironmentVariableW(L"DESKFEED_SCOPE", nullptr);
    CHECK_EQ(instance_suffix(), std::wstring());
}

// ---- 控制通道线格式 --------------------------------------------------------

TEST(control_roundtrip) {
    ControlRequest request;
    request.op = ControlOp::Command;
    request.sender_pid = 4321;
    request.args = {L"--url", L"http://127.0.0.1:8099/snapshot", L"--pid", L"77"};

    ControlRequest decoded;
    std::string error;
    CHECK(control_decode(control_encode(request), decoded, error));
    CHECK(decoded.op == ControlOp::Command);
    CHECK_EQ(decoded.sender_pid, 4321U);
    CHECK_EQ(decoded.args.size(), static_cast<std::size_t>(4));
    CHECK_EQ(decoded.args[2], std::wstring(L"--pid"));

    ControlRequest screens;
    screens.op = ControlOp::SetScreens;
    screens.sender_pid = 77;
    screens.args = {L"\\\\?\\DISPLAY#A#1", L"\\\\?\\DISPLAY#B#2"};
    std::string screens_error;
    CHECK(control_decode(control_encode(screens), decoded, screens_error));
    CHECK(decoded.op == ControlOp::SetScreens);
    CHECK_EQ(decoded.args.size(), static_cast<std::size_t>(2));
    CHECK_EQ(decoded.args[1], std::wstring(L"\\\\?\\DISPLAY#B#2"));

    // 生产端菜单的一次点击：三参数原样往返（根 id、节点 id、指令原文），指令里的符号不许被改写。
    ControlRequest command;
    command.op = ControlOp::MenuCommand;
    command.sender_pid = 77;
    command.args = {L"sample-menu", L"sample-item-2", L"Do action 2 \"quoted\" & more"};
    std::string command_error;
    CHECK(control_decode(control_encode(command), decoded, command_error));
    CHECK(decoded.op == ControlOp::MenuCommand);
    CHECK_EQ(decoded.args.size(), static_cast<std::size_t>(3));
    CHECK_EQ(decoded.args[0], std::wstring(L"sample-menu"));
    CHECK_EQ(decoded.args[1], std::wstring(L"sample-item-2"));
    CHECK_EQ(decoded.args[2], std::wstring(L"Do action 2 \"quoted\" & more"));
}

TEST(control_rejects_corrupt_payloads) {
    ControlRequest decoded;
    std::string error;
    CHECK(!control_decode("", decoded, error));
    CHECK(!control_decode("short", decoded, error));

    std::string bytes = control_encode(ControlRequest{ControlOp::Command, 1, {L"--quit"}});
    bytes[0] = 0x00;  // 破坏 magic
    CHECK(!control_decode(bytes, decoded, error));

    bytes = control_encode(ControlRequest{ControlOp::Command, 1, {L"--quit"}});
    bytes.push_back('x');  // 多余字节
    CHECK(!control_decode(bytes, decoded, error));
}

// ---- 地址 ------------------------------------------------------------------

TEST(url_crack_keeps_query_and_drops_fragment) {
    UrlParts parts;
    std::wstring error;
    CHECK(url_crack(L"http://127.0.0.1:8099/snapshot?case=a&x=1#frag", parts, error));
    CHECK_EQ(parts.scheme, std::wstring(L"http"));
    CHECK_EQ(parts.host, std::wstring(L"127.0.0.1"));
    CHECK_EQ(parts.port, static_cast<unsigned short>(8099));
    CHECK_EQ(parts.path, std::wstring(L"/snapshot?case=a&x=1"));
    CHECK(!parts.secure);

    CHECK(url_crack(L"https://example.com", parts, error));
    CHECK_EQ(parts.path, std::wstring(L"/"));
    CHECK(parts.secure);
}

TEST(url_crack_rejects_whitespace_and_bad_scheme) {
    UrlParts parts;
    std::wstring error;
    CHECK(!url_crack(L" http://x/", parts, error));
    CHECK(!url_crack(L"http://x/ ", parts, error));
    CHECK(!url_crack(L"ftp://x/", parts, error));
    CHECK(!url_crack(L"", parts, error));
    CHECK(!url_crack(L"http:///nohost", parts, error));
}

TEST(url_redact_removes_secrets) {
    bool removed = false;
    CHECK_EQ(url_redact(L"http://user:pass@host:80/path?token=abc#frag", &removed),
             std::wstring(L"http://***@host:80/path"));
    CHECK(removed);
    CHECK_EQ(url_redact(L"http://host/path", &removed), std::wstring(L"http://host/path"));
    CHECK(!removed);
    CHECK_EQ(url_redact(L"not a url", &removed), std::wstring(L"<unsupported-url>"));
    CHECK(removed);
}

TEST(url_resolve_relative_and_dot_segments) {
    std::wstring out;
    std::wstring error;
    CHECK(url_resolve(L"http://h/a/b/c", L"d", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/a/b/d"));
    CHECK(url_resolve(L"http://h/a/b/c?x=1", L"../d?y=2", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/a/d?y=2"));
    CHECK(url_resolve(L"http://h/a/", L"/z", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/z"));
    CHECK(url_resolve(L"http://h/a", L"https://other/x", out, error));
    CHECK_EQ(out, std::wstring(L"https://other/x"));
    CHECK(url_resolve(L"http://h/a/b", L"?q=1", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/a/b?q=1"));

    // 中间出现 "://" 的相对引用不是绝对地址。
    CHECK(url_resolve(L"http://h/a/b", L"?next=https://example.com", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/a/b?next=https://example.com"));
    CHECK(url_resolve(L"http://h/a/b", L"/next?target=http://x", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/next?target=http://x"));
    CHECK(url_resolve(L"http://h/a/b", L"c/d:e", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/a/c/d:e"));

    // 点段合并：重复斜杠产生的空段会被 ".." 吃掉。
    CHECK(url_resolve(L"http://h/a//../b", L"", out, error) == false);  // 空引用被拒绝
    CHECK(url_resolve(L"http://h/a//x", L"../b", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/a/b"));
    CHECK(url_resolve(L"http://h/", L"..", out, error));
    CHECK_EQ(out, std::wstring(L"http://h/"));
}

// ---- 设置 ------------------------------------------------------------------

TEST(settings_roundtrip_preserves_other_lines) {
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\settings.ini";
    std::wstring error;

    // 先写一份带注释、其它栏目与未知键的文件。
    std::string const original =
        "; user settings\r\n[source]\r\nurl=http://old/snapshot\r\npoll_ms=1000\r\n"
        "[window]\r\nright=2560\r\nbottom=1392\r\nhidden=true\r\n[taskbar]\r\ncomponent=true\r\n";
    CHECK(write_file_bytes(path, original, error));

    SettingsFile settings(path);
    CHECK(settings.load(error));
    SourceSettings const source = settings.read_source();
    CHECK_EQ(source.url, std::wstring(L"http://old/snapshot"));
    CHECK_EQ(source.poll_ms, 1000LL);

    CHECK(settings.write_source_url(L"http://new/snapshot", nullptr, error));
    std::string written;
    bool exists = false;
    CHECK(read_file_bytes(path, written, exists, error));
    CHECK(exists);
    CHECK(written.find("url=http://new/snapshot") != std::string::npos);
    CHECK(written.find("right=2560") != std::string::npos);
    CHECK(written.find("bottom=1392") != std::string::npos);
    CHECK(written.find("component=true") != std::string::npos);
    CHECK(written.find("; user settings") != std::string::npos);
    CHECK(written.find("poll_ms=1000") != std::string::npos);
    CHECK(written.find("pid") == std::string::npos);  // PID 绝不落盘

    // 值按原样保存：地址里的查询串不会被改写。
    CHECK(settings.write_source_url(L"http://new/snapshot?token=a%20b", nullptr, error));
    CHECK(read_file_bytes(path, written, exists, error));
    CHECK(written.find("url=http://new/snapshot?token=a%20b") != std::string::npos);

    delete_file(path);
    ::RemoveDirectoryW(directory.c_str());
}

TEST(settings_missing_file_is_empty) {
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\settings.ini";
    std::wstring error;
    SettingsFile settings(path);
    CHECK(settings.load(error));
    CHECK(settings.read_source().url.empty());
    CHECK(settings.read_source().menu_url.empty());
    CHECK_EQ(settings.read_source().poll_ms, 0LL);
}

TEST(settings_menu_url_is_independent_from_source_url) {
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\settings.ini";
    std::wstring error;

    std::string const original =
        "[source]\r\nurl=http://snap/snapshot\r\npoll_ms=1000\r\n"
        "[menu]\r\nurl=http://menu/stream?token=a%20b\r\n"
        "[window]\r\nhidden=true\r\n";
    CHECK(write_file_bytes(path, original, error));

    SettingsFile settings(path);
    CHECK(settings.load(error));
    SourceSettings const source = settings.read_source();
    CHECK_EQ(source.url, std::wstring(L"http://snap/snapshot"));
    CHECK_EQ(source.menu_url, std::wstring(L"http://menu/stream?token=a%20b"));
    CHECK_EQ(source.poll_ms, 1000LL);

    // 按主进程的写入路径改 [menu] url：只动这一行，快照地址与其它栏目原样保留。
    SettingsFile candidate = settings;
    bool changed = false;
    CHECK(candidate.set(L"menu", L"url", L"http://other/menu", &changed, error));
    CHECK(changed);
    CHECK(candidate.save_as(path, error));
    std::string written;
    bool exists = false;
    CHECK(read_file_bytes(path, written, exists, error));
    CHECK(exists);
    CHECK(written.find("url=http://other/menu") != std::string::npos);
    CHECK(written.find("url=http://snap/snapshot") != std::string::npos);
    CHECK(written.find("poll_ms=1000") != std::string::npos);
    CHECK(written.find("hidden=true") != std::string::npos);

    SettingsFile reloaded(path);
    CHECK(reloaded.load(error));
    CHECK_EQ(reloaded.read_source().url, std::wstring(L"http://snap/snapshot"));
    CHECK_EQ(reloaded.read_source().menu_url, std::wstring(L"http://other/menu"));

    // 显式写空 = 清空菜单源（键保留为空值），快照地址不受影响。
    CHECK(reloaded.set(L"menu", L"url", L"", &changed, error));
    CHECK(changed);
    CHECK(reloaded.save_as(path, error));
    SettingsFile cleared(path);
    CHECK(cleared.load(error));
    CHECK(cleared.read_source().menu_url.empty());
    CHECK_EQ(cleared.read_source().url, std::wstring(L"http://snap/snapshot"));

    delete_file(path);
    ::RemoveDirectoryW(directory.c_str());
}

// ---- 打开日志 --------------------------------------------------------------

namespace {

std::vector<std::wstring> g_shell_open_files;
std::vector<std::wstring> g_shell_open_parameters;
std::vector<INT_PTR> g_shell_open_answers;

INT_PTR shell_open_stub(std::wstring const& file, std::wstring const& parameters) {
    g_shell_open_files.push_back(file);
    g_shell_open_parameters.push_back(parameters);
    INT_PTR const value = g_shell_open_answers.empty() ? 42 : g_shell_open_answers.front();
    if (!g_shell_open_answers.empty()) {
        g_shell_open_answers.erase(g_shell_open_answers.begin());
    }
    return value;
}

void reset_shell_open_stub(std::vector<INT_PTR> answers) {
    g_shell_open_files.clear();
    g_shell_open_parameters.clear();
    g_shell_open_answers = std::move(answers);
}

}  // namespace

TEST(open_log_prefers_default_program) {
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\deskfeed.log";
    std::wstring error;
    CHECK(write_file_bytes(path, "line\n", error));

    reset_shell_open_stub({42});
    ShellOpenOutcome const outcome = open_log_with_fallback(path, &shell_open_stub);
    CHECK(outcome.step == ShellOpenOutcome::Step::default_app);
    CHECK(outcome.file_existed);
    CHECK_EQ(outcome.default_attempt.result, static_cast<INT_PTR>(42));
    CHECK_EQ(g_shell_open_files.size(), static_cast<std::size_t>(1));
    CHECK_EQ(g_shell_open_files.front(), path);
    CHECK(g_shell_open_parameters.front().empty());
    CHECK(!outcome.notepad_attempt.attempted);
    CHECK(!outcome.directory_attempt.attempted);

    delete_file(path);
    ::RemoveDirectoryW(directory.c_str());
}

TEST(open_log_falls_back_to_notepad_when_default_handler_is_broken) {
    // 真实的坑：`.log` 的关联程序可能已经被删掉，ShellExecute 只回一个错误码。
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\deskfeed.log";
    std::wstring error;
    CHECK(write_file_bytes(path, "line\n", error));

    reset_shell_open_stub({5, 42});
    ShellOpenOutcome const outcome = open_log_with_fallback(path, &shell_open_stub);
    CHECK(outcome.step == ShellOpenOutcome::Step::notepad);
    CHECK_EQ(g_shell_open_files.size(), static_cast<std::size_t>(2));
    CHECK(g_shell_open_files[1].find(L"notepad.exe") != std::wstring::npos);
    CHECK_EQ(g_shell_open_parameters[1], L"\"" + path + L"\"");
    CHECK_EQ(outcome.default_attempt.result, static_cast<INT_PTR>(5));
    CHECK(!outcome.directory_attempt.attempted);

    delete_file(path);
    ::RemoveDirectoryW(directory.c_str());
}

TEST(open_log_opens_directory_when_no_program_can_open_it) {
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\deskfeed.log";
    std::wstring error;
    CHECK(write_file_bytes(path, "line\n", error));

    reset_shell_open_stub({5, 5, 42});
    ShellOpenOutcome const outcome = open_log_with_fallback(path, &shell_open_stub);
    CHECK(outcome.step == ShellOpenOutcome::Step::directory);
    CHECK_EQ(g_shell_open_files.size(), static_cast<std::size_t>(3));
    CHECK_EQ(g_shell_open_files[2], directory);
    CHECK(g_shell_open_parameters[2].empty());
    CHECK_EQ(outcome.directory_attempt.result, static_cast<INT_PTR>(42));

    delete_file(path);
    ::RemoveDirectoryW(directory.c_str());
}

TEST(open_log_skips_programs_when_log_does_not_exist) {
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\deskfeed.log";

    // 日志还没建立：按既定口径直接打开所在目录，不去试默认程序与记事本。
    reset_shell_open_stub({42});
    ShellOpenOutcome const outcome = open_log_with_fallback(path, &shell_open_stub);
    CHECK(!outcome.file_existed);
    CHECK(outcome.step == ShellOpenOutcome::Step::directory);
    CHECK_EQ(g_shell_open_files.size(), static_cast<std::size_t>(1));
    CHECK_EQ(g_shell_open_files.front(), directory);
    CHECK(!outcome.default_attempt.attempted);
    CHECK(!outcome.notepad_attempt.attempted);
}

TEST(open_log_reports_failure_when_nothing_opens) {
    std::wstring const directory = temp_directory();
    std::wstring const path = directory + L"\\deskfeed.log";
    std::wstring error;
    CHECK(write_file_bytes(path, "line\n", error));

    reset_shell_open_stub({5, 5, 5});
    ShellOpenOutcome const outcome = open_log_with_fallback(path, &shell_open_stub);
    CHECK(outcome.step == ShellOpenOutcome::Step::none);
    CHECK_EQ(outcome.default_attempt.result, static_cast<INT_PTR>(5));
    CHECK_EQ(outcome.notepad_attempt.result, static_cast<INT_PTR>(5));
    CHECK_EQ(outcome.directory_attempt.result, static_cast<INT_PTR>(5));

    delete_file(path);
    ::RemoveDirectoryW(directory.c_str());
}

// ---- 进程绑定 --------------------------------------------------------------

TEST(binding_rejects_exited_process) {
    // 起一个立刻退出的进程，等它结束后再准备绑定：必须被拒绝。
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    std::wstring const command = L"cmd.exe /c exit 0";
    CHECK(::CreateProcessW(nullptr, const_cast<wchar_t*>(command.c_str()), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE);
    ::WaitForSingleObject(process.hProcess, 10000);

    ProcessBinding::Prepared prepared;
    std::string error;
    CHECK(!ProcessBinding::prepare(process.hProcess, process.dwProcessId, 1, nullptr, 0, prepared,
                                   error));
    ::CloseHandle(process.hProcess);
    ::CloseHandle(process.hThread);
}

TEST(binding_commit_and_generations) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    std::wstring const command = L"cmd.exe /c ping -n 6 127.0.0.1 > nul";
    CHECK(::CreateProcessW(nullptr, const_cast<wchar_t*>(command.c_str()), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE);

    ProcessBinding binding;
    ProcessBinding::Prepared prepared;
    std::string error;
    CHECK(ProcessBinding::prepare(process.hProcess, process.dwProcessId, 7, nullptr, 0, prepared,
                                  error));
    binding.commit(prepared);
    CHECK(binding.active());
    CHECK_EQ(binding.pid(), process.dwProcessId);
    CHECK_EQ(binding.generation(), static_cast<std::uint64_t>(7));
    CHECK(!binding.signaled());  // 进程还在跑

    // 绑定期内句柄归 binding 所有，用完之后才 clear；不要先 clear 再拿这个句柄值去用，
    // 那是在用一个已经被关掉的句柄。
    ::TerminateProcess(process.hProcess, 0);
    ::WaitForSingleObject(process.hProcess, 5000);
    CHECK(binding.signaled());
    binding.clear();
    CHECK(!binding.active());
    ::CloseHandle(process.hThread);
}

TEST(binding_signaled_reflects_the_actual_bound_handle) {
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    std::wstring const command = L"cmd.exe /c ping -n 8 127.0.0.1 > nul";
    CHECK(::CreateProcessW(nullptr, const_cast<wchar_t*>(command.c_str()), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE);

    ProcessBinding binding;
    CHECK(!binding.signaled());  // 没有绑定时永远是 false

    ProcessBinding::Prepared prepared;
    std::string error;
    CHECK(ProcessBinding::prepare(process.hProcess, process.dwProcessId, 31, nullptr, 0, prepared,
                                  error));
    binding.commit(prepared);
    CHECK(binding.active());
    CHECK(!binding.signaled());

    ::TerminateProcess(process.hProcess, 0);
    ::WaitForSingleObject(process.hProcess, 5000);
    CHECK(binding.signaled());
    binding.clear();
    ::CloseHandle(process.hThread);
}

namespace {

LRESULT CALLBACK count_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    return ::DefWindowProcW(window, message, wparam, lparam);
}

// 一个只用来收消息的隐藏窗口（消息专用窗口，不出现在屏幕上）。
HWND create_message_window() {
    static bool registered = false;
    wchar_t const* const class_name = L"DeskFeedTestMessageWindow";
    if (!registered) {
        WNDCLASSEXW description{};
        description.cbSize = sizeof(description);
        description.lpfnWndProc = &count_window_proc;
        description.hInstance = ::GetModuleHandleW(nullptr);
        description.lpszClassName = class_name;
        if (::RegisterClassExW(&description) == 0 &&
            ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return nullptr;
        }
        registered = true;
    }
    return ::CreateWindowExW(0, class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                             ::GetModuleHandleW(nullptr), nullptr);
}

// 在窗口的消息队列里找一条指定消息，最多等 wait_ms 毫秒。
bool take_posted_message(HWND window, UINT wanted, WPARAM& wparam, unsigned wait_ms) {
    long long const deadline = tick_ms() + wait_ms;
    for (;;) {
        MSG message{};
        while (::PeekMessageW(&message, window, 0, 0, PM_REMOVE)) {
            if (message.message == wanted) {
                wparam = message.wParam;
                return true;
            }
        }
        if (tick_ms() >= deadline) {
            return false;
        }
        ::Sleep(10);
    }
}

}  // namespace

TEST(binding_failed_attempt_cannot_quit_a_later_binding) {
    // 复现“失败的绑定尝试留下迟到的退出消息”这条竞态：
    //   prepare(代次 21) 会立刻起等待者，进程一退出就把代次 21 投递到消息队列；
    //   随后落盘失败 → discard（收不回已经排队的窗口消息）；
    //   再有一次成功的绑定（代次 22，绑定一个**还在跑**的进程）。
    // 判定条件必须同时看代次与“当前绑定的句柄是否真的触发”，否则代次 21 的旧消息会把
    // 新实例退掉。这里把主进程的判断条件原样编码进用例。
    HWND const window = create_message_window();
    CHECK(window != nullptr);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);

    // A：立刻退出，代次 21 的等待者会投递一条消息。
    PROCESS_INFORMATION a{};
    std::wstring const command_a = L"cmd.exe /c exit 0";
    CHECK(::CreateProcessW(nullptr, const_cast<wchar_t*>(command_a.c_str()), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &a) != FALSE);
    ProcessBinding::Prepared stale;
    std::string error;
    CHECK(ProcessBinding::prepare(a.hProcess, a.dwProcessId, 21, window, WM_APP + 9, stale, error));
    ::WaitForSingleObject(a.hProcess, 5000);
    WPARAM stale_token = 0;
    CHECK(take_posted_message(window, WM_APP + 9, stale_token, 3000));
    CHECK_EQ(stale_token, static_cast<WPARAM>(21));
    ProcessBinding::discard(stale);  // 模拟落盘失败：不提交
    ::CloseHandle(a.hThread);

    // B：还在跑，用代次 22 成功绑定。
    PROCESS_INFORMATION b{};
    std::wstring const command_b = L"cmd.exe /c ping -n 8 127.0.0.1 > nul";
    CHECK(::CreateProcessW(nullptr, const_cast<wchar_t*>(command_b.c_str()), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &b) != FALSE);
    ProcessBinding binding;
    ProcessBinding::Prepared live;
    CHECK(ProcessBinding::prepare(b.hProcess, b.dwProcessId, 22, window, WM_APP + 9, live, error));
    binding.commit(live);

    // 代次不复用：新绑定拿到的是另一个值。
    CHECK_EQ(binding.generation(), static_cast<std::uint64_t>(22));
    CHECK(stale_token != static_cast<WPARAM>(binding.generation()));

    // 主进程的判断条件：代次不符，或者当前绑定的进程还活着 —— 两条都成立，旧消息必须被忽略。
    bool const stale_would_quit =
        stale_token == static_cast<WPARAM>(binding.generation()) && binding.signaled();
    CHECK(!stale_would_quit);
    CHECK(!binding.signaled());

    ::TerminateProcess(b.hProcess, 0);
    ::WaitForSingleObject(b.hProcess, 5000);
    CHECK(binding.signaled());
    binding.clear();
    ::CloseHandle(b.hThread);
    ::DestroyWindow(window);
}

// ---- 显示帧与显示邮箱（Phase 2 的 seam）-------------------------------------

namespace {

void put_u32_le(std::vector<unsigned char>& out, std::uint32_t value) {
    out.push_back(static_cast<unsigned char>(value & 0xFFu));
    out.push_back(static_cast<unsigned char>((value >> 8) & 0xFFu));
    out.push_back(static_cast<unsigned char>((value >> 16) & 0xFFu));
    out.push_back(static_cast<unsigned char>((value >> 24) & 0xFFu));
}

Frame sample_frame() {
    Frame frame;
    frame.kind = ViewKind::Content;
    frame.alarm = true;
    frame.failure = FailureKind::Timeout;
    frame.reason = "超过 8000 ms 整次取数预算";
    FrameItem first;
    first.id = "cpu";
    first.label = "CPU";
    first.value = "54℃";
    first.state = ItemState::Warn;
    first.detail = "第一行\n第二行";
    frame.items.push_back(first);
    FrameItem second;
    second.id = "disk";
    second.label = "磁盘";
    second.value = "剩余 68%";
    second.state = ItemState::Error;
    frame.items.push_back(second);
    return frame;
}

}  // namespace

TEST(taskbar_screen_list_parse_and_format) {
    bool malformed = true;
    std::vector<std::wstring> ids =
        parse_taskbar_screen_list(L"  \\\\?\\DISPLAY#A#1  ;\\\\?\\DISPLAY#B#2; ;", &malformed);
    CHECK(!malformed);
    CHECK_EQ(ids.size(), static_cast<std::size_t>(2));
    CHECK_EQ(ids[0], std::wstring(L"\\\\?\\DISPLAY#A#1"));
    CHECK_EQ(ids[1], std::wstring(L"\\\\?\\DISPLAY#B#2"));

    // 大小写不敏感去重，保留第一次出现的那一份。
    ids = parse_taskbar_screen_list(L"\\\\?\\DISPLAY#A#1;\\\\?\\DISPLAY#a#1");
    CHECK_EQ(ids.size(), static_cast<std::size_t>(1));
    CHECK_EQ(ids[0], std::wstring(L"\\\\?\\DISPLAY#A#1"));

    // 空文本 = 显式空表（不在任何任务栏显示），不是写坏。
    malformed = true;
    ids = parse_taskbar_screen_list(L"   ", &malformed);
    CHECK(ids.empty());
    CHECK(!malformed);

    // 非法段被丢弃并标 malformed；合法的照常保留。
    malformed = false;
    ids = parse_taskbar_screen_list(L"good;bad\nvalue;another", &malformed);
    CHECK(malformed);
    CHECK_EQ(ids.size(), static_cast<std::size_t>(2));

    std::wstring text;
    CHECK(format_taskbar_screen_list({L"a", L"b"}, text));
    CHECK_EQ(text, std::wstring(L"a;b"));
    CHECK(format_taskbar_screen_list({}, text));
    CHECK(text.empty());
    CHECK(!format_taskbar_screen_list({L"a", L"A"}, text));  // 大小写重复
    CHECK(!format_taskbar_screen_list({L"a;b"}, text));     // 分隔符
    CHECK(!format_taskbar_screen_list({std::wstring(kMaxTaskbarScreenIdChars + 1, L'x')}, text));

    CHECK(taskbar_screen_id_valid(L"\\\\?\\DISPLAY#A#1"));
    CHECK(!taskbar_screen_id_valid(L""));
    CHECK(!taskbar_screen_id_valid(L"a;b"));
    CHECK(!taskbar_screen_id_valid(L"a\nb"));
}

TEST(taskbar_screen_selection_defaults_and_degradation) {
    // 没有配置：只在主屏显示（向后兼容）。
    TaskbarScreenSelection selected = select_taskbar_screens(
        TaskbarScreenSelectionInput{false, {}, L"primary", {L"primary", L"secondary"}});
    CHECK_EQ(selected.selected.size(), static_cast<std::size_t>(1));
    CHECK_EQ(selected.selected[0], std::wstring(L"primary"));
    CHECK(!selected.degraded);
    CHECK(selected.requested_any);

    // 明确配置为空：不在任何任务栏显示；配置本身没有要求，所以绝不退化到主屏。
    selected = select_taskbar_screens(
        TaskbarScreenSelectionInput{true, {}, L"primary", {L"primary", L"secondary"}});
    CHECK(selected.selected.empty());
    CHECK(!selected.degraded);
    CHECK(!selected.requested_any);

    // 只配置了一块已经不可用的副屏：退化到主屏，配置本身仍非空。
    selected = select_taskbar_screens(
        TaskbarScreenSelectionInput{true, {L"gone"}, L"primary", {L"primary"}});
    CHECK_EQ(selected.selected.size(), static_cast<std::size_t>(1));
    CHECK_EQ(selected.selected[0], std::wstring(L"primary"));
    CHECK(selected.degraded);
    CHECK(selected.requested_any);

    // 配置了多块，只有部分不可用：可用的那一块照常显示，不退化。
    selected = select_taskbar_screens(TaskbarScreenSelectionInput{
        true, {L"primary", L"gone"}, L"primary", {L"primary"}});
    CHECK_EQ(selected.selected.size(), static_cast<std::size_t>(1));
    CHECK_EQ(selected.selected[0], std::wstring(L"primary"));
    CHECK(!selected.degraded);

    // 配置了两块副屏，一块可用：只显示可用的那块，不把主屏加进来。
    selected = select_taskbar_screens(TaskbarScreenSelectionInput{
        true, {L"secondary-a", L"secondary-b"}, L"primary",
        {L"primary", L"secondary-a"}});
    CHECK_EQ(selected.selected.size(), static_cast<std::size_t>(1));
    CHECK_EQ(selected.selected[0], std::wstring(L"secondary-a"));
    CHECK(!selected.degraded);

    // 配置的主屏自己也不可用：没有可退化的目标，selected 为空。
    selected = select_taskbar_screens(
        TaskbarScreenSelectionInput{true, {L"gone"}, L"primary", {L"other"}});
    CHECK(selected.selected.empty());
    CHECK(!selected.degraded);

    // 多块可用时按 available 的顺序输出（物理顺序），不是配置顺序。
    selected = select_taskbar_screens(TaskbarScreenSelectionInput{
        true, {L"b", L"a"}, L"primary", {L"a", L"b", L"c"}});
    CHECK_EQ(selected.selected.size(), static_cast<std::size_t>(2));
    CHECK_EQ(selected.selected[0], std::wstring(L"a"));
    CHECK_EQ(selected.selected[1], std::wstring(L"b"));
    CHECK(!selected.degraded);
}

TEST(frame_roundtrip_preserves_every_field) {
    Frame frame = sample_frame();
    frame.screens_configured = true;
    frame.screens = {"\\\\?\\DISPLAY#AAA#1#{guid}", "\\\\?\\DISPLAY#BBB#2#{guid}"};
    std::vector<unsigned char> payload;
    CHECK(frame_encode(frame, payload));
    CHECK(payload.size() <= kFramePayloadCapacity);

    Frame decoded;
    CHECK(frame_decode(payload.data(), payload.size(), decoded));
    CHECK(decoded.kind == ViewKind::Content);
    CHECK(decoded.alarm);
    CHECK(decoded.failure == FailureKind::Timeout);
    CHECK_EQ(decoded.reason, frame.reason);
    CHECK(decoded.screens_configured);
    CHECK_EQ(decoded.screens.size(), static_cast<std::size_t>(2));
    CHECK_EQ(decoded.screens[0], frame.screens[0]);
    CHECK_EQ(decoded.screens[1], frame.screens[1]);
    CHECK_EQ(decoded.items.size(), static_cast<std::size_t>(2));
    CHECK_EQ(decoded.items[0].id, std::string("cpu"));
    CHECK_EQ(decoded.items[0].label, std::string("CPU"));
    CHECK_EQ(decoded.items[0].value, std::string("54℃"));
    CHECK(decoded.items[0].state == ItemState::Warn);
    CHECK_EQ(decoded.items[0].detail, std::string("第一行\n第二行"));
    CHECK_EQ(decoded.items[1].id, std::string("disk"));
    CHECK(decoded.items[1].state == ItemState::Error);
    CHECK_EQ(decoded.items[1].detail, std::string());
}

TEST(frame_decode_rejects_inconsistent_payloads) {
    Frame const frame = sample_frame();
    std::vector<unsigned char> payload;
    CHECK(frame_encode(frame, payload));

    Frame out;
    CHECK(!frame_decode(nullptr, 0, out));
    CHECK(!frame_decode(payload.data(), 0, out));
    CHECK(!frame_decode(payload.data(), payload.size() - 1, out));  // 截断

    std::vector<unsigned char> padded = payload;
    padded.push_back(0);
    CHECK(!frame_decode(padded.data(), padded.size(), out));  // 尾巴多出字节

    // 条目数谎报：头里写 65，实际没有内容。
    std::vector<unsigned char> lying;
    put_u32_le(lying, static_cast<std::uint32_t>(kMaxItems + 1));
    put_u32_le(lying, 1);
    put_u32_le(lying, 0);
    put_u32_le(lying, 0);
    put_u32_le(lying, 0);
    put_u32_le(lying, 0);
    put_u32_le(lying, 0);
    CHECK(!frame_decode(lying.data(), lying.size(), out));

    // 失败原因长度超过上限。
    std::vector<unsigned char> long_reason;
    put_u32_le(long_reason, 0);
    put_u32_le(long_reason, 1);
    put_u32_le(long_reason, 0);
    put_u32_le(long_reason, 0);
    put_u32_le(long_reason, static_cast<std::uint32_t>(kFrameMaxReasonBytes + 1));
    long_reason.push_back('x');
    CHECK(!frame_decode(long_reason.data(), long_reason.size(), out));

    // id 长度超过协议上限。
    std::vector<unsigned char> long_id;
    put_u32_le(long_id, 1);
    put_u32_le(long_id, 1);
    put_u32_le(long_id, 0);
    put_u32_le(long_id, 0);
    put_u32_le(long_id, 0);
    put_u32_le(long_id, 0);  // screens_configured
    put_u32_le(long_id, 0);  // screen_count
    put_u32_le(long_id, 0);  // v3: menu_count
    put_u32_le(long_id, static_cast<std::uint32_t>(kMaxIdBytes + 1));
    put_u32_le(long_id, 0);
    put_u32_le(long_id, 0);
    put_u32_le(long_id, 0);
    CHECK(!frame_decode(long_id.data(), long_id.size(), out));

    // 枚举越界。
    std::vector<unsigned char> bad_kind;
    put_u32_le(bad_kind, 0);
    put_u32_le(bad_kind, 99);
    put_u32_le(bad_kind, 0);
    put_u32_le(bad_kind, 0);
    put_u32_le(bad_kind, 0);
    put_u32_le(bad_kind, 0);
    put_u32_le(bad_kind, 0);
    CHECK(!frame_decode(bad_kind.data(), bad_kind.size(), out));

    // 屏幕配置：configured 只允许 0/1；未配置时不许夹带屏幕；数量与标识都要有界。
    std::vector<unsigned char> bad_screens;
    put_u32_le(bad_screens, 0);  // items
    put_u32_le(bad_screens, 1);  // kind
    put_u32_le(bad_screens, 0);  // alarm
    put_u32_le(bad_screens, 0);  // failure
    put_u32_le(bad_screens, 0);  // reason bytes
    put_u32_le(bad_screens, 2);  // configured: only 0/1
    put_u32_le(bad_screens, 0);
    CHECK(!frame_decode(bad_screens.data(), bad_screens.size(), out));

    bad_screens.clear();
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 1);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 0);  // configured=false
    put_u32_le(bad_screens, 1);  // but one screen
    put_u32_le(bad_screens, 0);
    CHECK(!frame_decode(bad_screens.data(), bad_screens.size(), out));

    bad_screens.clear();
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 1);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 1);
    put_u32_le(bad_screens, static_cast<std::uint32_t>(kMaxTaskbarScreens + 1));
    CHECK(!frame_decode(bad_screens.data(), bad_screens.size(), out));

    bad_screens.clear();
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 1);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 0);
    put_u32_le(bad_screens, 1);
    put_u32_le(bad_screens, 1);
    put_u32_le(bad_screens, 1);
    bad_screens.push_back(';');  // 配置分隔符不能出现在标识里
    CHECK(!frame_decode(bad_screens.data(), bad_screens.size(), out));

    // 空载荷是合法的一帧（waiting、没有条目）。
    std::vector<unsigned char> empty_frame;
    CHECK(frame_encode(Frame{}, empty_frame));
    CHECK(frame_decode(empty_frame.data(), empty_frame.size(), out));
    CHECK(out.kind == ViewKind::Waiting);
    CHECK(out.items.empty());
}

TEST(frame_roundtrip_preserves_menus) {
    Frame frame = sample_frame();
    Menu root;
    root.id = "sample-menu";
    root.label = "示例菜单";
    root.children.push_back(
        MenuNode{"sample-item-1", "选项一", "do-action-1", true, true, {}, true});
    root.children.push_back(MenuNode{"sample-item-2", "选项二（不可用）", "do-action-2", false,
                                     false, {}});
    MenuNode more;
    more.id = "sample-more";
    more.label = "更多";
    more.children.push_back(MenuNode{"sample-item-3", "选项三", "do-action-3", false, true, {}});
    root.children.push_back(more);
    frame.menus.push_back(root);

    std::vector<unsigned char> payload;
    CHECK(frame_encode(frame, payload));
    CHECK(payload.size() <= kFramePayloadCapacity);

    Frame decoded;
    CHECK(frame_decode(payload.data(), payload.size(), decoded));
    CHECK_EQ(decoded.menus.size(), static_cast<std::size_t>(1));
    Menu const& menu = decoded.menus[0];
    CHECK_EQ(menu.id, std::string("sample-menu"));
    CHECK_EQ(menu.label, std::string("示例菜单"));
    CHECK_EQ(menu.children.size(), static_cast<std::size_t>(3));
    CHECK_EQ(menu.children[0].id, std::string("sample-item-1"));
    CHECK_EQ(menu.children[0].command, std::string("do-action-1"));
    CHECK(menu.children[0].checked);
    CHECK(menu.children[0].enabled);
    CHECK(menu.children[0].keep_open);
    CHECK_EQ(menu.children[1].label, std::string("选项二（不可用）"));
    CHECK(!menu.children[1].checked);
    CHECK(!menu.children[1].enabled);
    CHECK(!menu.children[1].keep_open);
    CHECK_EQ(menu.children[1].command, std::string("do-action-2"));
    // 分组：没有指令、没有 √，子项照旧带回。
    CHECK_EQ(menu.children[2].label, std::string("更多"));
    CHECK_EQ(menu.children[2].command, std::string());
    CHECK(!menu.children[2].keep_open);
    CHECK_EQ(menu.children[2].children.size(), static_cast<std::size_t>(1));
    CHECK_EQ(menu.children[2].children[0].command, std::string("do-action-3"));
    // 读数与菜单互不影响。
    CHECK_EQ(decoded.items.size(), static_cast<std::size_t>(2));
}

TEST(frame_menu_limits_and_shape_rejections) {
    std::vector<unsigned char> payload;

    // 菜单根数超过协议上限。
    Frame too_many_menus;
    for (std::size_t index = 0; index <= kMaxMenus; ++index) {
        too_many_menus.menus.push_back(Menu{"m" + std::to_string(index), "M",
                                            {MenuNode{"n", "N", "cmd", false, true, {}}}});
    }
    CHECK(!frame_encode(too_many_menus, payload));

    // 节点总数（含菜单根）超过 128：4 × (1 根 + 32 叶) = 132。
    Frame too_many_nodes;
    for (std::size_t index = 0; index < kMaxMenus; ++index) {
        Menu menu{"m" + std::to_string(index), "M", {}};
        for (std::size_t child = 0; child < kMaxMenuChildren; ++child) {
            menu.children.push_back(MenuNode{"n" + std::to_string(child), "N", "cmd", false, true,
                                             {}});
        }
        too_many_nodes.menus.push_back(menu);
    }
    CHECK(!frame_encode(too_many_nodes, payload));

    // 层级超过 3：根之下第 4 层。
    Frame too_deep;
    MenuNode level4{"n4", "N4", "cmd", false, true, {}};
    MenuNode level3{"n3", "N3", "", false, true, {level4}};
    MenuNode level2{"n2", "N2", "", false, true, {level3}};
    MenuNode level1{"n1", "N1", "", false, true, {level2}};
    too_deep.menus.push_back(Menu{"m", "M", {level1}});
    CHECK(!frame_encode(too_deep, payload));

    // 形状：分组带 √、分组带指令、叶子带子项、两者都不带、菜单根没有子项，都不合法。
    Frame group_checked;
    group_checked.menus.push_back(
        Menu{"m", "M", {MenuNode{"g", "G", "", true, true, {MenuNode{"l", "L", "c", false, true, {}}}}}});
    CHECK(!frame_encode(group_checked, payload));

    Frame node_both;
    node_both.menus.push_back(
        Menu{"m", "M", {MenuNode{"n", "N", "cmd", false, true, {MenuNode{"l", "L", "c", false, true, {}}}}}});
    CHECK(!frame_encode(node_both, payload));

    Frame node_neither;
    node_neither.menus.push_back(Menu{"m", "M", {MenuNode{"n", "N", "", false, true, {}}}});
    CHECK(!frame_encode(node_neither, payload));

    Frame empty_root;
    empty_root.menus.push_back(Menu{"m", "M", {}});
    CHECK(!frame_encode(empty_root, payload));

    // 文本超限：指令、菜单根 label、节点 id。
    Frame long_command;
    long_command.menus.push_back(Menu{
        "m", "M", {MenuNode{"n", "N", std::string(kMaxCommandBytes + 1, 'c'), false, true, {}}}});
    CHECK(!frame_encode(long_command, payload));

    Frame long_label;
    long_label.menus.push_back(Menu{"m", std::string(kMaxLabelBytes + 1, 'L'),
                                    {MenuNode{"n", "N", "c", false, true, {}}}});
    CHECK(!frame_encode(long_label, payload));

    Frame long_id;
    long_id.menus.push_back(
        Menu{"m", "M", {MenuNode{std::string(kMaxIdBytes + 1, 'i'), "N", "c", false, true, {}}}});
    CHECK(!frame_encode(long_id, payload));

    // 解码侧：手工载荷也必须逐项拒绝。先铺一个“没有条目、没有屏幕”的合法前导。
    auto prefix = []() {
        std::vector<unsigned char> bytes;
        put_u32_le(bytes, 0);  // item_count
        put_u32_le(bytes, 1);  // kind = content
        put_u32_le(bytes, 0);  // alarm
        put_u32_le(bytes, 0);  // failure
        put_u32_le(bytes, 0);  // reason_bytes
        put_u32_le(bytes, 0);  // screens_configured
        put_u32_le(bytes, 0);  // screen_count
        return bytes;
    };
    // 菜单节与条目同一套约定：先写这一条的全部长度字段，再写文本。
    auto put_menu_header = [](std::vector<unsigned char>& bytes, std::string const& id,
                              std::string const& label, std::uint32_t child_count) {
        put_u32_le(bytes, static_cast<std::uint32_t>(id.size()));
        put_u32_le(bytes, static_cast<std::uint32_t>(label.size()));
        put_u32_le(bytes, child_count);
        bytes.insert(bytes.end(), id.begin(), id.end());
        bytes.insert(bytes.end(), label.begin(), label.end());
    };
    auto put_node = [](std::vector<unsigned char>& bytes, std::uint32_t flags,
                       std::string const& id, std::string const& label,
                       std::string const& command, std::uint32_t child_count) {
        put_u32_le(bytes, flags);
        put_u32_le(bytes, static_cast<std::uint32_t>(id.size()));
        put_u32_le(bytes, static_cast<std::uint32_t>(label.size()));
        put_u32_le(bytes, static_cast<std::uint32_t>(command.size()));
        put_u32_le(bytes, child_count);
        bytes.insert(bytes.end(), id.begin(), id.end());
        bytes.insert(bytes.end(), label.begin(), label.end());
        bytes.insert(bytes.end(), command.begin(), command.end());
    };
    Frame out;

    // 菜单根数越界。
    std::vector<unsigned char> bad = prefix();
    put_u32_le(bad, static_cast<std::uint32_t>(kMaxMenus) + 1);
    CHECK(!frame_decode(bad.data(), bad.size(), out));

    // 菜单根没有子项。
    bad = prefix();
    put_u32_le(bad, 1);  // menu_count
    put_menu_header(bad, "m", "M", 0);
    CHECK(!frame_decode(bad.data(), bad.size(), out));

    // 节点 flags 只有 bit0/bit1/bit2（√、置灰、keepOpen）。
    bad = prefix();
    put_u32_le(bad, 1);  // menu_count
    put_menu_header(bad, "m", "M", 1);
    put_node(bad, 8, "n", "N", "cmd", 0);
    CHECK(!frame_decode(bad.data(), bad.size(), out));

    // 分组不能带 keepOpen（bit2）。
    bad = prefix();
    put_u32_le(bad, 1);  // menu_count
    put_menu_header(bad, "m", "M", 1);
    put_node(bad, 6, "g", "G", "", 1);
    put_node(bad, 2, "n", "N", "cmd", 0);
    CHECK(!frame_decode(bad.data(), bad.size(), out));

    // 同一个节点既带指令又带子项。
    bad = prefix();
    put_u32_le(bad, 1);
    put_menu_header(bad, "m", "M", 1);
    put_node(bad, 2, "n", "N", "cmd", 1);
    CHECK(!frame_decode(bad.data(), bad.size(), out));

    // 节点总数越界：4 棵 × (1 根 + 32 叶) = 132 个节点。
    bad = prefix();
    put_u32_le(bad, static_cast<std::uint32_t>(kMaxMenus));
    for (std::size_t menu = 0; menu < kMaxMenus; ++menu) {
        put_menu_header(bad, "m" + std::to_string(menu), "M", kMaxMenuChildren);
        for (std::size_t child = 0; child < kMaxMenuChildren; ++child) {
            put_node(bad, 2, "n", "N", "cmd", 0);
        }
    }
    CHECK(!frame_decode(bad.data(), bad.size(), out));
    // 正好 128 个节点（4 根 + 32+32+32+28 叶）就是合法的：拒绝来自节点预算，不是别的。
    bad = prefix();
    put_u32_le(bad, static_cast<std::uint32_t>(kMaxMenus));
    std::size_t const last_children = kMaxMenuNodes - kMaxMenus - (kMaxMenus - 1) * kMaxMenuChildren;
    for (std::size_t menu = 0; menu < kMaxMenus; ++menu) {
        std::size_t const children =
            menu + 1 == kMaxMenus ? last_children : kMaxMenuChildren;
        put_menu_header(bad, "m" + std::to_string(menu), "M",
                        static_cast<std::uint32_t>(children));
        for (std::size_t child = 0; child < children; ++child) {
            put_node(bad, 2, "n", "N", "cmd", 0);
        }
    }
    CHECK(frame_decode(bad.data(), bad.size(), out));
    CHECK_EQ(out.menus.size(), kMaxMenus);
}

TEST(frame_accepts_old_v3_menu_frame_and_new_keep_open_flag) {
    auto prefix = []() {
        std::vector<unsigned char> bytes;
        put_u32_le(bytes, 0);  // item_count
        put_u32_le(bytes, 1);  // kind = content
        put_u32_le(bytes, 0);  // alarm
        put_u32_le(bytes, 0);  // failure
        put_u32_le(bytes, 0);  // reason_bytes
        put_u32_le(bytes, 0);  // screens_configured
        put_u32_le(bytes, 0);  // screen_count
        return bytes;
    };
    auto put_menu_header = [](std::vector<unsigned char>& bytes, std::string const& id,
                              std::string const& label, std::uint32_t child_count) {
        put_u32_le(bytes, static_cast<std::uint32_t>(id.size()));
        put_u32_le(bytes, static_cast<std::uint32_t>(label.size()));
        put_u32_le(bytes, child_count);
        bytes.insert(bytes.end(), id.begin(), id.end());
        bytes.insert(bytes.end(), label.begin(), label.end());
    };
    auto put_node = [](std::vector<unsigned char>& bytes, std::uint32_t flags,
                       std::string const& id, std::string const& label,
                       std::string const& command, std::uint32_t child_count) {
        put_u32_le(bytes, flags);
        put_u32_le(bytes, static_cast<std::uint32_t>(id.size()));
        put_u32_le(bytes, static_cast<std::uint32_t>(label.size()));
        put_u32_le(bytes, static_cast<std::uint32_t>(command.size()));
        put_u32_le(bytes, child_count);
        bytes.insert(bytes.end(), id.begin(), id.end());
        bytes.insert(bytes.end(), label.begin(), label.end());
        bytes.insert(bytes.end(), command.begin(), command.end());
    };

    // 旧 v3 帧只有 bit0/bit1：新读端必须照收，缺省 keepOpen=false。
    std::vector<unsigned char> legacy = prefix();
    put_u32_le(legacy, 1);  // menu_count
    put_menu_header(legacy, "m", "M", 2);
    put_node(legacy, 3, "old-checked", "Old", "cmd-1", 0);
    put_node(legacy, 2, "old-plain", "Old 2", "cmd-2", 0);
    Frame out;
    CHECK(frame_decode(legacy.data(), legacy.size(), out));
    CHECK_EQ(out.menus.size(), static_cast<std::size_t>(1));
    CHECK_EQ(out.menus[0].children.size(), static_cast<std::size_t>(2));
    CHECK(out.menus[0].children[0].checked);
    CHECK(out.menus[0].children[0].enabled);
    CHECK(!out.menus[0].children[0].keep_open);
    CHECK(!out.menus[0].children[1].checked);
    CHECK(!out.menus[0].children[1].keep_open);

    // 新帧用 bit2 携带 keepOpen：叶子可带，解码后原样回来。
    std::vector<unsigned char> current = prefix();
    put_u32_le(current, 1);
    put_menu_header(current, "m", "M", 1);
    put_node(current, 6, "new-leaf", "New", "cmd-3", 0);
    CHECK(frame_decode(current.data(), current.size(), out));
    CHECK(out.menus[0].children[0].enabled);
    CHECK(out.menus[0].children[0].keep_open);
}

TEST(display_mailbox_reports_missing_and_foreign_producers) {
    DisplayFrameConsumer consumer;
    std::string error;
    CHECK(!consumer.attach(L"mbox-missing", error));
    CHECK(!error.empty());
    CHECK(!consumer.attached());
    CHECK(consumer.ready_event() == nullptr);
}

TEST(display_mailbox_roundtrip_generations_and_close) {
    DisplayFrameProducer producer;
    UserSecurity security;
    security.build();
    std::string error;
    CHECK(producer.create(L"mbox-roundtrip", &security, error));
    CHECK(producer.created());

    DisplayFrameConsumer consumer;
    CHECK(consumer.attach(L"mbox-roundtrip", error));
    CHECK(consumer.attached());
    CHECK(consumer.producer_running());  // 生产者就是本进程
    CHECK(consumer.ready_event() != nullptr);

    Frame const frame = sample_frame();
    CHECK(producer.publish(frame, 1234));
    CHECK(::WaitForSingleObject(consumer.ready_event(), 0) == WAIT_OBJECT_0);  // 通知到了

    Frame read;
    CHECK(consumer.read(read));
    CHECK_EQ(read.generation, static_cast<std::uint64_t>(1));
    CHECK_EQ(read.produced_at_ms, static_cast<std::uint64_t>(1234));
    CHECK(!read.closed);
    CHECK(read.kind == ViewKind::Content);
    CHECK_EQ(read.items.size(), static_cast<std::size_t>(2));
    CHECK_EQ(read.items[0].value, std::string("54℃"));

    // 覆盖语义：只保留最新一帧。
    Frame smaller;
    smaller.kind = ViewKind::Content;
    FrameItem only;
    only.id = "one";
    only.label = "L";
    only.value = "V";
    smaller.items.push_back(only);
    CHECK(producer.publish(smaller, 5678));
    CHECK(consumer.read(read));
    CHECK_EQ(read.generation, static_cast<std::uint64_t>(2));
    CHECK_EQ(read.produced_at_ms, static_cast<std::uint64_t>(5678));
    CHECK_EQ(read.items.size(), static_cast<std::size_t>(1));
    CHECK_EQ(read.items[0].id, std::string("one"));

    // 正常收尾：保留内容并置 closed。
    CHECK(producer.publish_closed(9999));
    CHECK(consumer.read(read));
    CHECK_EQ(read.generation, static_cast<std::uint64_t>(3));
    CHECK(read.closed);
    CHECK_EQ(read.items.size(), static_cast<std::size_t>(1));

    consumer.detach();
    CHECK(!consumer.attached());
    producer.close();
    CHECK(!producer.created());
}

TEST(display_mailbox_concurrent_publish_never_yields_a_torn_frame) {
    // 写端连续发布、读端同时读：读到的每一帧都必须是自洽的完整帧（序号 + 长度 + 校验和）。
    // detail 的长度与 value 的数值必须与同一条 item 一起变化，撕裂会立刻被这个断言抓住。
    DisplayFrameProducer producer;
    std::string error;
    CHECK(producer.create(L"mbox-concurrent", nullptr, error));
    DisplayFrameConsumer consumer;
    CHECK(consumer.attach(L"mbox-concurrent", error));

    constexpr int kPublishes = 200;
    std::atomic<bool> writer_done{false};
    std::thread writer([&] {
        for (int index = 1; index <= kPublishes; ++index) {
            Frame frame;
            frame.kind = ViewKind::Content;
            FrameItem item;
            item.id = "n";
            item.label = "N";
            item.value = std::to_string(index);
            item.detail = std::string(static_cast<std::size_t>(index % 64) + 1, 'x');
            frame.items.push_back(item);
            producer.publish(frame, index);
        }
        writer_done.store(true);
    });

    int reads = 0;
    int empty_reads = 0;
    while (!writer_done.load() || reads < 40) {
        Frame frame;
        if (consumer.read(frame)) {
            ++reads;
            if (frame.items.empty()) {
                ++empty_reads;
                continue;
            }
            CHECK_EQ(frame.items.size(), static_cast<std::size_t>(1));
            CHECK_EQ(frame.items[0].id, std::string("n"));
            // value 是十进制数，detail 的长度是 value%64+1：两者必须来自同一帧。
            int const value = std::atoi(frame.items[0].value.c_str());
            CHECK(value >= 1 && value <= kPublishes);
            CHECK_EQ(frame.items[0].detail.size(),
                     static_cast<std::size_t>(value % 64) + 1);
        }
        if (reads > 20000) {
            break;
        }
    }
    writer.join();
    CHECK(reads > 0);
    consumer.detach();
    producer.close();
}

// ---- 显示邮箱：attach 之后的帧头篡改 / 生产者退出 / 身份被换 -----------------
//
// 这三条补的都是“只在 attach 时校验一次”留下的空洞：attach 通过之后，同一块 section 仍可能被
// 改写（旧生产者没退干净，或者同名 section 被新生产者重新建起来）。三条都必须在**读**这一侧挡住，
// 而不是靠 attach 时的历史结论。

namespace {

// 按名字把同一块 section 映射成可写，用来在本进程里伪造“帧头被改过”。
class RawMailboxView {
public:
    ~RawMailboxView() { close(); }

    bool open(std::wstring const& scope, std::string& error) {
        close();
        std::wstring const name = display_frame_map_name(scope);
        mapping_ = ::OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
        if (mapping_ == nullptr) {
            error = "打不开显示邮箱共享内存";
            return false;
        }
        view_ =
            ::MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kFrameSharedBytes);
        if (view_ == nullptr) {
            close();
            error = "映射不了显示邮箱";
            return false;
        }
        return true;
    }

    FrameSharedHeader* header() const { return reinterpret_cast<FrameSharedHeader*>(view_); }

    void close() {
        if (view_ != nullptr) {
            ::UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (mapping_ != nullptr) {
            ::CloseHandle(mapping_);
            mapping_ = nullptr;
        }
    }

private:
    HANDLE mapping_ = nullptr;
    void* view_ = nullptr;
};

// 本用例程序自己的路径：子模式用它再起一个真正的“别的生产者进程”。
std::wstring test_executable_path() {
    wchar_t buffer[4096];
    DWORD const size = ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return std::wstring(buffer, size);
}

// 用本程序自己的 `--mailbox-owner` 子模式起一个独立生产者进程。
// “生产者退出”与“身份被换”必须是真的跨进程，同一个进程里造不出来。
class ChildProducer {
public:
    ~ChildProducer() { stop(); }

    bool start(std::wstring const& scope, unsigned hold_ms, std::string& error) {
        stop();
        std::wstring const exe = test_executable_path();
        std::wstring const command = L"\"" + exe + L"\" --mailbox-owner " + scope +
                                     L" --hold-ms " + std::to_wstring(hold_ms);
        std::vector<wchar_t> mutable_command(command.begin(), command.end());
        mutable_command.push_back(L'\0');

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (::CreateProcessW(exe.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info) == FALSE) {
            error = "起不了子生产者进程";
            return false;
        }
        ::CloseHandle(info.hThread);
        process_ = info.hProcess;
        return true;
    }

    bool wait(unsigned timeout_ms) {
        if (process_ == nullptr) {
            return true;
        }
        return ::WaitForSingleObject(process_, timeout_ms) == WAIT_OBJECT_0;
    }

    // 模拟崩溃：不发任何收尾信号，直接结束。
    void kill() {
        if (process_ != nullptr) {
            ::TerminateProcess(process_, 1);
            ::WaitForSingleObject(process_, 5000);
        }
    }

    void stop() {
        if (process_ != nullptr) {
            ::TerminateProcess(process_, 0);
            ::WaitForSingleObject(process_, 5000);
            ::CloseHandle(process_);
            process_ = nullptr;
        }
    }

private:
    HANDLE process_ = nullptr;
};

// 子模式本体：建邮箱、发一帧、按住不放。崩溃由父进程直接结束本进程来模拟。
int mailbox_owner_child(std::wstring const& scope, unsigned hold_ms) {
    DisplayFrameProducer producer;
    std::string error;
    if (!producer.create(scope, nullptr, error)) {
        return 3;
    }
    if (!producer.publish(sample_frame(), 111)) {
        return 4;
    }
    ::Sleep(hold_ms);
    return 0;
}

// 生产者进程刚起来时帧头可能还没写完，attach 允许重试。
bool attach_with_retry(DisplayFrameConsumer& consumer, std::wstring const& scope, int tries) {
    std::string error;
    for (int attempt = 0; attempt < tries; ++attempt) {
        if (consumer.attach(scope, error)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

}  // namespace

TEST(display_mailbox_rejects_malformed_header_after_attach) {
    // attach 之后把帧头逐项改坏，每一次 read() 都必须拒绝；改回来之后必须重新读到。
    // 依据是“版本与一致性在**每次读**上成立”，不是只在 attach 上成立。
    DisplayFrameProducer producer;
    std::string error;
    CHECK(producer.create(L"mbox-tamper", nullptr, error));
    CHECK(producer.publish(sample_frame(), 4321));

    DisplayFrameConsumer consumer;
    CHECK(consumer.attach(L"mbox-tamper", error));

    Frame read;
    CHECK(consumer.read(read));  // 基线：未篡改时读得到
    CHECK_EQ(read.items.size(), static_cast<std::size_t>(2));

    RawMailboxView raw;
    CHECK(raw.open(L"mbox-tamper", error));
    FrameSharedHeader* const header = raw.header();
    CHECK(header != nullptr);

    std::uint32_t const item_count = header->item_count;
    std::uint32_t const kind = header->kind;
    std::uint32_t const alarm = header->alarm;
    std::uint32_t const failure = header->failure;
    std::uint32_t const flags = header->flags;

    auto expect_rejected = [&](char const* what) {
        Frame out;
        if (consumer.read(out)) {
            ::testing::report_failure(std::string("篡改帧头后仍被接受：") + what);
        }
    };

    header->version = 99;
    expect_rejected("version");
    header->version = kFrameVersion;
    header->magic = 0;
    expect_rejected("magic");
    header->magic = kFrameMagic;
    header->header_bytes = 8;
    expect_rejected("header_bytes");
    header->header_bytes = static_cast<std::uint32_t>(sizeof(FrameSharedHeader));
    header->capacity = 12345;
    expect_rejected("capacity");
    header->capacity = static_cast<std::uint32_t>(kFrameSharedBytes);
    header->payload_capacity = 1;
    expect_rejected("payload_capacity");
    header->payload_capacity = static_cast<std::uint32_t>(kFramePayloadCapacity);
    header->flags = flags | 0x8000u;
    expect_rejected("未知 flag 位");
    header->flags = flags;
    // 下面四条是**重复元数据**：数值都留在各自合法范围内，所以只有“与帧体一致”这一条能挡住它。
    header->item_count = item_count + 1;
    expect_rejected("item_count 与 items 不符");
    header->item_count = item_count;
    header->kind = kind == 0 ? 1u : 0u;
    expect_rejected("kind 与帧体不符");
    header->kind = kind;
    header->alarm = alarm ^ 1u;
    expect_rejected("alarm 与帧体不符");
    header->alarm = alarm;
    header->failure = failure == 3 ? 4u : 3u;
    expect_rejected("failure 与帧体不符");
    header->failure = failure;

    // 全部改回来之后必须重新可读：否则上面那些 false 可能只是因为邮箱被彻底弄坏了。
    CHECK(consumer.read(read));
    CHECK_EQ(read.generation, static_cast<std::uint64_t>(1));

    raw.close();
    consumer.detach();
    producer.close();
}

TEST(display_mailbox_refuses_frames_after_producer_exit) {
    // 生产者退出之后 section 还活着（这边的句柄还在），里面也仍有一帧合法内容。
    // read() 必须拒绝：已经死掉的主进程不能再提供可绘制的帧。
    ChildProducer child;
    std::string error;
    CHECK(child.start(L"mbox-dead", 30000, error));

    DisplayFrameConsumer consumer;
    CHECK(attach_with_retry(consumer, L"mbox-dead", 250));
    CHECK(consumer.producer_running());
    Frame read;
    CHECK(consumer.read(read));
    CHECK_EQ(read.items.size(), static_cast<std::size_t>(2));

    child.kill();
    CHECK(child.wait(5000));
    CHECK(!consumer.producer_running());

    Frame stale;
    CHECK(!consumer.read(stale));  // 陈旧帧不许再交出去

    consumer.detach();
}

TEST(display_mailbox_stays_bound_to_the_original_owner) {
    // 原生产者**还活着**，但同名的 section 被另一个进程重新建起来并改写了帧头里的身份。
    // 消费者绑定的必须是 attach 时那个活动句柄对应的身份，不能接受新主人的帧。
    ChildProducer first;
    std::string error;
    CHECK(first.start(L"mbox-rebind", 30000, error));

    DisplayFrameConsumer consumer;
    CHECK(attach_with_retry(consumer, L"mbox-rebind", 250));
    Frame read;
    CHECK(consumer.read(read));

    // 第二个进程用同一个 scope 建同一块 section：create() 会覆盖帧头里的身份。
    ChildProducer second;
    CHECK(second.start(L"mbox-rebind", 8000, error));

    bool refused = false;
    for (int attempt = 0; attempt < 250 && !refused; ++attempt) {
        Frame out;
        if (!consumer.read(out)) {
            refused = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(refused);
    // 关键：原主人仍然活着，所以挡下这一帧的必须是**身份校验**，而不是“生产者已退出”。
    CHECK(consumer.producer_running());

    consumer.detach();
    second.stop();
    first.stop();
}

// ---- 回环 mock 生产端 ------------------------------------------------------
//
// 这一组用例只碰 127.0.0.1：给 HTTP 层量“整次墙钟预算”与取消。慢头部与慢滴流正是旧实现
// 能拖过预算的两条路径（旧实现每次阻塞调用前重设 WinHTTP 超时，但两段都可能各自花掉预算）。
// 不连外网、不读凭据、不需要外部进程。

class LoopbackServer {
public:
    ~LoopbackServer() { stop(); }
    LoopbackServer() = default;
    LoopbackServer(LoopbackServer const&) = delete;
    LoopbackServer& operator=(LoopbackServer const&) = delete;

    bool start(std::string& error) {
        WSADATA data{};
        if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            error = "WSAStartup 失败";
            return false;
        }
        winsock_ready_ = true;
        listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) {
            error = "socket 失败";
            return false;
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
            error = "bind 失败";
            return false;
        }
        int length = static_cast<int>(sizeof(address));
        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR) {
            error = "getsockname 失败";
            return false;
        }
        port_ = ::ntohs(address.sin_port);
        if (::listen(listener_, 8) == SOCKET_ERROR) {
            error = "listen 失败";
            return false;
        }
        thread_ = std::thread([this] { serve(); });
        return true;
    }

    std::wstring url(std::wstring const& path) const {
        return L"http://127.0.0.1:" + std::to_wstring(port_) + path;
    }

    // 最近一次请求的原样记录：指令回传用例要核对“方法、Content-Type、指令正文”都按约定送达。
    std::wstring last_method() const {
        std::lock_guard<std::mutex> guard(record_mutex_);
        return last_method_;
    }
    std::wstring last_path() const {
        std::lock_guard<std::mutex> guard(record_mutex_);
        return last_path_;
    }
    std::string last_body() const {
        std::lock_guard<std::mutex> guard(record_mutex_);
        return last_body_;
    }
    std::string last_content_type() const {
        std::lock_guard<std::mutex> guard(record_mutex_);
        return last_content_type_;
    }
    std::string last_accept() const {
        std::lock_guard<std::mutex> guard(record_mutex_);
        return last_accept_;
    }
    int request_count() const {
        std::lock_guard<std::mutex> guard(record_mutex_);
        return request_count_;
    }
    void stop() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        if (listener_ != INVALID_SOCKET) {
            ::closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
        if (winsock_ready_) {
            ::WSACleanup();
            winsock_ready_ = false;
        }
    }

private:
    // 最近一次请求的记录（测试线程读、服务线程写，所以带一把锁）。
    mutable std::mutex record_mutex_;
    std::wstring last_method_;
    std::wstring last_path_;
    std::string last_body_;
    std::string last_content_type_;
    std::string last_accept_;
    int request_count_ = 0;

    static std::string ok_body() {
        return "{\"version\":1,\"items\":[{\"id\":\"cpu\",\"label\":\"CPU\",\"value\":\"54\\u2103\"}]}";
    }

    static bool send_all(SOCKET client, std::string const& bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            int const sent = ::send(client, bytes.data() + offset,
                                    static_cast<int>(bytes.size() - offset), 0);
            if (sent <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(sent);
        }
        return true;
    }

    static void send_response(SOCKET client, std::string const& body, char const* status) {
        std::string const head = std::string("HTTP/1.1 ") + status +
                                 "\r\nContent-Type: application/json; charset=utf-8\r\n"
                                 "Content-Length: " +
                                 std::to_string(body.size()) +
                                 "\r\nConnection: close\r\n\r\n";
        if (send_all(client, head)) {
            send_all(client, body);
        }
    }

    void serve() {
        while (!stop_.load()) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(listener_, &set);
            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 100 * 1000;
            int const ready = ::select(0, &set, nullptr, nullptr, &timeout);
            if (ready <= 0) {
                continue;
            }
            SOCKET const client = ::accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                continue;
            }
            if (stop_.load()) {
                ::closesocket(client);
                break;
            }
            handle(client);
            ::closesocket(client);
        }
    }

    void handle(SOCKET client) {
        std::string request;
        char buffer[1024];
        while (request.find("\r\n\r\n") == std::string::npos && request.size() < 8192) {
            int const got = ::recv(client, buffer, static_cast<int>(sizeof(buffer)), 0);
            if (got <= 0) {
                return;
            }
            request.append(buffer, static_cast<std::size_t>(got));
        }
        std::string method;
        std::string path;
        std::size_t const first = request.find(' ');
        if (first != std::string::npos) {
            method = request.substr(0, first);
            std::size_t const second = request.find(' ', first + 1);
            if (second != std::string::npos) {
                path = request.substr(first + 1, second - first - 1);
            }
        }

        // 头部读完再按 Content-Length 把正文读全：POST 的指令正文可能超过一次 recv，
        // 而且“原样送达”正是这些用例要核对的东西。
        std::string content_type;
        std::string accept;
        std::string body;
        std::size_t const head_end = request.find("\r\n\r\n");
        if (head_end != std::string::npos) {
            std::string const head = request.substr(0, head_end);
            std::string lower = head;
            for (char& character : lower) {
                character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
            }
            std::size_t const type_at = lower.find("content-type:");
            if (type_at != std::string::npos) {
                std::size_t const value_at = type_at + 13;
                std::size_t const value_end = head.find("\r\n", value_at);
                content_type = head.substr(value_at, value_end == std::string::npos
                                                        ? std::string::npos
                                                        : value_end - value_at);
            }
            std::size_t const accept_at = lower.find("accept:");
            if (accept_at != std::string::npos) {
                std::size_t const value_at = accept_at + 7;
                std::size_t const value_end = head.find("\r\n", value_at);
                accept = head.substr(value_at, value_end == std::string::npos
                                                    ? std::string::npos
                                                    : value_end - value_at);
            }
            std::size_t wanted = 0;
            std::size_t const length_at = lower.find("content-length:");
            if (length_at != std::string::npos) {
                wanted = static_cast<std::size_t>(
                    std::strtoul(lower.c_str() + length_at + 15, nullptr, 10));
            }
            body = request.substr(head_end + 4);
            while (body.size() < wanted && request.size() < 65536) {
                int const got = ::recv(client, buffer, static_cast<int>(sizeof(buffer)), 0);
                if (got <= 0) {
                    break;
                }
                body.append(buffer, static_cast<std::size_t>(got));
            }
        }
        {
            std::lock_guard<std::mutex> guard(record_mutex_);
            last_method_ = wide_from_utf8(method);
            last_path_ = wide_from_utf8(path);
            last_body_ = body;
            last_content_type_ = content_type;
            last_accept_ = accept;
            ++request_count_;
        }

        if (method == "POST" && path == "/cmd-accept") {
            // 2xx 且没有正文：指令回传只认状态码。
            std::string const head =
                "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (method == "POST" && path == "/cmd-307") {
            // 307 会原样转发方法与本正文：指令回传必须在这里停手，不能跟到 /ok 去。
            std::string const head =
                "HTTP/1.1 307 Temporary Redirect\r\nLocation: /ok\r\nContent-Length: 0\r\n"
                "Connection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (method == "POST" && path == "/cmd-500") {
            std::string const head =
                "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, head);
            return;
        }

        if (path == "/sse-ok") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            std::string const body =
                ": heartbeat\n\n"
                "data: {\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"e1\"}"
                "\n\n";
            if (send_all(client, head)) {
                send_all(client, body);
            }
            return;
        }
        if (path == "/sse-chunked") {
            // 每个字节一个 HTTP chunk，连 BOM、CRLF、UTF-8 与注释心跳都被网络分片切开。
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=UTF-8\r\n"
                "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
            std::string const payload =
                "\xEF\xBB\xBF"
                ": heartbeat\r\n"
                "data: {\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"ep-1\","
                "\"revision\":0,\"streamId\":\"st-1\",\"menus\":[]}\r\n\r\n"
                "data: {\"version\":1,\"type\":\"command.result\",\"requestId\":\"rq-1\","
                "\"status\":\"committed\",\"revision\":1,\"message\":\"\xE5\xB7\xB2\xE6\x8F\x90\xE4\xBA\xA4 \xE2\x9C\x85\"}\n\n"
                ": another heartbeat\r\r"
                "data: {\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"ep-1\","
                "\"revision\":2,\"streamId\":\"st-1\",\"menus\":[]}\r\r";
            if (!send_all(client, head)) {
                return;
            }
            for (char const raw : payload) {
                if (stop_.load()) {
                    return;
                }
                std::string chunk = "1\r\n";
                chunk.push_back(raw);
                chunk += "\r\n";
                if (!send_all(client, chunk)) {
                    return;
                }
            }
            send_all(client, "0\r\n\r\n");
            return;
        }
        if (path == "/sse-streaming") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            if (!send_all(client, head)) {
                return;
            }
            if (!send_all(client, "data: first\n\n")) {
                return;
            }
            for (int slept = 0; slept < 800 && !stop_.load(); slept += 50) {
                ::Sleep(50);
            }
            if (!stop_.load()) {
                send_all(client, "data: second\n\n");
            }
            return;
        }
        if (path == "/sse-hold") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            if (!send_all(client, head) || !send_all(client, "data: hold\n\n")) {
                return;
            }
            for (int slept = 0; slept < 10000 && !stop_.load(); slept += 20) {
                ::Sleep(20);
            }
            return;
        }
        if (path == "/sse-hang") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            if (!send_all(client, head) || !send_all(client, "data: first\n\n")) {
                return;
            }
            for (int round = 0; round < 100 && !stop_.load(); ++round) {
                if (!send_all(client, ": heartbeat\n\n")) {
                    return;
                }
                ::Sleep(50);
            }
            return;
        }
        if (path == "/sse-wrong-type") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                "Content-Length: 2\r\nConnection: close\r\n\r\n";
            if (send_all(client, head)) {
                send_all(client, "{}");
            }
            return;
        }
        if (path == "/sse-bad-charset") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-16\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (path == "/sse-404") {
            std::string const head =
                "HTTP/1.1 404 Not Found\r\nContent-Type: text/event-stream\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (path == "/sse-redirect") {
            std::string const head =
                "HTTP/1.1 302 Found\r\nLocation: /sse-ok\r\nContent-Length: 0\r\n"
                "Connection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (path == "/sse-invalid-utf8") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            std::string body = "data: ";
            body.push_back(static_cast<char>(0xFF));
            body.push_back(static_cast<char>(0xFE));
            body += "\n\n";
            if (send_all(client, head)) {
                send_all(client, body);
            }
            return;
        }
        if (path == "/sse-incomplete") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            if (send_all(client, head)) {
                send_all(client, "data: {\"version\":1}\n");
            }
            return;
        }
        if (path == "/sse-limit-exact") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            if (!send_all(client, head) || !send_all(client, "data: ")) {
                return;
            }
            if (!send_all(client, std::string(kMaxBodyBytes, 'a'))) {
                return;
            }
            send_all(client, "\n\n");
            return;
        }
        if (path == "/sse-limit-multiline-exact") {
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            if (!send_all(client, head) || !send_all(client, "data: ")) {
                return;
            }
            if (!send_all(client, std::string(kMaxBodyBytes - 2, 'a')) ||
                !send_all(client, "\ndata: b\n\n")) {
                return;
            }
            return;
        }
        if (path == "/sse-limit-multiline-overflow") {
            // 第二行 data 恰好 1 MiB：单行本身不超限，但与第一行拼接后超限。
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            if (!send_all(client, head) || !send_all(client, "data: a\ndata: ")) {
                return;
            }
            if (!send_all(client, std::string(kMaxBodyBytes, 'b'))) {
                return;
            }
            send_all(client, "\n\n");
            return;
        }

        if (path == "/ok") {
            send_response(client, ok_body(), "200 OK");
            return;
        }
        if (path == "/redirect") {
            std::string const head =
                "HTTP/1.1 302 Found\r\nLocation: /ok\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (path == "/redirect-loop") {
            std::string const head = "HTTP/1.1 302 Found\r\nLocation: /redirect-loop\r\n"
                                     "Content-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (path == "/status204") {
            std::string const head =
                "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, head);
            return;
        }
        if (path == "/slow-headers") {
            // 慢头部：连接建得起来，响应头迟迟不来（旧实现就是在这里拖过预算的）。
            for (int slept = 0; slept < 1200 && !stop_.load(); slept += 50) {
                ::Sleep(50);
            }
            send_response(client, ok_body(), "200 OK");
            return;
        }
        if (path == "/slow-drip") {
            // 慢滴流：头先给全，正文一个字节一个字节地挤。
            std::string const body = ok_body();
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\n"
                "Content-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
            if (!send_all(client, head)) {
                return;
            }
            for (char const byte : body) {
                if (stop_.load()) {
                    return;
                }
                if (!send_all(client, std::string(1, byte))) {
                    return;
                }
                ::Sleep(300);
            }
            return;
        }
        if (path == "/drip-fast") {
            // 快滴流：每 25 ms 一个字节，取消时“正有一次 WinHttpReadData 在途”的概率很高。
            std::string const body = ok_body();
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\n"
                "Content-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
            if (!send_all(client, head)) {
                return;
            }
            for (char const byte : body) {
                if (stop_.load()) {
                    return;
                }
                if (!send_all(client, std::string(1, byte))) {
                    return;
                }
                ::Sleep(25);
            }
            return;
        }
        if (path == "/expires-soon") {
            // 一份**刚收到就已经定好很快到期**的合法快照：取数本身成功，到期由主进程按绝对
            // 时间独立判定。用例用它验“到期那一刻显示面就该看到整体失效”，不等下一次轮询。
            long long const expires_at = unix_ms() + 800;
            std::string const body =
                "{\"version\":1,\"expiresAtMs\":" + std::to_string(expires_at) +
                ",\"items\":[{\"id\":\"cpu\",\"label\":\"CPU\",\"value\":\"54\"}]}";
            send_response(client, body, "200 OK");
            return;
        }
        if (path == "/hang") {
            // 收下请求但永远不回答：整次取数只能由主进程的墙钟预算叫停。用例用它验
            // “截止失败那一刻显示面就该看到整体失效”，不等下一次重试。
            for (int slept = 0; slept < 20000 && !stop_.load(); slept += 50) {
                ::Sleep(50);
            }
            return;
        }
        if (path == "/oversized") {
            // 正文超过 1 MiB 上限：客户端必须边读边拒绝，不等读完。
            std::size_t const size = kMaxBodyBytes + 4096;
            std::string const head = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                     "Content-Length: " +
                                     std::to_string(size) + "\r\nConnection: close\r\n\r\n";
            if (!send_all(client, head)) {
                return;
            }
            std::string const chunk(64 * 1024, 'x');
            std::size_t sent = 0;
            while (sent < size && !stop_.load()) {
                std::size_t const take = (std::min)(chunk.size(), size - sent);
                if (!send_all(client, chunk.substr(0, take))) {
                    return;
                }
                sent += take;
            }
            return;
        }
        std::string const not_found =
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(client, not_found);
    }

    SOCKET listener_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::thread thread_{};
    std::atomic<bool> stop_{false};
    bool winsock_ready_ = false;
};

// 菜单源回环 mock：同一端口上并发服务长连接 SSE 与指令 POST。
// SSE 订阅会一直占着连接，LoopbackServer 那种“一条连接处理到底”的串行模型会把后续 POST 全堵住，
// 所以这里每条连接一个线程：SSE 线程只发测试线程排进来的事件，POST 线程按计划返回状态码（默认 202）。
class MenuSourceServer {
public:
    struct Record {
        std::string method;
        std::string path;
        std::string content_type;
        std::string accept;
        std::string body;
    };

    ~MenuSourceServer() { stop(); }
    MenuSourceServer() = default;
    MenuSourceServer(MenuSourceServer const&) = delete;
    MenuSourceServer& operator=(MenuSourceServer const&) = delete;

    bool start(std::string& error) {
        WSADATA data{};
        if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            error = "WSAStartup 失败";
            return false;
        }
        winsock_ready_ = true;
        listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) {
            error = "socket 失败";
            return false;
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
            error = "bind 失败";
            return false;
        }
        int length = static_cast<int>(sizeof(address));
        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR) {
            error = "getsockname 失败";
            return false;
        }
        port_ = ::ntohs(address.sin_port);
        if (::listen(listener_, 16) == SOCKET_ERROR) {
            error = "listen 失败";
            return false;
        }
        thread_ = std::thread([this] { accept_loop(); });
        return true;
    }

    std::wstring url(std::wstring const& path) const {
        return L"http://127.0.0.1:" + std::to_wstring(port_) + path;
    }

    // 下一条（或后续新建立的）SSE 连接首包使用的菜单树；epoch 也一并指定。
    void set_menus(std::string const& menus_json, std::string const& epoch = "epoch-1") {
        std::lock_guard<std::mutex> guard(mutex_);
        menus_json_ = menus_json;
        epoch_ = epoch;
    }

    // 指定下一次 POST 的响应（状态码与延迟）；未指定的 POST 一律立即 202。
    void plan_post_response(int status, unsigned delay_ms) {
        std::lock_guard<std::mutex> guard(mutex_);
        post_plan_.push_back(PostPlan{status, delay_ms});
    }

    bool wait_for_get(int count, unsigned timeout_ms) {
        return wait_for([this, count] { return get_count_ >= count; }, timeout_ms);
    }
    bool wait_for_post(std::size_t count, unsigned timeout_ms) {
        return wait_for([this, count] { return post_count_ >= static_cast<int>(count); }, timeout_ms);
    }
    bool wait_for_disconnect(unsigned timeout_ms) {
        return wait_for([this] { return active_connection_ == 0; }, timeout_ms);
    }

    int get_count() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return get_count_;
    }
    int post_count() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return post_count_;
    }
    std::string active_stream_id() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return active_stream_id_;
    }
    bool has_active_connection() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return active_connection_ != 0;
    }
    std::vector<std::string> post_bodies() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return post_bodies_;
    }
    std::vector<Record> records() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return records_;
    }

    // 强制断开当前 SSE 连接（主进程应保留菜单树但整体置灰，并按退避重连）。
    void drop_sse_connection() {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            active_connection_ = 0;
            active_stream_id_.clear();
        }
        cv_.notify_all();
    }

    // 事件只发给当前连接；没有活动连接（或连接刚被丢弃）时返回 false。
    bool publish_snapshot(std::string const& menus_json, long long revision) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (active_connection_ == 0) {
            return false;
        }
        events_.push_back(menu_snapshot_body(menus_json, epoch_, active_stream_id_, revision));
        cv_.notify_all();
        return true;
    }
    bool publish_result(std::string const& request_id, std::string const& status, long long revision,
                        std::string const& message = std::string()) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (active_connection_ == 0) {
            return false;
        }
        std::string body = "{\"version\":1,\"type\":\"command.result\",\"requestId\":\"" +
                           json_escape(request_id) + "\",\"status\":\"" + json_escape(status) +
                           "\",\"revision\":" + std::to_string(revision);
        if (!message.empty()) {
            body += ",\"message\":\"" + json_escape(message) + "\"";
        }
        body += "}";
        events_.push_back(std::move(body));
        cv_.notify_all();
        return true;
    }
    bool publish_raw(std::string const& data_json) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (active_connection_ == 0) {
            return false;
        }
        events_.push_back(data_json);
        cv_.notify_all();
        return true;
    }

    void stop() {
        if (stop_.exchange(true)) {
            return;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
        if (listener_ != INVALID_SOCKET) {
            ::closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
        for (std::thread& handler : handlers_) {
            if (handler.joinable()) {
                handler.join();
            }
        }
        handlers_.clear();
        if (winsock_ready_) {
            ::WSACleanup();
            winsock_ready_ = false;
        }
    }

private:
    struct PostPlan {
        int status = 202;
        unsigned delay_ms = 0;
    };

    static std::string json_escape(std::string const& text) {
        std::string out;
        out.reserve(text.size() + 8);
        for (unsigned char const ch : text) {
            switch (ch) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (ch < 0x20) {
                        char buffer[8]{};
                        std::snprintf(buffer, sizeof(buffer), "\\u%04x", ch);
                        out += buffer;
                    } else {
                        out.push_back(static_cast<char>(ch));
                    }
            }
        }
        return out;
    }

    template <typename Predicate>
    bool wait_for(Predicate predicate, unsigned timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), predicate);
    }

    static bool send_all(SOCKET client, std::string const& bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            int const sent = ::send(client, bytes.data() + offset,
                                    static_cast<int>(bytes.size() - offset), 0);
            if (sent <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(sent);
        }
        return true;
    }

    void accept_loop() {
        while (!stop_.load()) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(listener_, &set);
            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 20 * 1000;
            int const ready = ::select(0, &set, nullptr, nullptr, &timeout);
            if (ready <= 0) {
                continue;
            }
            SOCKET const client = ::accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                continue;
            }
            if (stop_.load()) {
                ::closesocket(client);
                break;
            }
            handlers_.emplace_back([this, client] { handle_connection(client); });
        }
    }

    bool read_request(SOCKET client, Record& rec) {
        std::string request;
        char buffer[4096];
        while (request.find("\r\n\r\n") == std::string::npos && request.size() < 65536) {
            if (stop_.load()) {
                return false;
            }
            fd_set set;
            FD_ZERO(&set);
            FD_SET(client, &set);
            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 50 * 1000;
            int const ready = ::select(0, &set, nullptr, nullptr, &timeout);
            if (ready < 0) {
                return false;
            }
            if (ready == 0) {
                continue;
            }
            int const got = ::recv(client, buffer, static_cast<int>(sizeof(buffer)), 0);
            if (got <= 0) {
                return false;
            }
            request.append(buffer, static_cast<std::size_t>(got));
        }
        std::size_t const head_end = request.find("\r\n\r\n");
        if (head_end == std::string::npos) {
            return false;
        }
        std::string const head = request.substr(0, head_end);
        std::size_t const first_space = head.find(' ');
        if (first_space == std::string::npos) {
            return false;
        }
        std::size_t const second_space = head.find(' ', first_space + 1);
        if (second_space == std::string::npos) {
            return false;
        }
        rec.method = head.substr(0, first_space);
        rec.path = head.substr(first_space + 1, second_space - first_space - 1);
        std::size_t wanted = 0;
        std::size_t line_start = head.find("\r\n");
        while (line_start != std::string::npos) {
            line_start += 2;
            std::size_t const line_end = head.find("\r\n", line_start);
            std::string const line = head.substr(
                line_start, line_end == std::string::npos ? std::string::npos : line_end - line_start);
            std::size_t const colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name = line.substr(0, colon);
                for (char& ch : name) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                std::string value = line.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                    value.erase(value.begin());
                }
                while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
                    value.pop_back();
                }
                if (name == "content-type") {
                    rec.content_type = value;
                } else if (name == "accept") {
                    rec.accept = value;
                } else if (name == "content-length") {
                    wanted = static_cast<std::size_t>(std::strtoul(value.c_str(), nullptr, 10));
                }
            }
            if (line_end == std::string::npos) {
                break;
            }
            line_start = line_end;
        }
        rec.body = request.substr(head_end + 4);
        while (rec.body.size() < wanted) {
            if (stop_.load()) {
                return false;
            }
            fd_set set;
            FD_ZERO(&set);
            FD_SET(client, &set);
            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 50 * 1000;
            int const ready = ::select(0, &set, nullptr, nullptr, &timeout);
            if (ready < 0) {
                return false;
            }
            if (ready == 0) {
                continue;
            }
            int const got = ::recv(client, buffer, static_cast<int>(sizeof(buffer)), 0);
            if (got <= 0) {
                return false;
            }
            rec.body.append(buffer, static_cast<std::size_t>(got));
        }
        return true;
    }

    static void send_post_response(SOCKET client, int status) {
        char const* reason = "Status";
        if (status == 200) reason = "OK";
        if (status == 202) reason = "Accepted";
        if (status == 204) reason = "No Content";
        if (status == 500) reason = "Internal Server Error";
        std::string const head = "HTTP/1.1 " + std::to_string(status) + " " + reason +
                                 "\r\nContent-Type: application/json\r\nContent-Length: 0\r\n"
                                 "Connection: close\r\n\r\n";
        send_all(client, head);
    }

    void interruptible_sleep(unsigned ms) {
        for (unsigned slept = 0; slept < ms && !stop_.load();) {
            unsigned const step = (std::min)(10u, ms - slept);
            ::Sleep(step);
            slept += step;
        }
    }

    void handle_connection(SOCKET client) {
        struct SocketGuard {
            SOCKET value = INVALID_SOCKET;
            ~SocketGuard() {
                if (value != INVALID_SOCKET) {
                    ::closesocket(value);
                }
            }
        } guard{client};
        int active_id = 0;
        try {
            Record rec;
            if (!read_request(client, rec)) {
                return;
            }
            if (rec.method == "POST") {
                PostPlan plan;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    records_.push_back(rec);
                    post_bodies_.push_back(rec.body);
                    ++post_count_;
                    if (!post_plan_.empty()) {
                        plan = post_plan_.front();
                        post_plan_.pop_front();
                    }
                }
                cv_.notify_all();
                if (plan.delay_ms > 0) {
                    interruptible_sleep(plan.delay_ms);
                }
                if (!stop_.load()) {
                    send_post_response(client, plan.status);
                }
                return;
            }
            if (rec.method != "GET") {
                send_all(client, "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\n"
                                 "Connection: close\r\n\r\n");
                return;
            }
            int id = 0;
            std::string stream_id;
            std::string snapshot;
            std::size_t next_event = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                id = static_cast<int>(++next_connection_id_);
                active_id = id;
                stream_id = "stream-" + std::to_string(id);
                active_connection_ = id;
                active_stream_id_ = stream_id;
                snapshot = menu_snapshot_body(menus_json_, epoch_, stream_id, 0);
                next_event = events_.size();
                records_.push_back(rec);
            }
            std::string const head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=UTF-8\r\n"
                "Cache-Control: no-cache\r\nConnection: close\r\n\r\n";
            bool const sent = send_all(client, head) && send_all(client, "data: " + snapshot + "\n\n");
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (sent) {
                    ++get_count_;
                } else if (active_connection_ == id) {
                    active_connection_ = 0;
                    active_stream_id_.clear();
                }
            }
            cv_.notify_all();
            if (!sent) {
                return;
            }
            for (;;) {
                std::string body;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait_for(lock, std::chrono::milliseconds(20), [this, id, next_event] {
                        return stop_.load() || active_connection_ != id ||
                               events_.size() > next_event;
                    });
                    if (stop_.load() || active_connection_ != id) {
                        break;
                    }
                    if (events_.size() > next_event) {
                        body = events_[next_event++];
                    } else {
                        // 没有事件时顺便探一下对端是否已经关闭连接（主进程取消/换源/退出）。
                        fd_set read_set;
                        FD_ZERO(&read_set);
                        FD_SET(client, &read_set);
                        timeval zero{};
                        int const readable = ::select(0, &read_set, nullptr, nullptr, &zero);
                        if (readable > 0) {
                            char drain[64];
                            int const got = ::recv(client, drain, static_cast<int>(sizeof(drain)), 0);
                            if (got <= 0) {
                                break;
                            }
                        }
                        continue;
                    }
                }
                if (!send_all(client, "data: " + body + "\n\n")) {
                    break;
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (active_connection_ == id) {
                    active_connection_ = 0;
                    active_stream_id_.clear();
                }
            }
            cv_.notify_all();
        } catch (...) {
            if (active_id != 0) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (active_connection_ == active_id) {
                    active_connection_ = 0;
                    active_stream_id_.clear();
                }
            }
            cv_.notify_all();
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    SOCKET listener_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    bool winsock_ready_ = false;
    std::thread thread_{};
    std::vector<std::thread> handlers_;

    std::string menus_json_ = "[]";
    std::string epoch_ = "epoch-1";
    std::deque<PostPlan> post_plan_;

    std::vector<Record> records_;
    int get_count_ = 0;
    int post_count_ = 0;
    std::vector<std::string> post_bodies_;
    std::size_t next_connection_id_ = 0;
    std::size_t active_connection_ = 0;
    std::string active_stream_id_;
    std::vector<std::string> events_;
};

TEST(http_get_accepts_only_200_and_keeps_the_body) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 4000;

    HttpResult const ok = http_get(server.url(L"/ok"), limits);
    CHECK(ok.ok);
    CHECK_EQ(ok.status, 200L);
    CHECK(ok.body.find("\"version\":1") != std::string::npos);

    HttpResult const no_content = http_get(server.url(L"/status204"), limits);
    CHECK(!no_content.ok);
    CHECK(no_content.failure == HttpFailure::Status);
    CHECK_EQ(no_content.status, 204L);
}

TEST(http_get_follows_redirects_but_stops_at_the_limit) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 4000;

    HttpResult const hopped = http_get(server.url(L"/redirect"), limits);
    CHECK(hopped.ok);
    CHECK(hopped.body.find("\"version\":1") != std::string::npos);

    HttpResult const looped = http_get(server.url(L"/redirect-loop"), limits);
    CHECK(!looped.ok);
    CHECK(looped.failure == HttpFailure::Redirect);
}

TEST(http_get_rejects_an_oversized_body_while_reading) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 6000;

    HttpResult const big = http_get(server.url(L"/oversized"), limits);
    CHECK(!big.ok);
    CHECK(big.failure == HttpFailure::TooLarge);
}

TEST(http_get_whole_budget_holds_on_slow_headers) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 600;

    long long const started = tick_ms();
    HttpResult const result = http_get(server.url(L"/slow-headers"), limits);
    long long const elapsed = tick_ms() - started;

    CHECK(!result.ok);
    CHECK(result.failure == HttpFailure::Timeout);
    CHECK(elapsed >= 500);   // 不能在预算之前就早退
    CHECK(elapsed <= 2000);  // 也不能拖过预算（旧实现在这里是约 4 s 的固定天花板）
}

TEST(http_post_accepts_2xx_and_sends_the_command_verbatim) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 3000;
    std::string const command = "{\"version\":1,\"command\":\"do-action-7\"}";
    HttpResult const result = http_post(server.url(L"/cmd-accept"), command, limits);

    CHECK(result.ok);
    CHECK_EQ(result.status, 204L);
    // 指令原样送达：方法、路径、正文、Content-Type 都要对上，逐字节比较。
    CHECK_EQ(server.last_method(), std::wstring(L"POST"));
    CHECK_EQ(server.last_path(), std::wstring(L"/cmd-accept"));
    CHECK_EQ(server.last_body(), command);
    CHECK(server.last_content_type().find("application/json") != std::string::npos);
}

TEST(http_post_does_not_follow_redirects) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 3000;
    HttpResult const result = http_post(server.url(L"/cmd-307"), "{\"command\":\"x\"}", limits);

    CHECK(!result.ok);
    CHECK(result.failure == HttpFailure::Redirect);
    CHECK_EQ(result.status, 307L);
    // 没有跟到 /ok：整次回传只碰了一次网络。
    CHECK_EQ(server.request_count(), 1);
}

TEST(http_post_rejects_non_2xx) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 3000;
    HttpResult const result = http_post(server.url(L"/cmd-500"), "{\"command\":\"x\"}", limits);

    CHECK(!result.ok);
    CHECK(result.failure == HttpFailure::Status);
    CHECK_EQ(result.status, 500L);
}

TEST(http_post_whole_budget_holds) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 600;
    long long const started = tick_ms();
    HttpResult const result = http_post(server.url(L"/slow-headers"), "{\"command\":\"x\"}", limits);
    long long const elapsed = tick_ms() - started;

    CHECK(!result.ok);
    CHECK(result.failure == HttpFailure::Timeout);
    CHECK(elapsed >= 500);
    CHECK(elapsed <= 2000);
}

TEST(http_get_whole_budget_holds_on_slow_drip) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 600;

    long long const started = tick_ms();
    HttpResult const result = http_get(server.url(L"/slow-drip"), limits);
    long long const elapsed = tick_ms() - started;

    CHECK(!result.ok);
    CHECK(result.failure == HttpFailure::Timeout);
    CHECK(elapsed >= 500);
    CHECK(elapsed <= 2000);
}

TEST(http_get_abort_cancels_promptly_without_waiting_for_the_budget) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 20000;  // 预算故意开得很大：取消必须自己把它掐断
    auto abort = std::make_shared<std::atomic<bool>>(false);

    HttpResult result;
    long long elapsed = 0;
    std::thread worker([&] {
        long long const started = tick_ms();
        result = http_get(server.url(L"/slow-drip"), limits, abort.get());
        elapsed = tick_ms() - started;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    abort->store(true);
    worker.join();

    CHECK(!result.ok);
    CHECK(result.failure == HttpFailure::Aborted);
    CHECK(elapsed <= 1500);
    abort->store(false);
}

TEST(http_get_cancelled_fetches_do_not_pile_up) {
    // 连续五次被预算取消的取数：总耗时必须接近 5×预算。旧实现里每次都会拖到自己的
    // 固定天花板，被放弃的作业会占着名额让新源排不上队。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 300;

    long long const started = tick_ms();
    int timeouts = 0;
    for (int index = 0; index < 5; ++index) {
        HttpResult const result = http_get(server.url(L"/slow-headers"), limits);
        if (result.failure == HttpFailure::Timeout) {
            ++timeouts;
        }
    }
    long long const elapsed = tick_ms() - started;

    CHECK_EQ(timeouts, 5);
    CHECK(elapsed <= 5 * 300 + 2500);
}

TEST(http_get_abort_mid_read_keeps_context_and_buffer_alive) {
    // 慢滴流下中途取消：取消时通常正有一次 WinHttpReadData 在途，它写入的是上下文持有的
    // 缓冲区。反复取消、并让迟到的完成回调在函数返回之后到达，用来暴露“缓冲区或上下文
    // 被提前释放”。Debug 构建带堆校验，这类越界写会在这里直接暴露。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    HttpLimits limits;
    limits.timeout_ms = 4000;
    // 四档“取消落在读中间”的时刻各跑两遍就够了：这里要的是让迟到的完成回调反复落在还活着的
    // 上下文上，不是把时间堆在轮数上。
    for (int round = 0; round < 8; ++round) {
        auto abort = std::make_shared<std::atomic<bool>>(false);
        HttpResult result;
        std::thread worker([&] {
            result = http_get(server.url(L"/drip-fast"), limits, abort.get());
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30 + (round % 4) * 35));
        abort->store(true);
        worker.join();

        CHECK(!result.ok);
        CHECK(result.failure == HttpFailure::Aborted || result.failure == HttpFailure::Timeout);
        // 给迟到的回调一点时间：它们必须落在还活着的上下文上。
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

TEST(http_sse_parses_chunked_utf8_line_endings_and_heartbeats) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::vector<std::string> events;
    HttpResult const result = http_sse(server.url(L"/sse-chunked"), [&](std::string_view data) {
        events.emplace_back(data);
        return true;
    });

    CHECK(result.ok);
    CHECK(result.failure == HttpFailure::None);
    CHECK_EQ(result.status, 200L);
    CHECK_EQ(server.last_method(), std::wstring(L"GET"));
    CHECK(server.last_accept().find("text/event-stream") != std::string::npos);
    CHECK_EQ(events.size(), 3u);
    CHECK_EQ(events[0],
             std::string("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"ep-1\","
                         "\"revision\":0,\"streamId\":\"st-1\",\"menus\":[]}"));
    CHECK_EQ(events[1],
             std::string("{\"version\":1,\"type\":\"command.result\","
                         "\"requestId\":\"rq-1\",\"status\":\"committed\","
                         "\"revision\":1,\"message\":\"已提交 ✅\"}"));
    CHECK_EQ(events[2],
             std::string("{\"version\":1,\"type\":\"menu.snapshot\",\"epoch\":\"ep-1\","
                         "\"revision\":2,\"streamId\":\"st-1\",\"menus\":[]}"));
}

TEST(http_sse_streams_events_before_eof) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    long long const started = tick_ms();
    long long first_at = 0;
    std::vector<std::string> events;
    HttpResult const result = http_sse(server.url(L"/sse-streaming"), [&](std::string_view data) {
        if (events.empty()) {
            first_at = tick_ms() - started;
        }
        events.emplace_back(data);
        return true;
    });
    long long const elapsed = tick_ms() - started;

    CHECK(result.ok);
    CHECK_EQ(events.size(), 2u);
    if (events.size() == 2u) {
        CHECK_EQ(events[0], std::string("first"));
        CHECK_EQ(events[1], std::string("second"));
    }
    CHECK(elapsed >= 700);
    // 第一条事件在服务端关闭连接之前就到回调；整段读完才一起派发会在这里红。
    CHECK(first_at + 300 < elapsed);
}

TEST(http_sse_stops_immediately_when_callback_returns_false) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    int calls = 0;
    long long const started = tick_ms();
    HttpResult const result = http_sse(server.url(L"/sse-hold"), [&](std::string_view data) {
        CHECK_EQ(data, std::string("hold"));
        ++calls;
        return false;
    });
    long long const elapsed = tick_ms() - started;

    CHECK(result.ok);
    CHECK(result.failure == HttpFailure::None);
    CHECK_EQ(result.status, 200L);
    CHECK_EQ(calls, 1);
    CHECK(elapsed < 1000);
}

TEST(http_sse_abort_cancels_promptly) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    auto abort = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> saw_first{false};
    HttpResult result;
    std::thread worker([&] {
        result = http_sse(server.url(L"/sse-hang"),
                          [&](std::string_view data) {
                              if (data == "first") {
                                  saw_first.store(true);
                              }
                              return true;
                          },
                          abort.get());
    });
    for (int waited = 0; waited < 200 && !saw_first.load(); ++waited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    bool const reached_stream = saw_first.load();
    long long const cancel_started = tick_ms();
    abort->store(true);
    worker.join();
    long long const cancel_elapsed = tick_ms() - cancel_started;

    CHECK(reached_stream);
    CHECK(!result.ok);
    CHECK(result.failure == HttpFailure::Aborted);
    CHECK(cancel_elapsed <= 1500);
}

TEST(http_sse_rejects_redirect_status_content_type_and_bad_charset) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    int calls = 0;
    auto callback = [&](std::string_view) {
        ++calls;
        return true;
    };

    HttpResult const wrong_type = http_sse(server.url(L"/sse-wrong-type"), callback);
    CHECK(!wrong_type.ok);
    CHECK(wrong_type.failure == HttpFailure::Receive);
    CHECK_EQ(wrong_type.status, 200L);

    HttpResult const bad_charset = http_sse(server.url(L"/sse-bad-charset"), callback);
    CHECK(!bad_charset.ok);
    CHECK(bad_charset.failure == HttpFailure::Receive);
    CHECK_EQ(bad_charset.status, 200L);

    HttpResult const not_found = http_sse(server.url(L"/sse-404"), callback);
    CHECK(!not_found.ok);
    CHECK(not_found.failure == HttpFailure::Status);
    CHECK_EQ(not_found.status, 404L);

    HttpResult const redirect = http_sse(server.url(L"/sse-redirect"), callback);
    CHECK(!redirect.ok);
    CHECK(redirect.failure == HttpFailure::Redirect);
    CHECK_EQ(redirect.status, 302L);

    // 302 没有被跟随：四个请求各只碰了一次网络。
    CHECK_EQ(server.request_count(), 4);
    CHECK_EQ(calls, 0);
}

TEST(http_sse_rejects_invalid_utf8_and_truncated_events) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    int calls = 0;
    auto callback = [&](std::string_view) {
        ++calls;
        return true;
    };

    HttpResult const invalid = http_sse(server.url(L"/sse-invalid-utf8"), callback);
    CHECK(!invalid.ok);
    CHECK(invalid.failure == HttpFailure::Receive);
    CHECK_EQ(invalid.status, 200L);

    HttpResult const incomplete = http_sse(server.url(L"/sse-incomplete"), callback);
    CHECK(!incomplete.ok);
    CHECK(incomplete.failure == HttpFailure::Receive);
    CHECK_EQ(incomplete.status, 200L);
    CHECK_EQ(calls, 0);

    HttpResult const thrown = http_sse(server.url(L"/sse-ok"), [](std::string_view) -> bool {
        throw 1;
    });
    CHECK(!thrown.ok);
    CHECK(thrown.failure == HttpFailure::Internal);
    CHECK_EQ(thrown.status, 200L);
}

TEST(http_sse_enforces_per_event_data_limit_including_multiline_boundary) {
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::string exact;
    HttpResult const single = http_sse(server.url(L"/sse-limit-exact"),
                                       [&](std::string_view data) {
                                           exact.assign(data.data(), data.size());
                                           return true;
                                       });
    CHECK(single.ok);
    CHECK_EQ(exact.size(), kMaxBodyBytes);

    std::string joined;
    HttpResult const multiline = http_sse(server.url(L"/sse-limit-multiline-exact"),
                                          [&](std::string_view data) {
                                              joined.assign(data.data(), data.size());
                                              return true;
                                          });
    CHECK(multiline.ok);
    CHECK_EQ(joined.size(), kMaxBodyBytes);
    if (joined.size() == kMaxBodyBytes) {
        CHECK_EQ(joined[kMaxBodyBytes - 2], '\n');
    }

    bool called = false;
    HttpResult const overflow = http_sse(server.url(L"/sse-limit-multiline-overflow"),
                                         [&](std::string_view) {
                                             called = true;
                                             return true;
                                         });
    CHECK(!overflow.ok);
    CHECK(overflow.failure == HttpFailure::TooLarge);
    CHECK(!called);
}

// ---- 检查器：机器可读输出与 stdin 管道 -------------------------------------
//
// 这两个用例都**只认实际输出**，不认退出码：缺陷 1 是接受路径多出一个 `}`（退出码本来就是 0），
// 缺陷 2 是管道 stdin 被当成读取失败。两者都只能在真实子进程上验——也正是它们当初漏掉的原因。

namespace {

int g_temp_file_counter = 0;

std::wstring check_executable_path() {
    std::wstring const self = test_executable_path();
    std::size_t const slash = self.find_last_of(L"\\/");
    std::wstring const dir =
        slash == std::wstring::npos ? std::wstring() : self.substr(0, slash + 1);
    return dir + L"deskfeed-check.exe";
}

class TempFile {
public:
    ~TempFile() { remove(); }

    bool write(std::string const& bytes, char const* suffix, std::string& error) {
        remove();
        wchar_t directory[MAX_PATH]{};
        if (::GetTempPathW(static_cast<DWORD>(std::size(directory)), directory) == 0) {
            error = "拿不到临时目录";
            return false;
        }
        path_ = std::wstring(directory) + L"deskfeed-tests-" +
                std::to_wstring(::GetCurrentProcessId()) + L"-" +
                std::to_wstring(++g_temp_file_counter) + L"-" +
                std::wstring(suffix, suffix + std::strlen(suffix));
        HANDLE const file =
            ::CreateFileW(path_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            error = "建不了临时文件";
            path_.clear();
            return false;
        }
        DWORD written = 0;
        bool const ok = ::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written,
                                    nullptr) != FALSE &&
                        written == bytes.size();
        ::CloseHandle(file);
        if (!ok) {
            error = "写不了临时文件";
            return false;
        }
        return true;
    }

    std::wstring const& path() const { return path_; }

    void remove() {
        if (!path_.empty()) {
            ::DeleteFileW(path_.c_str());
            path_.clear();
        }
    }

private:
    std::wstring path_;
};

struct CheckResult {
    DWORD exit_code = 0;
    std::string out;
    std::string err;
};

// 起一次真实的 deskfeed-check.exe。stdin 可以是管道（程序化调用者的常规形态）或文件句柄
// （等价于 shell 的 `< file`）——两条路都必须能用。
class CheckRun {
public:
    enum class Stdin { None, Pipe, File };

    ~CheckRun() { close(); }

    bool start(std::vector<std::wstring> const& args, Stdin stdin_mode,
               std::wstring const& stdin_file, std::string& error) {
        close();
        std::wstring const exe = check_executable_path();
        std::wstring command = L"\"" + exe + L"\"";
        for (std::wstring const& arg : args) {
            command += arg.find(L' ') == std::wstring::npos ? (L" " + arg)
                                                            : (L" \"" + arg + L"\"");
        }
        std::vector<wchar_t> mutable_command(command.begin(), command.end());
        mutable_command.push_back(L'\0');

        SECURITY_ATTRIBUTES inheritable{};
        inheritable.nLength = sizeof(inheritable);
        inheritable.bInheritHandle = TRUE;

        HANDLE child_stdout = nullptr;
        HANDLE child_stderr = nullptr;
        HANDLE child_stdin = nullptr;
        if (::CreatePipe(&stdout_read_, &child_stdout, &inheritable, 0) == FALSE) {
            error = "CreatePipe(stdout) 失败";
            close();
            return false;
        }
        ::SetHandleInformation(stdout_read_, HANDLE_FLAG_INHERIT, 0);
        if (::CreatePipe(&stderr_read_, &child_stderr, &inheritable, 0) == FALSE) {
            error = "CreatePipe(stderr) 失败";
            close();
            return false;
        }
        ::SetHandleInformation(stderr_read_, HANDLE_FLAG_INHERIT, 0);

        if (stdin_mode == Stdin::Pipe) {
            HANDLE parent_write = nullptr;
            if (::CreatePipe(&child_stdin, &parent_write, &inheritable, 0) == FALSE) {
                error = "CreatePipe(stdin) 失败";
                close();
                return false;
            }
            ::SetHandleInformation(parent_write, HANDLE_FLAG_INHERIT, 0);
            stdin_write_ = parent_write;
        } else if (stdin_mode == Stdin::File) {
            child_stdin = ::CreateFileW(stdin_file.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                        &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (child_stdin == INVALID_HANDLE_VALUE) {
                error = "打不开当 stdin 的文件";
                close();
                return false;
            }
        } else {
            child_stdin = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        &inheritable, OPEN_EXISTING, 0, nullptr);
            if (child_stdin == INVALID_HANDLE_VALUE) {
                error = "打不开 NUL";
                close();
                return false;
            }
        }

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = child_stdin;
        startup.hStdOutput = child_stdout;
        startup.hStdError = child_stderr;

        PROCESS_INFORMATION info{};
        BOOL const created =
            ::CreateProcessW(exe.c_str(), mutable_command.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
        // 这几端已经交给子进程，父进程不该再持有它们——否则管道永远等不到 EOF。
        ::CloseHandle(child_stdout);
        ::CloseHandle(child_stderr);
        ::CloseHandle(child_stdin);
        if (created == FALSE) {
            error = "起不了 deskfeed-check.exe（" + utf8_from_wide(exe) + "）";
            close();
            return false;
        }
        ::CloseHandle(info.hThread);
        process_ = info.hProcess;
        return true;
    }

    bool write_stdin(std::string const& bytes) {
        if (stdin_write_ == nullptr) {
            return false;
        }
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            DWORD written = 0;
            if (::WriteFile(stdin_write_, bytes.data() + offset,
                            static_cast<DWORD>(bytes.size() - offset), &written, nullptr) == FALSE ||
                written == 0) {
                return false;
            }
            offset += written;
        }
        return true;
    }

    void close_stdin() {
        if (stdin_write_ != nullptr) {
            ::CloseHandle(stdin_write_);
            stdin_write_ = nullptr;
        }
    }

    bool finish(CheckResult& result, unsigned timeout_ms) {
        close_stdin();
        drain(stdout_read_, result.out);
        drain(stderr_read_, result.err);
        if (process_ == nullptr) {
            return false;
        }
        if (::WaitForSingleObject(process_, timeout_ms) != WAIT_OBJECT_0) {
            return false;
        }
        DWORD code = 0;
        if (::GetExitCodeProcess(process_, &code) == FALSE) {
            return false;
        }
        result.exit_code = code;
        return true;
    }

    void close() {
        close_stdin();
        for (HANDLE* handle : {&stdout_read_, &stderr_read_}) {
            if (*handle != nullptr) {
                ::CloseHandle(*handle);
                *handle = nullptr;
            }
        }
        if (process_ != nullptr) {
            if (::WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
                ::TerminateProcess(process_, 1);
                ::WaitForSingleObject(process_, 5000);
            }
            ::CloseHandle(process_);
            process_ = nullptr;
        }
    }

private:
    static void drain(HANDLE handle, std::string& out) {
        if (handle == nullptr) {
            return;
        }
        char buffer[4096];
        for (;;) {
            DWORD read = 0;
            if (::ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) == FALSE || read == 0) {
                break;
            }
            out.append(buffer, read);
        }
    }

    HANDLE process_ = nullptr;
    HANDLE stdin_write_ = nullptr;
    HANDLE stdout_read_ = nullptr;
    HANDLE stderr_read_ = nullptr;
};

// 一条合法快照：接受路径的 report json 必须能被称为严格 JSON 的解析器吃下去。
std::string accept_body() {
    return "{\"version\":1,\"items\":[{\"id\":\"a\",\"label\":\"A\",\"value\":\"V\"}]}";
}

// 主进程产物路径：与用例在同一个 bin 目录。
std::wstring master_executable_path() {
    std::wstring const self = test_executable_path();
    std::size_t const slash = self.find_last_of(L"\\/");
    std::wstring const dir =
        slash == std::wstring::npos ? std::wstring() : self.substr(0, slash + 1);
    return dir + L"deskfeed.exe";
}

// 同目录的产物路径（假注入器就在用例同一个 bin 目录里）。
std::wstring sibling_executable_path(wchar_t const* file_name) {
    std::wstring const self = test_executable_path();
    std::size_t const slash = self.find_last_of(L"\\/");
    std::wstring const dir =
        slash == std::wstring::npos ? std::wstring() : self.substr(0, slash + 1);
    return dir + file_name;
}

// 假注入器产物：任务栏编排的离线量具（见 tests/fake_injector.cpp）。
std::wstring fake_injector_path() { return sibling_executable_path(L"deskfeed-fake-injector.exe"); }

bool copy_file(std::wstring const& from, std::wstring const& to, std::wstring& error) {
    if (::CopyFileW(from.c_str(), to.c_str(), FALSE) == FALSE) {
        error = L"复制失败：" + from + L" -> " + to;
        return false;
    }
    return true;
}

// 读一个**正在被写**的文件。
//
// 不能直接用 read_file_bytes：平台日志用 FILE_APPEND_DATA + (SHARE_READ|SHARE_WRITE) 打开，
// 而 read_file_bytes 的共享模式只有 FILE_SHARE_READ，不许可写者继续持有写访问，于是对活着的
// 实例日志一律 ERROR_SHARING_VIOLATION。这里按写者的共享模式兼容地打开，才能在实例运行期间
// 轮询日志。文件不存在时 exists=false 且返回 true。
bool read_shared_file(std::wstring const& path, std::string& bytes, bool& exists) {
    bytes.clear();
    exists = false;
    HANDLE const file = ::CreateFileW(path.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD const code = ::GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return true;
        }
        return false;
    }
    exists = true;
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(file, &size) == FALSE) {
        ::CloseHandle(file);
        return false;
    }
    if (size.QuadPart > 4 * 1024 * 1024) {
        ::CloseHandle(file);
        return false;
    }
    bytes.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD read = 0;
        DWORD const want = static_cast<DWORD>(bytes.size() - offset);
        if (::ReadFile(file, bytes.data() + offset, want, &read, nullptr) == FALSE) {
            ::CloseHandle(file);
            return false;
        }
        if (read == 0) {
            break;
        }
        offset += read;
    }
    bytes.resize(offset);
    ::CloseHandle(file);
    return true;
}

// 读一个文件；不存在时 exists=false 且返回 true。
bool read_file_if_present(std::wstring const& path, std::string& bytes, bool& exists) {
    return read_shared_file(path, bytes, exists);
}

// 轮询日志文件，等到出现某段标记为止。隔离实例在轮询期间一直在跑，所以这是“等到主进程真的
// 走到那一步”的确定性同步点，而不是靠固定 sleep 猜它走没走到。
bool wait_for_log_marker(std::wstring const& log_path, std::string const& marker,
                         unsigned timeout_ms) {
    long long const deadline = tick_ms() + timeout_ms;
    while (tick_ms() < deadline) {
        std::string bytes;
        bool exists = false;
        if (read_file_if_present(log_path, bytes, exists) && exists &&
            bytes.find(marker) != std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

// 断言日志里出现了某个标记；失败时把日志存在性与尾部一并报出来，便于诊断。
void check_log_marker(std::wstring const& log_path, std::wstring const& marker,
                      unsigned timeout_ms) {
    if (wait_for_log_marker(log_path, utf8_from_wide(marker), timeout_ms)) {
        return;
    }
    std::string bytes;
    bool exists = false;
    read_file_if_present(log_path, bytes, exists);
    std::string const tail = bytes.size() > 1500 ? bytes.substr(bytes.size() - 1500) : bytes;
    testing::report_failure("日志里没等到标记「" + testing::to_display(marker) + "」；exists=" +
                            (exists ? "yes" : "no") + "；日志尾部：\n" + tail);
}

// 等到隔离实例的控制窗口真的建出来（= 互斥体已经被它持有）。用例必须在启动任何**客户端**之前
// 先等这一步：否则那个客户端会在实例就绪前抢到互斥体、把自己变成主实例（一条常驻进程），
// 后面的断言全部失去意义。
bool wait_for_control_window(std::wstring const& scope, unsigned timeout_ms) {
    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    long long const deadline = tick_ms() + timeout_ms;
    while (tick_ms() < deadline) {
        if (control_window_exists(class_name)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

// 隔离运行目录：放一份 deskfeed.exe 副本与同目录的假 deskfeed-inject.exe。
//
// 为什么要复制：编排层按“与主进程模块同目录的 deskfeed-inject.exe”找注入器
// （taskbar_supervisor.cpp 的 directory_of(module_self_path())），所以监视器必须与那份**副本**
// 同目录，不能占用构建树里真正的 deskfeed-inject.exe。收尾只删自己复制进去的东西。
class IsolatedRunDirectory {
public:
    ~IsolatedRunDirectory() { remove(); }

    bool create(std::string& error) {
        remove();
        wchar_t base[MAX_PATH]{};
        if (::GetTempPathW(static_cast<DWORD>(std::size(base)), base) == 0) {
            error = "拿不到临时目录";
            return false;
        }
        path_ = std::wstring(base) + L"deskfeed-tests-" +
                std::to_wstring(::GetCurrentProcessId()) + L"-" +
                std::to_wstring(++g_temp_file_counter) + L"-run";
        if (::CreateDirectoryW(path_.c_str(), nullptr) == FALSE) {
            error = "建不了隔离运行目录";
            path_.clear();
            return false;
        }
        return true;
    }

    std::wstring const& path() const { return path_; }

    void remove() {
        if (path_.empty()) {
            return;
        }
        ::DeleteFileW((path_ + L"\\deskfeed.exe").c_str());
        ::DeleteFileW((path_ + L"\\deskfeed-inject.exe").c_str());
        ::DeleteFileW((path_ + L"\\fake-injector.log").c_str());
        ::RemoveDirectoryW(path_.c_str());
        path_.clear();
    }

private:
    std::wstring path_;
};

// 一个活的“生产者进程”替身：真实存在、可以用 SYNCHRONIZE 打开、可以被结束（用来触发绑定退出）。
// 用系统自带的 ping 撑住时间，不引入任何新产物；绝不结束别人的进程。
class DummyProducer {
public:
    ~DummyProducer() { stop(); }

    bool start(std::string& error) {
        stop();
        wchar_t command[] = L"cmd.exe /c ping -n 120 127.0.0.1 > nul";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (::CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                             nullptr, &startup, &info) == FALSE) {
            error = "起不了生产者替身进程";
            return false;
        }
        ::CloseHandle(info.hThread);
        process_ = info.hProcess;
        pid_ = info.dwProcessId;
        return true;
    }

    unsigned long pid() const { return pid_; }

    // 结束替身进程（模拟“生产者退出”）。
    void kill() {
        if (process_ != nullptr && ::WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
            ::TerminateProcess(process_, 0);
            ::WaitForSingleObject(process_, 5000);
        }
    }

    void stop() {
        if (process_ != nullptr) {
            kill();
            ::CloseHandle(process_);
            process_ = nullptr;
            pid_ = 0;
        }
    }

private:
    HANDLE process_ = nullptr;
    unsigned long pid_ = 0;
};


// 隔离实例自己用的临时目录。收尾只删自己写进去的东西。
class TempDirectory {
public:
    ~TempDirectory() { remove(); }

    bool create(std::string& error) {
        remove();
        wchar_t base[MAX_PATH]{};
        if (::GetTempPathW(static_cast<DWORD>(std::size(base)), base) == 0) {
            error = "拿不到临时目录";
            return false;
        }
        path_ = std::wstring(base) + L"deskfeed-tests-" +
                std::to_wstring(::GetCurrentProcessId()) + L"-" +
                std::to_wstring(++g_temp_file_counter) + L"-dir";
        if (::CreateDirectoryW(path_.c_str(), nullptr) == FALSE) {
            error = "建不了临时目录";
            path_.clear();
            return false;
        }
        return true;
    }

    std::wstring const& path() const { return path_; }

    void remove() {
        if (!path_.empty()) {
            ::DeleteFileW((path_ + L"\\settings.ini").c_str());
            ::RemoveDirectoryW(path_.c_str());  // 非空会失败，正好不会误删
            path_.clear();
        }
    }

private:
    std::wstring path_;
};

// 临时给**本进程**设一个环境变量，析构时恢复原值（原来没有就删掉）。
//
// 子进程用 CreateProcessW 的默认行为继承本进程的环境块，所以隔离实例的失败注入点可以这样
// 精确地只作用在这一次 start() 上，不必给命令行加一个生产上也会存在的开关。用例是串行跑的，
// 恢复发生在子进程已经起来之后，不会串到别的用例。
class ScopedEnvironmentVariable {
public:
    ScopedEnvironmentVariable(std::wstring name, std::wstring const& value) : name_(std::move(name)) {
        wchar_t buffer[64]{};
        DWORD const chars =
            ::GetEnvironmentVariableW(name_.c_str(), buffer, static_cast<DWORD>(std::size(buffer)));
        if (chars > 0 && chars < std::size(buffer)) {
            had_old_ = true;
            old_ = std::wstring(buffer, chars);
        }
        ::SetEnvironmentVariableW(name_.c_str(), value.c_str());
    }

    ~ScopedEnvironmentVariable() {
        ::SetEnvironmentVariableW(name_.c_str(), had_old_ ? old_.c_str() : nullptr);
    }

    ScopedEnvironmentVariable(ScopedEnvironmentVariable const&) = delete;
    ScopedEnvironmentVariable& operator=(ScopedEnvironmentVariable const&) = delete;

private:
    std::wstring name_;
    std::wstring old_;
    bool had_old_ = false;
};

// 起一个子进程并持有它的句柄（用来跑真实的 deskfeed.exe）。
class ChildProcess {
public:
    ~ChildProcess() { stop(); }

    bool start(std::wstring const& exe, std::vector<std::wstring> const& args, std::string& error) {
        stop();
        std::wstring command = L"\"" + exe + L"\"";
        for (std::wstring const& arg : args) {
            command += arg.find(L' ') == std::wstring::npos ? (L" " + arg)
                                                            : (L" \"" + arg + L"\"");
        }
        std::vector<wchar_t> mutable_command(command.begin(), command.end());
        mutable_command.push_back(L'\0');

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (::CreateProcessW(exe.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info) == FALSE) {
            error = "起不了子进程：" + utf8_from_wide(exe);
            return false;
        }
        ::CloseHandle(info.hThread);
        process_ = info.hProcess;
        return true;
    }

    bool wait(unsigned timeout_ms) {
        return process_ != nullptr &&
               ::WaitForSingleObject(process_, timeout_ms) == WAIT_OBJECT_0;
    }

    // 已经退出时给出退出码（诊断用）；还在跑时返回 -1。
    long long exit_code() const {
        if (process_ == nullptr || ::WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
            return -1;
        }
        DWORD code = 0;
        ::GetExitCodeProcess(process_, &code);
        return static_cast<long long>(code);
    }

    void stop() {
        if (process_ != nullptr) {
            if (::WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
                ::TerminateProcess(process_, 1);
                ::WaitForSingleObject(process_, 5000);
            }
            ::CloseHandle(process_);
            process_ = nullptr;
        }
    }

private:
    HANDLE process_ = nullptr;
};

// 收掉隔离实例留下的两处痕迹：--state-dir 里的设置文件，以及隔离日志目录里的日志。
// 两处都只在**变空之后**才删目录，所以不会误删别人的东西。
void cleanup_isolated_instance(std::wstring const& scope, std::wstring const& state_dir) {
    if (!state_dir.empty()) {
        ::DeleteFileW((state_dir + L"\\settings.ini").c_str());
        ::RemoveDirectoryW(state_dir.c_str());
    }
    std::wstring const log = deskfeed_log_path(scope);
    if (!log.empty()) {
        ::DeleteFileW(log.c_str());
        std::size_t const slash = log.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            ::RemoveDirectoryW(log.substr(0, slash).c_str());
        }
    }
}

struct ParsedMenuPost {
    std::string stream_id;
    std::string request_id;
    std::string menu;
    std::string item;
    std::string command;
};

bool ascii_token(std::string const& text) {
    if (text.empty() || text.size() > kMaxTokenBytes) {
        return false;
    }
    for (unsigned char const ch : text) {
        bool const ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string require_json_string(JsonValue const& object, char const* name) {
    JsonValue const* field = object.member(name);
    if (field == nullptr || !field->is_string()) {
        testing::report_failure(std::string("菜单 POST 缺字段或类型不对：") + name);
    }
    return field->text;
}

ParsedMenuPost parse_menu_post(std::string const& body) {
    JsonValue parsed;
    std::string error;
    if (!json_parse(body, parsed, error)) {
        testing::report_failure("菜单 POST 不是合法 JSON：" + error);
    }
    if (!parsed.is_object()) {
        testing::report_failure("菜单 POST 根值不是对象");
    }
    JsonValue const* version = parsed.member("version");
    if (version == nullptr || !version->is_number() || version->number_token != "1") {
        testing::report_failure("菜单 POST version 不是 1");
    }
    ParsedMenuPost post;
    post.stream_id = require_json_string(parsed, "streamId");
    post.request_id = require_json_string(parsed, "requestId");
    post.menu = require_json_string(parsed, "menu");
    post.item = require_json_string(parsed, "item");
    post.command = require_json_string(parsed, "command");
    return post;
}

// 严格按当前树里的 command 文本提交点击（与生产回调的行为一致）。
bool send_menu_click(HWND window, std::string const& menu_id, std::string const& item_id,
                     std::string const& command, ControlReply& reply, std::string& error) {
    ControlRequest request;
    request.op = ControlOp::MenuCommand;
    request.sender_pid = ::GetCurrentProcessId();
    request.args = {wide_from_utf8(menu_id), wide_from_utf8(item_id), wide_from_utf8(command)};
    reply = ControlReply::BadRequest;
    return control_send_window(window, request, 3000, reply, error);
}

Menu const* find_frame_menu(Frame const& frame, std::string const& menu_id) {
    for (Menu const& menu : frame.menus) {
        if (menu.id == menu_id) {
            return &menu;
        }
    }
    return nullptr;
}

MenuNode const* find_frame_node(std::vector<MenuNode> const& nodes, std::string const& node_id) {
    for (MenuNode const& node : nodes) {
        if (node.id == node_id) {
            return &node;
        }
        if (MenuNode const* found = find_frame_node(node.children, node_id)) {
            return found;
        }
    }
    return nullptr;
}

MenuNode const* find_frame_node(Frame const& frame, std::string const& menu_id,
                                std::string const& node_id) {
    Menu const* menu = find_frame_menu(frame, menu_id);
    return menu == nullptr ? nullptr : find_frame_node(menu->children, node_id);
}

template <typename Predicate>
bool wait_for_frame(DisplayFrameConsumer const& consumer, Predicate predicate,
                    unsigned timeout_ms, Frame& out) {
    long long const deadline = tick_ms() + timeout_ms;
    for (;;) {
        Frame frame;
        if (consumer.read(frame) && predicate(frame)) {
            out = std::move(frame);
            return true;
        }
        if (tick_ms() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
}

bool attach_frame_consumer(DisplayFrameConsumer& consumer, std::wstring const& scope,
                           unsigned timeout_ms, std::string& error) {
    long long const deadline = tick_ms() + timeout_ms;
    while (tick_ms() < deadline) {
        if (consumer.attach(scope, error)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

bool start_menu_master(ChildProcess& master, std::wstring const& exe, std::wstring const& scope,
                       std::wstring const& state_dir, std::wstring const& data_url,
                       std::wstring const& menu_url, std::string& error) {
    return master.start(exe, {L"--scope", scope, L"--state-dir", state_dir, L"--headless",
                              L"--frame-mailbox", L"--url", data_url, L"--menu-url", menu_url,
                              L"--poll-ms", L"30000", L"--retry-ms", L"30000",
                              L"--timeout-ms", L"5000"}, error);
}

void stop_isolated_master(std::wstring const& exe, std::wstring const& scope, ChildProcess& master,
                          std::string& error) {
    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
}

}  // namespace

TEST(check_report_json_accept_path_is_strict_json) {
    std::string error;
    TempFile file;
    CHECK(file.write(accept_body(), "accept.json", error));

    CheckRun run;
    CHECK(run.start({L"--file", file.path(), L"--report", L"json"}, CheckRun::Stdin::None, L"",
                    error));
    CheckResult result;
    CHECK(run.finish(result, 30000));
    CHECK_EQ(result.exit_code, static_cast<DWORD>(0));
    CHECK_EQ(result.err, std::string(""));

    // 关键断言：多余的那个 `}` 会让严格解析器整份拒绝。退出码本来就是 0，所以只看退出码
    // 永远抓不到这个缺陷。
    deskfeed::JsonValue parsed;
    std::string parse_error;
    CHECK(deskfeed::json_parse(result.out, parsed, parse_error));
    CHECK(parsed.is_object());
    deskfeed::JsonValue const* accept = parsed.member("accept");
    CHECK(accept != nullptr && accept->is_bool() && accept->boolean);
    deskfeed::JsonValue const* kind = parsed.member("kind");
    CHECK(kind != nullptr && kind->is_string());
    CHECK_EQ(kind->text, std::string("none"));
    deskfeed::JsonValue const* items = parsed.member("items");
    CHECK(items != nullptr && items->is_array());
    CHECK_EQ(items->items.size(), static_cast<std::size_t>(1));
}

TEST(check_report_json_ignores_legacy_menus) {
    std::string error;
    TempFile file;
    // 旧数据源仍可能带 menus：检查器按未知字段忽略，报告里不再有 menus 字段。
    std::string const body =
        "{\"version\":1,\"items\":[{\"id\":\"a\",\"label\":\"A\",\"value\":\"V\"}],"
        "\"menus\":[{\"id\":\"m\",\"label\":\"L\",\"children\":["
        "{\"id\":\"n\",\"label\":\"N\",\"command\":\"C\",\"checked\":true,"
        "\"keepOpen\":true}]}]}";
    CHECK(file.write(body, "legacy-menus.json", error));

    CheckRun run;
    CHECK(run.start({L"--file", file.path(), L"--report", L"json"}, CheckRun::Stdin::None, L"",
                    error));
    CheckResult result;
    CHECK(run.finish(result, 30000));
    CHECK_EQ(result.exit_code, static_cast<DWORD>(0));

    deskfeed::JsonValue parsed;
    std::string parse_error;
    CHECK(deskfeed::json_parse(result.out, parsed, parse_error));
    deskfeed::JsonValue const* accept = parsed.member("accept");
    CHECK(accept != nullptr && accept->is_bool() && accept->boolean);
    CHECK(parsed.member("menus") == nullptr);
    deskfeed::JsonValue const* items = parsed.member("items");
    CHECK(items != nullptr && items->items.size() == 1);
}

TEST(check_report_json_reject_path_is_strict_json) {
    std::string error;
    TempFile file;
    CHECK(file.write("{\"version\":2,\"items\":[]}", "reject.json", error));

    CheckRun run;
    CHECK(run.start({L"--file", file.path(), L"--report", L"json"}, CheckRun::Stdin::None, L"",
                    error));
    CheckResult result;
    CHECK(run.finish(result, 30000));
    CHECK_EQ(result.exit_code, static_cast<DWORD>(2));

    deskfeed::JsonValue parsed;
    std::string parse_error;
    CHECK(deskfeed::json_parse(result.out, parsed, parse_error));
    deskfeed::JsonValue const* accept = parsed.member("accept");
    CHECK(accept != nullptr && accept->is_bool() && !accept->boolean);
    deskfeed::JsonValue const* kind = parsed.member("kind");
    CHECK(kind != nullptr && kind->is_string());
    CHECK_EQ(kind->text, std::string("version"));
    CHECK(parsed.member("menus") == nullptr);
}

TEST(check_stdin_accepts_a_pipe) {
    // 程序化调用者（Node / Python 起子进程、任何 `... | deskfeed-check`）给的就是管道。
    // 旧实现把管道写端关闭后的 ERROR_BROKEN_PIPE 当成读取失败，这里必须是 0 且输出可解析。
    std::string error;
    CheckRun run;
    CHECK(run.start({L"--stdin", L"--report", L"json"}, CheckRun::Stdin::Pipe, L"", error));
    CHECK(run.write_stdin(accept_body()));

    CheckResult result;
    CHECK(run.finish(result, 30000));
    CHECK_EQ(result.exit_code, static_cast<DWORD>(0));
    CHECK_EQ(result.err, std::string(""));

    deskfeed::JsonValue parsed;
    std::string parse_error;
    CHECK(deskfeed::json_parse(result.out, parsed, parse_error));
    deskfeed::JsonValue const* accept = parsed.member("accept");
    CHECK(accept != nullptr && accept->is_bool() && accept->boolean);
}

TEST(check_stdin_accepts_a_file_handle) {
    // 另一半：shell 的 `< file` 是文件句柄，不能因为修管道而弄坏它。
    std::string error;
    TempFile file;
    CHECK(file.write(accept_body(), "stdin.json", error));

    CheckRun run;
    CHECK(run.start({L"--stdin", L"--report", L"json"}, CheckRun::Stdin::File, file.path(), error));
    CheckResult result;
    CHECK(run.finish(result, 30000));
    CHECK_EQ(result.exit_code, static_cast<DWORD>(0));

    deskfeed::JsonValue parsed;
    std::string parse_error;
    CHECK(deskfeed::json_parse(result.out, parsed, parse_error));
    deskfeed::JsonValue const* accept = parsed.member("accept");
    CHECK(accept != nullptr && accept->is_bool() && accept->boolean);
}

TEST(master_publishes_frames_into_a_scoped_mailbox) {
    // “主进程 → 显示邮箱”这条 seam 的离线验收：真实 master 进程 + 隔离 scope + 回环 mock。
    // 这正是 --frame-mailbox 存在的理由——不建窗口、不注入、不碰生产命名空间，也能验这条通道。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"mbframe-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", server.url(L"/ok"), L"--poll-ms", L"1000"},
                       error));

    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attached);

    // 启动时 force 发布的那一帧是 waiting；回环取数回来之后必须变成内容帧。
    Frame frame;
    bool got_content = false;
    for (int attempt = 0; attempt < 300 && !got_content; ++attempt) {
        if (consumer.read(frame) && frame.kind == ViewKind::Content && !frame.items.empty()) {
            got_content = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(got_content);
    CHECK_EQ(frame.items.size(), static_cast<std::size_t>(1));
    CHECK_EQ(frame.items[0].id, std::string("cpu"));
    CHECK(!frame.closed);

    // 正常退出走控制通道。master 退出之后 read() 必须拒绝：已经死掉的生产者不再提供可绘制帧。
    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    CHECK(!consumer.producer_running());
    Frame after;
    CHECK(!consumer.read(after));

    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

// 读到一帧的**生产者时刻**（frame.produced_at_ms）——比“用例这边什么时候读到”更接近真实
// 显示面看到它的时刻，也去掉了用例轮询间隔带来的抖动。
long long produced_at_ms(Frame const& frame) { return frame.produced_at_ms; }

// 显示面“已经整体失效”的判据：内容帧要求 alarm（有值且全红）；无内容的帧要求 kind == Error。
bool frame_shows_alarm(Frame const& frame) {
    if (frame.kind == ViewKind::Content) {
        return frame.alarm;
    }
    if (frame.kind == ViewKind::Error) {
        return true;
    }
    return false;
}

// 等到“显示面已经看到整体失效”，返回它被生产出来的时刻；超时报 -1。
long long wait_for_alarm(DisplayFrameConsumer const& consumer, long long timeout_ms) {
    long long const deadline = tick_ms() + timeout_ms;
    Frame frame;
    for (;;) {
        if (consumer.read(frame) && frame_shows_alarm(frame)) {
            return produced_at_ms(frame);
        }
        if (tick_ms() >= deadline) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// 等到第一帧“有条目的内容帧”，返回它被生产出来的时刻；超时报 -1。
long long wait_for_content(DisplayFrameConsumer const& consumer, long long timeout_ms) {
    long long const deadline = tick_ms() + timeout_ms;
    Frame frame;
    for (;;) {
        if (consumer.read(frame) && frame.kind == ViewKind::Content && !frame.items.empty()) {
            return produced_at_ms(frame);
        }
        if (tick_ms() >= deadline) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

TEST(master_publishes_taskbar_screen_config_and_persists_changes) {
    // v2 显示帧里的托盘屏幕配置：设置文件 → 帧；控制通道 SetScreens → 落盘 → 重发帧。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"screens-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const settings_path = state_dir.path() + L"\\settings.ini";
    std::string const settings_bytes =
        "[taskbar]\r\ncomponent=true\r\nscreens=\\\\?\\DISPLAY#TESTA#1#{guid}\r\n";
    {
        HANDLE const file = ::CreateFileW(settings_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(file != INVALID_HANDLE_VALUE);
        DWORD written = 0;
        CHECK(::WriteFile(file, settings_bytes.data(),
                          static_cast<DWORD>(settings_bytes.size()), &written, nullptr) != FALSE);
        CHECK_EQ(written, static_cast<DWORD>(settings_bytes.size()));
        ::CloseHandle(file);
    }

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", server.url(L"/ok"), L"--poll-ms", L"1000"},
                       error));

    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attached);

    Frame frame;
    bool got = false;
    for (int attempt = 0; attempt < 300 && !got; ++attempt) {
        if (consumer.read(frame) && frame.kind == ViewKind::Content) {
            got = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(got);
    CHECK(frame.screens_configured);
    CHECK_EQ(frame.screens.size(), static_cast<std::size_t>(1));
    CHECK_EQ(frame.screens[0], std::string("\\\\?\\DISPLAY#TESTA#1#{guid}"));

    // 控制通道改成另一块屏幕：主进程必须落盘，并重发一帧（health revision 没变）。
    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    HWND const window = control_find_window(class_name);
    CHECK(window != nullptr);
    ControlRequest request;
    request.op = ControlOp::SetScreens;
    request.sender_pid = ::GetCurrentProcessId();
    request.args = {L"\\\\?\\DISPLAY#TESTB#2#{guid}"};
    ControlReply reply = ControlReply::BadRequest;
    CHECK(control_send_window(window, request, 3000, reply, error));
    CHECK(reply == ControlReply::Accepted);

    bool updated = false;
    for (int attempt = 0; attempt < 300 && !updated; ++attempt) {
        if (consumer.read(frame) && frame.screens_configured && frame.screens.size() == 1 &&
            frame.screens[0] == "\\\\?\\DISPLAY#TESTB#2#{guid}") {
            updated = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(updated);

    SettingsFile disk(settings_path);
    std::wstring load_error;
    CHECK(disk.load(load_error));
    std::wstring value;
    CHECK(disk.get(L"taskbar", L"screens", value));
    CHECK_EQ(value, std::wstring(L"\\\\?\\DISPLAY#TESTB#2#{guid}"));

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_publishes_expiry_into_the_mailbox_before_the_next_poll) {
    // 到期是**主进程按绝对时间独立判定**的：一份很快到期的快照被接纳后，显示面必须在到期
    // 那一刻看到整体失效，而不是等下一次轮询把主循环叫醒。
    //
    // 这条用例刻意不查 --inspect：那会往控制窗口投一条消息，等于替主循环“帮它把状态转换泵出来”，
    // 正好掩盖了这里要抓的缺陷。主循环只被到期自己唤醒。
    //
    // 抓的是发布时机，不是 HealthState 的内部标志：帧从邮箱里读出来，读端只认自己看到的那一帧。
    // 轮询给 30 s，所以“下一次轮询”远在到期之后——旧实现（只在循环末尾发布）要等它才会把
    // 到期发布出去，本用例的 1.5 s 上限会立刻失败。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"mbexpire-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", server.url(L"/expires-soon"), L"--poll-ms",
                        L"30000", L"--timeout-ms", L"10000"},
                       error));

    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attached);

    long long const content_produced = wait_for_content(consumer, 15000);
    CHECK(content_produced > 0);  // 首份快照已经被接纳：显示面看到的是有值的内容帧

    Frame content;
    CHECK(consumer.read(content));
    CHECK(content.kind == ViewKind::Content);
    CHECK(!content.alarm);  // 收到时还没到期：这一帧是正常色

    long long const alarm_produced = wait_for_alarm(consumer, 4000);
    CHECK(alarm_produced > 0);  // 到期必须被发布出来，而不是只在内存里翻了标志
    CHECK(alarm_produced - content_produced <= 1500);

    Frame alarm;
    CHECK(consumer.read(alarm));
    CHECK(frame_shows_alarm(alarm));
    CHECK_EQ(alarm.items.size(), content.items.size());  // 有效期到期不清内容：保留值、整体染红

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));

    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_publishes_the_fetch_timeout_into_the_mailbox_before_the_retry) {
    // 整次取数的墙钟截止由主进程守。这里验的是截止失败之后**有界**地到达显示面，以及
    // “从没取到过数 ⇒ 红色 ERROR + timeout”这一条语义。
    //
    // 说清楚它的边界：这条用例**不**区分“阻塞等待之前发布”与“循环末尾发布”。挂在目标进程里的
    // 取数线程结束时会让主循环的 MsgWaitForMultipleObjects 立刻返回，两次发布因此落在同一轮里。
    // 真正能抓住发布时机的是那条到期用例（到期之后没有别的句柄会叫醒主循环）。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"mbtimeout-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", server.url(L"/hang"), L"--poll-ms", L"30000",
                        L"--retry-ms", L"10000", L"--timeout-ms", L"800"},
                       error));

    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attached);

    // 启动时那帧是 waiting（没有配置好之前不露空窗）；挂着的请求到点之后必须变成整体失效。
    // 计时全部落在帧自己的墙钟域（produced_at_ms），不拿单调时钟去减：两者不能换算。
    long long const started_wall = unix_ms();
    long long const alarm_produced = wait_for_alarm(consumer, 6000);
    CHECK(alarm_produced > 0);
    // 子进程启动、800 ms 预算、再加上进程启动与用例轮询的余量。
    if (alarm_produced - started_wall > 3000) {
        testing::report_failure("timeout alarm took " + std::to_string(alarm_produced - started_wall) +
                                " ms to reach the mailbox (budget was 800 ms)");
    }

    Frame alarm;
    CHECK(consumer.read(alarm));
    CHECK(alarm.kind == ViewKind::Error);  // 从没取到过数：没有可保留的值，显示红 ERROR
    CHECK(alarm.failure == FailureKind::Timeout);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));

    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_keeps_publishing_during_a_nested_modal_dispatch) {
    // 右键菜单的 TrackPopupMenu 会在主进程线程上开一个**嵌套模态循环**：主循环那一次
    // PeekMessage 在这期间根本跑不到。这条用例就把那个情形复现出来——自己起一个模态派发循环，
    // 持续把消息派发给主进程的控制窗口。
    //
    // 要证两件事，都是 W4 里真实存在的缺陷：
    //   1) 取数结果不能丢。旧实现是 PostMessage 一个 new 出来的指针，模态循环里落到
    //      DefWindowProc 上就被静默吞掉（结果丢失 + 内存泄漏）。现在结果在有界队列里，
    //      窗口过程/心跳把它取走，所以“有值的内容帧”必须仍然出现。
    //   2) 到期不能被推迟。模态期间主循环不转，只有心跳那条 WM_TIMER 还能推进状态机；
    //      所以整体失效必须在有界时间内被发布出来。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"mbmodal-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", server.url(L"/expires-soon"), L"--poll-ms",
                        L"30000", L"--timeout-ms", L"10000"},
                       error));

    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attached);

    // 模态派发循环：1.3 s（快照 TTL 是 0.8 s，留 0.5 s 余量），每次取一条消息就派发给主进程的
    // 控制窗口（TrackPopupMenu 内部就是这种节奏）。取数结果与心跳都在这个窗口里被处理。
    long long const started_wall = unix_ms();
    long long const modal_deadline = tick_ms() + 1300;
    long long content_produced = 0;
    long long alarm_produced = 0;
    while (tick_ms() < modal_deadline) {
        MSG message{};
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
        Frame frame;
        if (consumer.read(frame)) {
            if (content_produced == 0 && frame.kind == ViewKind::Content && !frame.items.empty() &&
                !frame.alarm) {
                content_produced = produced_at_ms(frame);
            }
            if (alarm_produced == 0 && frame_shows_alarm(frame)) {
                alarm_produced = produced_at_ms(frame);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // 结果没丢：模态期间仍然拿到了内容帧。
    CHECK(content_produced > 0);
    // 到期没被推迟：整体失效在有界时间内发布出来了（模态循环只有 1.3 秒，之后主循环恢复，
    // 所以这条断言真正证明的是“模态期间也在推进”，而不是“模态结束后补上”）。
    CHECK(alarm_produced > 0);
    CHECK(alarm_produced - content_produced <= 2500);
    CHECK(alarm_produced - started_wall <= 4000);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));

    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_publishes_a_start_job_failure_into_the_mailbox_before_the_wait) {
    // start_job() 自己也会当场改显示模型：CreateThread 失败时它立刻 apply_failure(Internal)。
    // 这次改动同样必须在阻塞等待**之前**发布出去，否则显示面会继续显示 waiting，直到下一个
    // 轮询点或别的消息把主循环叫醒。
    //
    // 失败是注入的：真实 CreateThread 几乎不会失败，所以这里用只在隔离实例里生效的开关
    // （scope 非空 + DESKFEED_TEST_FAIL_FETCH_THREAD=1）让 start_job() 走**同一条**收尾路径。
    // 生产实例的 scope 恒为空，这个开关在生产上打不开。
    //
    // 重试给 10 s：一旦这次失败没有被及时发布，下一件能叫醒主循环的事就是 10 s 之后的重试，
    // 用例的 3 s 上限会立刻失败。所以这条用例真的咬住“发布在阻塞等待之前”。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"mbfailthread-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    {
        ScopedEnvironmentVariable const failpoint(L"DESKFEED_TEST_FAIL_FETCH_THREAD", L"1");
        CHECK(master.start(exe,
                           {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                            L"--frame-mailbox", L"--url", server.url(L"/ok"), L"--poll-ms", L"1000",
                            L"--retry-ms", L"10000", L"--timeout-ms", L"3000"},
                           error));
    }
    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!attached) {
        bool const exited = master.wait(0);
        testing::report_failure("attach failed: " + error + "; master exited=" +
                                (exited ? "yes" : "no") + "; map=" +
                                utf8_from_wide(display_frame_map_name(scope)));
    }
    CHECK(attached);

    long long const started_wall = unix_ms();
    long long const alarm_produced = wait_for_alarm(consumer, 6000);
    if (alarm_produced <= 0) {
        bool const exited = master.wait(0);
        testing::report_failure("no alarm frame in 6 s; master exited=" +
                                std::string(exited ? "yes" : "no") + "; producer_running=" +
                                std::string(consumer.producer_running() ? "yes" : "no"));
    }
    if (alarm_produced - started_wall > 3000) {
        testing::report_failure("start_job failure took " +
                                std::to_string(alarm_produced - started_wall) +
                                " ms to reach the mailbox (retry was 10000 ms)");
    }

    Frame alarm;
    CHECK(consumer.read(alarm));
    CHECK(alarm.kind == ViewKind::Error);
    CHECK(alarm.failure == FailureKind::Internal);
    CHECK(alarm.reason.find("无法启动取数线程") != std::string::npos);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));

    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

// ---- “先仲裁后副作用”与显示面的建立时机 --------------------------------------
//
// 契约要求：首份命令被拒绝时，这个进程除了一个控制窗口和一行日志之外什么都不该留下。
// 显示面（显示邮箱、悬浮窗、任务栏编排）只在首份状态**被接受之后**才建立
// （见 Master::start_display_face）。下面几条就是这条时序的门禁：全部在 --headless 下跑，
// 不建窗口、不注入、绝不碰生产命名空间。

TEST(master_rejects_an_invalid_first_command_without_creating_a_display_face) {
    std::string error;
    std::wstring const scope = L"noeffect-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    // ftp:// 不是 http/https：apply_command 的第一步（地址校验）就拒绝整条命令。
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", L"ftp://example.invalid/feed"},
                       error));
    CHECK(master.wait(15000));
    CHECK_EQ(master.exit_code(), static_cast<long long>(6));

    // 命令被拒绝 ⇒ 显示邮箱一个都不该建。显式要求了 --frame-mailbox 也没用：拒绝发生在
    // 建显示面之前。这条断言就是修掉“先建邮箱、再校验首份命令”那个副作用窗口的可验证形式。
    DisplayFrameConsumer consumer;
    CHECK(!consumer.attach(scope, error));

    // 也不该碰磁盘：整条命令被拒，设置文件必须原样不存在。
    CHECK(::GetFileAttributesW((state_dir.path() + L"\\settings.ini").c_str()) ==
          INVALID_FILE_ATTRIBUTES);

    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_starts_from_the_saved_url_without_arguments) {
    // 无参数启动：用保存的地址独立运行。它同样要在**状态被接受之后**才建显示面，
    // 而且要有真实读数——这是“缓存下来的地址也能起一份可用的显示面”的门禁。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"cachedurl-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const settings_path = state_dir.path() + L"\\settings.ini";
    std::string const settings = "[source]\r\nurl=" + utf8_from_wide(server.url(L"/ok")) +
                                 "\r\npoll_ms=1000\r\n";
    std::wstring file_error;
    CHECK(write_file_bytes(settings_path, settings, file_error));

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox"},
                       error));

    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attached);

    Frame frame;
    bool got_content = false;
    for (int attempt = 0; attempt < 300 && !got_content; ++attempt) {
        if (consumer.read(frame) && frame.kind == ViewKind::Content && !frame.items.empty()) {
            got_content = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(got_content);
    CHECK_EQ(frame.items[0].id, std::string("cpu"));

    // 保存的地址没有被改写（无参数启动不该动配置）。
    std::string written;
    bool exists = false;
    CHECK(read_file_bytes(settings_path, written, exists, file_error));
    CHECK(exists);
    CHECK(written.find(utf8_from_wide(server.url(L"/ok"))) != std::string::npos);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_headless_without_the_flag_creates_no_display_face) {
    // --headless 是“本次运行不碰界面、不碰任务栏”。它**不**建显示邮箱：没有负载会去读它，
    // 建一块生产命名的共享内存只是白留副作用。要这条 seam 必须显式 --frame-mailbox。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"headlessface-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--url", server.url(L"/ok"), L"--poll-ms", L"1000"},
                       error));

    // 给它一段真实运行时间：如果它会建邮箱，这段时间足够建起来了。
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    DisplayFrameConsumer consumer;
    CHECK(!consumer.attach(scope, error));

    // 但没有显示面不等于没在运行：实例照常取数、照常应答控制通道。
    CHECK_EQ(master.exit_code(), static_cast<long long>(-1));  // 还在跑
    ChildProcess inspect;
    CHECK(inspect.start(exe, {L"--scope", scope, L"--inspect"}, error));
    CHECK(inspect.wait(15000));
    CHECK_EQ(inspect.exit_code(), static_cast<long long>(0));

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_reports_a_fetch_result_that_could_not_be_queued) {
    // 工作线程拿不到结果通道时（队列拒绝 / 已经停止接受 / 线程内异常），主进程必须**立刻**
    // 按内部失败收尾，而不是干等整次取数的墙钟预算。注入点只在隔离实例里生效。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"noqueue-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    ScopedEnvironmentVariable const refuse_outcome(L"DESKFEED_TEST_REFUSE_OUTCOME", L"1");
    ChildProcess master;
    // 轮询与预算都放大到 30 s：这样“帧很快就变成整体失效”的原因只能是入队失败这条路，
    // 不可能是预算到点或正常轮询结果。
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", server.url(L"/ok"), L"--poll-ms", L"30000",
                        L"--timeout-ms", L"30000"},
                       error));

    DisplayFrameConsumer consumer;
    bool attached = false;
    for (int attempt = 0; attempt < 300 && !attached; ++attempt) {
        if (consumer.attach(scope, error)) {
            attached = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attached);

    Frame frame;
    bool got_failure = false;
    long long const deadline = tick_ms() + 6000;
    while (tick_ms() < deadline) {
        if (consumer.read(frame) && frame.kind == ViewKind::Error &&
            frame.failure == FailureKind::Internal) {
            got_failure = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(got_failure);
    CHECK(frame.kind == ViewKind::Error);
    CHECK(frame.failure == FailureKind::Internal);
    CHECK(frame.reason.find("取数结果没能交回主进程") != std::string::npos);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_refuses_the_explicit_mailbox_when_the_ready_name_is_taken) {
    // 显式要求的显示邮箱建不起来时，必须**当场失败**：静默继续会让离线验收“跑通了但什么也没验”。
    // 这里不用任何测试注入点——用一个名字冲突的真实内核对象把它逼出来：Windows 的命名对象共用
    // 一个命名空间，CreateEventW 遇到同名但**类型不同**的对象会失败，而生产者是先建就绪事件、
    // 再建共享内存（见 display/mailbox.cpp），所以占住就绪事件的名字就足够。
    std::string error;
    std::wstring const scope = L"mboxclash-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));

    std::wstring const ready_name = deskfeed::display_frame_ready_name(scope);
    HANDLE const blocker = ::CreateMutexW(nullptr, FALSE, ready_name.c_str());
    CHECK(blocker != nullptr);

    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--frame-mailbox", L"--url", L"http://127.0.0.1:1/never"},
                       error));
    CHECK(master.wait(15000));
    CHECK_EQ(master.exit_code(), static_cast<long long>(7));

    // 失败路径也不能留下半个显示面。
    DisplayFrameConsumer consumer;
    CHECK(!consumer.attach(scope, error));

    ::CloseHandle(blocker);
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_without_a_display_mailbox_never_touches_the_injector) {
    // 生产路径的“显示邮箱建不起来 ⇒ 一个注入动作都不发”端到端用例。
    //
    // 邮箱失败是**真的**制造出来的：就绪事件名被一个异类型内核对象占住（Windows 命名对象共用
    // 一个命名空间）。生产者先建就绪事件、再建共享内存，所以占住它就足够，不需要任何测试注入点。
    //
    // 用 --hidden（**不是** --headless）：这样 taskbar_wanted 为真，才会真的去建生产邮箱；
    // 窗口建出来但从不显示，所以不会出现可见窗口或光标。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"mboxmissing-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    IsolatedRunDirectory run_dir;
    CHECK(run_dir.create(error));

    // 把主进程与假注入器复制到同一个隔离目录：编排层按“与主进程同目录的 deskfeed-inject.exe”
    // 找注入器，所以监视器必须与那份副本同目录，绝不能占用构建树里真正的注入器。
    std::wstring const copied_master = run_dir.path() + L"\\deskfeed.exe";
    std::wstring const copied_injector = run_dir.path() + L"\\deskfeed-inject.exe";
    std::wstring copy_error;
    CHECK(copy_file(master_executable_path(), copied_master, copy_error));
    if (!copy_file(fake_injector_path(), copied_injector, copy_error)) {
        testing::report_failure(
            "复制假注入器失败（deskfeed-fake-injector 是否已经构建？）：" +
            testing::to_display(copy_error));
    }
    std::wstring const spy_log = run_dir.path() + L"\\fake-injector.log";
    ScopedEnvironmentVariable const spy_log_env(L"DESKFEED_FAKE_LOG", spy_log);

    std::wstring const ready_name = deskfeed::display_frame_ready_name(scope);
    HANDLE const blocker = ::CreateMutexW(nullptr, FALSE, ready_name.c_str());
    CHECK(blocker != nullptr);

    ChildProcess master;
    CHECK(master.start(copied_master,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--hidden",
                        L"--url", server.url(L"/ok"), L"--poll-ms", L"1000"},
                       error));
    CHECK(wait_for_control_window(scope, 10000));

    // 悬浮窗真的建出来了（--hidden 只控制显示，不阻止建窗），而且不可见。
    std::wstring const widget_class = scoped_name(L"DeskFeedWidget", scope);
    HWND widget = nullptr;
    for (int attempt = 0; attempt < 300 && widget == nullptr; ++attempt) {
        widget = ::FindWindowW(widget_class.c_str(), nullptr);
        if (widget == nullptr) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    CHECK(widget != nullptr);
    CHECK(!::IsWindowVisible(widget));

    // 取数照常：邮箱失败只影响任务栏那条显示面，不拦取数。
    std::wstring const log_path = deskfeed_log_path(scope);
    check_log_marker(log_path, L"fetch: 成功", 8000);

    // 生产分支确实走到了（不是“碰巧没建邮箱”）。
    check_log_marker(log_path, L"没有显示邮箱", 5000);

    // 实例仍在运行、还能应答控制通道。
    CHECK_EQ(master.exit_code(), -1LL);
    ChildProcess inspect;
    CHECK(inspect.start(copied_master, {L"--scope", scope, L"--inspect"}, error));
    CHECK(inspect.wait(15000));
    CHECK_EQ(inspect.exit_code(), 0LL);

    // 一个注入动作都没有：假注入器一次都没被 spawn（它连日志文件都没建出来）。
    std::string spy_bytes;
    bool spy_exists = false;
    CHECK(read_file_if_present(spy_log, spy_bytes, spy_exists));
    CHECK(!spy_exists);

    ChildProcess quit;
    CHECK(quit.start(copied_master, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));

    ::CloseHandle(blocker);
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_keeps_the_new_binding_when_a_conditional_quit_is_still_pending) {
    // `--quit-if-bound` 只应退出“当时那个绑定”。判定发生在窗口过程里、动作却要等消息被消费，
    // 中间可以有一次新接管。这里用测试注入点把**已投递**的退出消息延迟消费（只对 scope + headless
    // 生效），在“已投递、尚未生效”的确定窗口里提交一次新接管：
    //   * 条件退出此时**还没有**置 closing_，所以新接管必须被接受；
    //   * 到期的条件退出必须被丢弃，实例继续服务新绑定（契约：被新生产者接管则不退出）。
    // 去掉“退出消息带代次 + 消费时重核验”后，这条用例会红：实例会退出，或丢弃日志不会出现。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"quitpend-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    DummyProducer first;
    CHECK(first.start(error));
    DummyProducer second;
    CHECK(second.start(error));

    ChildProcess master;
    {
        // 延期窗口只需覆盖一次“新接管”子进程的启动 + IPC（实测百毫秒级），不必留到 4 s：
        // 用例等的是“条件退出到期”的那两行日志，不是一段死等。
        ScopedEnvironmentVariable const defer(L"DESKFEED_TEST_DEFER_QUIT_MS", L"1200");
        CHECK(master.start(exe,
                           {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                            L"--url", server.url(L"/ok"), L"--poll-ms", L"30000", L"--timeout-ms",
                            L"10000"},
                           error));
    }
    CHECK(wait_for_control_window(scope, 10000));

    std::wstring const log_path = deskfeed_log_path(scope);

    ChildProcess bind;
    CHECK(bind.start(exe,
                     {L"--scope", scope, L"--url", server.url(L"/ok"), L"--pid",
                      std::to_wstring(first.pid())},
                     error));
    CHECK(bind.wait(15000));
    CHECK_EQ(bind.exit_code(), 0LL);
    check_log_marker(log_path, L"绑定生产者 PID", 5000);

    ChildProcess quit_if_bound;
    CHECK(quit_if_bound.start(
        exe, {L"--scope", scope, L"--quit-if-bound", std::to_wstring(first.pid())}, error));
    CHECK(quit_if_bound.wait(15000));
    CHECK_EQ(quit_if_bound.exit_code(), 0LL);
    // 同步点：主进程已经把这条条件退出投递进延迟队列。
    check_log_marker(log_path, L"延迟消费退出消息", 5000);

    ChildProcess takeover;
    CHECK(takeover.start(exe,
                         {L"--scope", scope, L"--url", server.url(L"/ok"), L"--pid",
                          std::to_wstring(second.pid())},
                         error));
    CHECK(takeover.wait(15000));
    CHECK_EQ(takeover.exit_code(), 0LL);

    // 等到期的条件退出被丢弃（延迟队列由心跳推进，最多再多一个心跳周期）。这条日志就是
    // “到期并已被丢弃”的机械证据，不需要先睡死一段固定时间。
    check_log_marker(log_path, L"丢弃已被新绑定取代的条件退出", 8000);
    CHECK_EQ(master.exit_code(), -1LL);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_keeps_the_new_binding_when_the_old_producer_exit_is_still_pending) {
    // 旧生产者退出走的是同一条条件退出路径（on_binding_exit），也必须能被随后到达的新接管取消。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"bindingpend-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    DummyProducer first;
    CHECK(first.start(error));
    DummyProducer second;
    CHECK(second.start(error));

    ChildProcess master;
    {
        ScopedEnvironmentVariable const defer(L"DESKFEED_TEST_DEFER_QUIT_MS", L"1200");
        CHECK(master.start(exe,
                           {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                            L"--url", server.url(L"/ok"), L"--poll-ms", L"30000", L"--timeout-ms",
                            L"10000"},
                           error));
    }
    CHECK(wait_for_control_window(scope, 10000));

    std::wstring const log_path = deskfeed_log_path(scope);

    ChildProcess bind;
    CHECK(bind.start(exe,
                     {L"--scope", scope, L"--url", server.url(L"/ok"), L"--pid",
                      std::to_wstring(first.pid())},
                     error));
    CHECK(bind.wait(15000));
    CHECK_EQ(bind.exit_code(), 0LL);
    check_log_marker(log_path, L"绑定生产者 PID", 5000);

    // 旧生产者退出：等待线程投递退出回调，主进程据此投递一条**带代次**的退出消息（被延迟消费）。
    first.kill();
    check_log_marker(log_path, L"延迟消费退出消息", 8000);

    ChildProcess takeover;
    CHECK(takeover.start(exe,
                         {L"--scope", scope, L"--url", server.url(L"/ok"), L"--pid",
                          std::to_wstring(second.pid())},
                         error));
    CHECK(takeover.wait(15000));
    CHECK_EQ(takeover.exit_code(), 0LL);

    // 等日志证明“到期的条件退出已被丢弃”，而不是先睡死一段固定时间。
    check_log_marker(log_path, L"丢弃已被新绑定取代的条件退出", 8000);
    CHECK_EQ(master.exit_code(), -1LL);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_rejects_a_takeover_after_an_unconditional_quit_was_queued) {
    // 无条件退出（`--quit`）在**返回接受之前**就置 closing_：随后到达的接管必须被拒（exit 6），
    // 不能拿到一个“已接受”的假确认、然后实例马上消失。条件退出是另一种语义（允许被新绑定取消），
    // 这里验的就是两者的区分。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"closingguard-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    DummyProducer producer;
    CHECK(producer.start(error));

    ChildProcess master;
    {
        ScopedEnvironmentVariable const defer(L"DESKFEED_TEST_DEFER_QUIT_MS", L"1200");
        CHECK(master.start(exe,
                           {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                            L"--url", server.url(L"/ok"), L"--poll-ms", L"30000", L"--timeout-ms",
                            L"10000"},
                           error));
    }
    CHECK(wait_for_control_window(scope, 10000));
    std::wstring const log_path = deskfeed_log_path(scope);

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK_EQ(quit.exit_code(), 0LL);

    // 退出已排定（消息被延迟消费，但 closing_ 在确认之前就置上了）。
    ChildProcess takeover;
    CHECK(takeover.start(exe,
                         {L"--scope", scope, L"--url", server.url(L"/ok"), L"--pid",
                          std::to_wstring(producer.pid())},
                         error));
    CHECK(takeover.wait(15000));
    CHECK_EQ(takeover.exit_code(), 6LL);
    check_log_marker(log_path, L"拒绝新的接管", 5000);

    CHECK(master.wait(15000));
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_waits_for_the_actual_exit_only_when_asked) {
    // `--wait-exit-ms`：确认被接受后还要等到实例进程**真的退出**。用延迟注入点把“退出被消费”
    // 推迟约 0.8 s（远大于一次 IPC 往返）：带等待的客户端必须活到那之后才返回；不带等待
    // （缺省 0）时只等 IPC 确认。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"waitexit-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    ChildProcess master;
    {
        ScopedEnvironmentVariable const defer(L"DESKFEED_TEST_DEFER_QUIT_MS", L"800");
        CHECK(master.start(exe,
                           {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                            L"--url", server.url(L"/ok"), L"--poll-ms", L"30000", L"--timeout-ms",
                            L"10000"},
                           error));
    }
    CHECK(wait_for_control_window(scope, 10000));

    ChildProcess quit;
    long long const started = tick_ms();
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit", L"--wait-exit-ms", L"10000"}, error));
    CHECK(quit.wait(20000));
    long long const elapsed = tick_ms() - started;
    CHECK_EQ(quit.exit_code(), 0LL);
    // 退出被延迟了约 0.8 s 才被消费，所以“等到实例真的退出”的客户端至少也要活到那之后。
    CHECK(elapsed >= 600);
    CHECK(master.wait(15000));
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_does_not_wait_when_a_conditional_quit_does_not_match) {
    // 没有匹配的绑定：`--quit-if-bound` 报 NotBound（成功返回、什么都不做）。即使给了很大的
    // `--wait-exit-ms`，也必须立刻返回，绝不能错误地等一个根本不会退出的实例。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"notboundwait-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--url", server.url(L"/ok"), L"--poll-ms", L"30000", L"--timeout-ms",
                        L"10000"},
                       error));
    CHECK(wait_for_control_window(scope, 10000));

    ChildProcess not_bound;
    long long const started = tick_ms();
    CHECK(not_bound.start(
        exe, {L"--scope", scope, L"--quit-if-bound", L"999999", L"--wait-exit-ms", L"60000"},
        error));
    CHECK(not_bound.wait(10000));
    long long const elapsed = tick_ms() - started;
    CHECK_EQ(not_bound.exit_code(), 0LL);
    CHECK(elapsed < 5000);
    CHECK_EQ(master.exit_code(), -1LL);  // 实例不受影响

    ChildProcess quit;
    CHECK(quit.start(exe, {L"--scope", scope, L"--quit"}, error));
    CHECK(quit.wait(15000));
    CHECK(master.wait(15000));
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_does_not_send_a_quit_it_cannot_confirm) {
    // `--wait-exit-ms` 的核心纪律：**只有**真的拿到实例进程的 SYNCHRONIZE 句柄、并等它真的
    // 触发过，才返回 0。拿不到句柄时 fail closed：返回 5（不确定）并且**不发送 IPC**——
    // 绝不能退化成“只等确认的 0”，那会让调用方把 ACK 当成“实例已经退出”。
    //
    // 句柄拿不到这件事用隔离实例的注入点确定性地制造出来（模拟 OpenProcess 失败）。
    LoopbackServer server;
    std::string error;
    CHECK(server.start(error));

    std::wstring const scope = L"failclosed-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();

    DummyProducer producer;
    CHECK(producer.start(error));

    ChildProcess master;
    CHECK(master.start(exe,
                       {L"--scope", scope, L"--state-dir", state_dir.path(), L"--headless",
                        L"--url", server.url(L"/ok"), L"--poll-ms", L"30000", L"--timeout-ms",
                        L"10000"},
                       error));
    CHECK(wait_for_control_window(scope, 10000));

    std::wstring const log_path = deskfeed_log_path(scope);

    ChildProcess bind;
    CHECK(bind.start(exe,
                     {L"--scope", scope, L"--url", server.url(L"/ok"), L"--pid",
                      std::to_wstring(producer.pid())},
                     error));
    CHECK(bind.wait(15000));
    CHECK_EQ(bind.exit_code(), 0LL);
    check_log_marker(log_path, L"绑定生产者 PID", 5000);

    // 拿不到句柄：必须 exit 5，而且一个字节的 IPC 都没发出去（实例不受影响、还绑着）。
    {
        ScopedEnvironmentVariable const no_handle(L"DESKFEED_TEST_FAIL_WAIT_HANDLE", L"1");
        ChildProcess blocked;
        CHECK(blocked.start(exe,
                            {L"--scope", scope, L"--quit-if-bound",
                             std::to_wstring(producer.pid()), L"--wait-exit-ms", L"60000"},
                            error));
        CHECK(blocked.wait(15000));
        CHECK_EQ(blocked.exit_code(), 5LL);
    }
    CHECK_EQ(master.exit_code(), -1LL);  // 实例没有被“已接受然后等着”的假路径影响

    // 对照组：能拿到句柄时同一条命令被接受，并且等到实例真的退出才返回 0。
    ChildProcess confirmed;
    CHECK(confirmed.start(exe,
                          {L"--scope", scope, L"--quit-if-bound",
                           std::to_wstring(producer.pid()), L"--wait-exit-ms", L"60000"},
                          error));
    CHECK(confirmed.wait(20000));
    CHECK_EQ(confirmed.exit_code(), 0LL);
    CHECK(master.wait(15000));  // 实例真的退出了

    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_menu_sse_click_receipt_and_no_snapshot_fetch) {
    // 真实隔离实例 + 回环菜单源：菜单树只走 SSE，指令只 POST 到菜单地址，回执只来自原连接；
    // 点击不触发任何读数补取，过期/重复事件被丢弃，调用方带来的旧 command 与当前树不一致必须拒绝。
    LoopbackServer data_server;
    MenuSourceServer menu_server;
    std::string error;
    CHECK(data_server.start(error));
    CHECK(menu_server.start(error));

    std::string const command0 = R"(click-0 "quoted" & 中文)";
    std::string const menus_v1 = R"json([{"id":"menu-root","label":"示例菜单","children":[{"id":"node-0","label":"选项零","command":"click-0 \"quoted\" & 中文"},{"id":"node-1","label":"选项一","command":"click-1","keepOpen":true},{"id":"node-2","label":"选项二","command":"click-2"}]}])json";
    std::string const menus_v2 = R"json([{"id":"menu-root","label":"示例菜单","children":[{"id":"node-0","label":"选项零","command":"click-0 \"quoted\" & 中文","checked":true},{"id":"node-1","label":"选项一","command":"click-1","keepOpen":true},{"id":"node-2","label":"选项二","command":"click-2"}]}])json";
    std::string const menus_stale = R"json([{"id":"menu-root","label":"示例菜单","children":[{"id":"node-0","label":"选项零","command":"click-0 \"quoted\" & 中文","checked":false},{"id":"node-1","label":"选项一","command":"click-1","keepOpen":true},{"id":"node-2","label":"选项二","command":"click-2"}]}])json";
    std::string const command_v2 = "click-0-v2";
    std::string const menus_v3 = R"json([{"id":"menu-root","label":"示例菜单","children":[{"id":"node-0","label":"选项零（新）","command":"click-0-v2","checked":true},{"id":"node-1","label":"选项一","command":"click-1","keepOpen":true},{"id":"node-2","label":"选项二","command":"click-2"}]}])json";
    menu_server.set_menus(menus_v1);
    std::wstring const menu_path = L"/menu?token=a%20b";

    std::wstring const scope = L"menusrc-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(start_menu_master(master, exe, scope, state_dir.path(), data_server.url(L"/ok"),
                            menu_server.url(menu_path), error));
    CHECK(wait_for_control_window(scope, 10000));

    DisplayFrameConsumer consumer;
    CHECK(attach_frame_consumer(consumer, scope, 5000, error));
    Frame frame;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "menu-root", "node-0");
            return node != nullptr && node->enabled && f.kind == ViewKind::Content && !f.items.empty();
        },
        8000, frame));

    CHECK(menu_server.wait_for_get(1, 3000));
    {
        std::vector<MenuSourceServer::Record> const records = menu_server.records();
        bool saw_get = false;
        for (MenuSourceServer::Record const& record : records) {
            if (record.method == "GET") {
                saw_get = true;
                CHECK_EQ(record.path, std::string("/menu?token=a%20b"));
                CHECK(record.accept.find("text/event-stream") != std::string::npos);
            }
        }
        CHECK(saw_get);
    }
    CHECK_EQ(data_server.request_count(), 1);
    CHECK_EQ(menu_server.post_count(), 0);

    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    HWND const window = control_find_window(class_name);
    CHECK(window != nullptr);
    ControlReply reply = ControlReply::BadRequest;
    CHECK(send_menu_click(window, "menu-root", "node-0", command0, reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(1, 5000));

    std::string first_request_id;
    {
        std::vector<std::string> const bodies = menu_server.post_bodies();
        CHECK_EQ(bodies.size(), static_cast<std::size_t>(1));
        ParsedMenuPost const post = parse_menu_post(bodies[0]);
        CHECK(ascii_token(post.request_id));
        CHECK_EQ(post.stream_id, menu_server.active_stream_id());
        CHECK_EQ(post.menu, std::string("menu-root"));
        CHECK_EQ(post.item, std::string("node-0"));
        CHECK_EQ(post.command, command0);
        first_request_id = post.request_id;
        std::vector<MenuSourceServer::Record> const records = menu_server.records();
        bool saw_post = false;
        for (MenuSourceServer::Record const& record : records) {
            if (record.method == "POST") {
                saw_post = true;
                CHECK_EQ(record.path, std::string("/menu?token=a%20b"));
                CHECK(record.content_type.find("application/json") != std::string::npos);
            }
        }
        CHECK(saw_post);
    }

    // pending 只有结果到达才解除：期间该项置灰，勾选不乐观翻转。
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node0 = find_frame_node(f, "menu-root", "node-0");
            MenuNode const* node1 = find_frame_node(f, "menu-root", "node-1");
            return node0 != nullptr && !node0->enabled && !node0->checked && node1 != nullptr &&
                   node1->enabled;
        },
        5000, frame));
    std::wstring const log_path = deskfeed_log_path(scope);
    check_log_marker(log_path, L"生产端已接收指令（HTTP 202", 5000);

    // 同一项 pending 期间再次点击必须拒绝，不产生第二个 POST。
    CHECK(send_menu_click(window, "menu-root", "node-0", command0, reply, error));
    CHECK(reply == ControlReply::Rejected);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(menu_server.post_count(), 1);

    // 菜单变化先到完整树，再到结果：勾选只来自菜单树，结果只解除 pending。
    CHECK(menu_server.publish_snapshot(menus_v2, 1));
    CHECK(menu_server.publish_result(first_request_id, "committed", 1));
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node0 = find_frame_node(f, "menu-root", "node-0");
            return node0 != nullptr && node0->enabled && node0->checked;
        },
        5000, frame));
    check_log_marker(log_path, L"完成（committed", 3000);

    // 重复/过期 revision 的整树替换必须丢弃，不能被旧值改回去。
    CHECK(menu_server.publish_snapshot(menus_stale, 1));
    check_log_marker(log_path, L"丢弃重复或旧 revision", 3000);
    Frame latest;
    CHECK(wait_for_frame(consumer, [](Frame const& f) { return f.menus.size() == 1; }, 1000,
                         latest));
    CHECK(find_frame_node(latest, "menu-root", "node-0") != nullptr &&
          find_frame_node(latest, "menu-root", "node-0")->checked);
    // 没有对应 pending 的过期结果同理忽略。
    CHECK(menu_server.publish_result("req_0_999", "committed", 9));
    check_log_marker(log_path, L"忽略没有对应 pending 的执行结果", 3000);

    // 生产端更新同一叶子的指令后，调用方还拿旧 command 点击必须整条拒绝。
    CHECK(menu_server.publish_snapshot(menus_v3, 2));
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node0 = find_frame_node(f, "menu-root", "node-0");
            return node0 != nullptr && node0->command == "click-0-v2";
        },
        5000, frame));
    CHECK(send_menu_click(window, "menu-root", "node-0", command0, reply, error));
    CHECK(reply == ControlReply::Rejected);
    CHECK(send_menu_click(window, "menu-root", "node-0", "click-0-wrong", reply, error));
    CHECK(reply == ControlReply::Rejected);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK_EQ(menu_server.post_count(), 1);

    // 当前树里的指令（即使已打勾）照发，且用当前连接的 streamId。
    CHECK(send_menu_click(window, "menu-root", "node-0", command_v2, reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(2, 5000));
    {
        std::vector<std::string> const bodies = menu_server.post_bodies();
        CHECK_EQ(bodies.size(), static_cast<std::size_t>(2));
        ParsedMenuPost const post = parse_menu_post(bodies[1]);
        CHECK_EQ(post.stream_id, menu_server.active_stream_id());
        CHECK(post.request_id != first_request_id);
        CHECK_EQ(post.menu, std::string("menu-root"));
        CHECK_EQ(post.item, std::string("node-0"));
        CHECK_EQ(post.command, command_v2);
        CHECK(menu_server.publish_result(post.request_id, "unchanged", 2));
    }
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node0 = find_frame_node(f, "menu-root", "node-0");
            return node0 != nullptr && node0->enabled && node0->checked;
        },
        5000, frame));

    // 旧实现的点击后 1.2 s 短窗口补取必须彻底消失：数据源一次额外 GET 都不该有。
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK_EQ(data_server.request_count(), 1);
    {
        std::string log_bytes;
        bool exists = false;
        CHECK(read_file_if_present(log_path, log_bytes, exists));
        CHECK(exists);
        CHECK(log_bytes.find("补取") == std::string::npos);
    }

    stop_isolated_master(exe, scope, master, error);
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_menu_is_independent_of_reading_failure_and_disabled_groups) {
    // 菜单不再来自读数快照：数据源失败时菜单照常可用；禁用叶子和禁用分组里的叶子都不可点。
    LoopbackServer data_server;
    MenuSourceServer menu_server;
    std::string error;
    CHECK(data_server.start(error));
    CHECK(menu_server.start(error));

    std::string const menus = R"json([{"id":"menu-root","label":"示例菜单","children":[{"id":"node-off","label":"禁用项","command":"off","enabled":false},{"id":"group-off","label":"禁用分组","enabled":false,"children":[{"id":"group-child","label":"分组内项","command":"nested-off"}]},{"id":"node-ok","label":"可用项","command":"ok"}]}])json";
    menu_server.set_menus(menus);

    std::wstring const scope = L"menufail-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();
    ChildProcess master;
    // 204 不是合法快照：读数必然失败，但菜单源是独立地址。
    CHECK(start_menu_master(master, exe, scope, state_dir.path(), data_server.url(L"/status204"),
                            menu_server.url(L"/menu"), error));
    CHECK(wait_for_control_window(scope, 10000));

    DisplayFrameConsumer consumer;
    CHECK(attach_frame_consumer(consumer, scope, 5000, error));
    Frame frame;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* ok = find_frame_node(f, "menu-root", "node-ok");
            return f.menus.size() == 1 && ok != nullptr && ok->enabled &&
                   (f.kind == ViewKind::Error || f.alarm);
        },
        8000, frame));
    CHECK(find_frame_node(frame, "menu-root", "node-off") != nullptr &&
          !find_frame_node(frame, "menu-root", "node-off")->enabled);
    CHECK(find_frame_node(frame, "menu-root", "group-off") != nullptr &&
          !find_frame_node(frame, "menu-root", "group-off")->enabled);

    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    HWND const window = control_find_window(class_name);
    CHECK(window != nullptr);
    std::wstring const log_path = deskfeed_log_path(scope);

    ControlReply reply = ControlReply::Accepted;
    CHECK(send_menu_click(window, "menu-root", "node-off", "off", reply, error));
    CHECK(reply == ControlReply::Rejected);
    CHECK(send_menu_click(window, "menu-root", "group-child", "nested-off", reply, error));
    CHECK(reply == ControlReply::Rejected);
    check_log_marker(log_path, L"菜单点击被拒绝", 3000);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(menu_server.post_count(), 0);

    CHECK(send_menu_click(window, "menu-root", "node-ok", "ok", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(1, 5000));
    {
        std::vector<std::string> const bodies = menu_server.post_bodies();
        CHECK_EQ(bodies.size(), static_cast<std::size_t>(1));
        ParsedMenuPost const post = parse_menu_post(bodies[0]);
        CHECK(ascii_token(post.request_id));
        CHECK_EQ(post.stream_id, menu_server.active_stream_id());
        CHECK_EQ(post.menu, std::string("menu-root"));
        CHECK_EQ(post.item, std::string("node-ok"));
        CHECK_EQ(post.command, std::string("ok"));
        CHECK(wait_for_frame(
            consumer,
            [](Frame const& f) {
                MenuNode const* ok = find_frame_node(f, "menu-root", "node-ok");
                return ok != nullptr && !ok->enabled && (f.kind == ViewKind::Error || f.alarm);
            },
            5000, frame));
        check_log_marker(log_path, L"生产端已接收指令（HTTP 202", 3000);
        CHECK(menu_server.publish_result(post.request_id, "unchanged", 0));
    }
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* ok = find_frame_node(f, "menu-root", "node-ok");
            return ok != nullptr && ok->enabled && (f.kind == ViewKind::Error || f.alarm);
        },
        5000, frame));

    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK_EQ(data_server.request_count(), 1);
    {
        std::string log_bytes;
        bool exists = false;
        CHECK(read_file_if_present(log_path, log_bytes, exists));
        CHECK(exists);
        CHECK(log_bytes.find("补取") == std::string::npos);
    }

    stop_isolated_master(exe, scope, master, error);
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_menu_rapid_clicks_are_distinct_and_pending_per_item) {
    // 连续点击是各自独立的意图：每个不同叶子各自提交、各自 pending，互不吞并；
    // 同一项 pending 时再次点击拒绝，结果回来只解除那一项。
    LoopbackServer data_server;
    MenuSourceServer menu_server;
    std::string error;
    CHECK(data_server.start(error));
    CHECK(menu_server.start(error));

    constexpr int kLeaves = 10;
    std::string menus = R"json([{"id":"rapid-root","label":"快速菜单","children":[)json";
    for (int index = 0; index < kLeaves; ++index) {
        if (index != 0) menus += ",";
        menus += R"json({"id":"rapid-)json" + std::to_string(index) + R"json(","label":"项)json" +
                 std::to_string(index) + R"json(","command":"rush-)json" + std::to_string(index) +
                 R"json("})json";
    }
    menus += "]}]";
    menu_server.set_menus(menus);

    std::wstring const scope = L"menurapid-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(start_menu_master(master, exe, scope, state_dir.path(), data_server.url(L"/ok"),
                            menu_server.url(L"/menu"), error));
    CHECK(wait_for_control_window(scope, 10000));
    DisplayFrameConsumer consumer;
    CHECK(attach_frame_consumer(consumer, scope, 5000, error));
    Frame frame;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "rapid-root", "rapid-0");
            return node != nullptr && node->enabled;
        },
        8000, frame));

    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    HWND const window = control_find_window(class_name);
    CHECK(window != nullptr);
    ControlReply reply = ControlReply::BadRequest;
    CHECK(send_menu_click(window, "rapid-root", "rapid-0", "rush-0", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(1, 5000));
    for (int index = 1; index < kLeaves; ++index) {
        CHECK(send_menu_click(window, "rapid-root", "rapid-" + std::to_string(index),
                              "rush-" + std::to_string(index), reply, error));
        CHECK(reply == ControlReply::Accepted);
    }
    CHECK(menu_server.wait_for_post(static_cast<std::size_t>(kLeaves), 8000));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    std::vector<std::string> bodies = menu_server.post_bodies();
    CHECK_EQ(bodies.size(), static_cast<std::size_t>(kLeaves));
    // POST 并发到达，按叶子编号保存回执标识，不能按收包顺序推断点击顺序。
    std::vector<std::string> request_ids(static_cast<std::size_t>(kLeaves));
    std::string const stream_id = menu_server.active_stream_id();
    for (std::string const& body : bodies) {
        ParsedMenuPost const post = parse_menu_post(body);
        CHECK_EQ(post.stream_id, stream_id);
        CHECK(ascii_token(post.request_id));
        CHECK(std::find(request_ids.begin(), request_ids.end(), post.request_id) ==
              request_ids.end());
        CHECK_EQ(post.menu, std::string("rapid-root"));
        CHECK(post.item.rfind("rapid-", 0) == 0);
        int const index = std::atoi(post.item.substr(6).c_str());
        CHECK(index >= 0 && index < kLeaves);
        CHECK_EQ(post.command, std::string("rush-") + std::to_string(index));
        if (index >= 0 && index < kLeaves) {
            std::string& id = request_ids[static_cast<std::size_t>(index)];
            CHECK(id.empty());
            id = post.request_id;
        }
    }
    for (int index = 0; index < kLeaves; ++index) {
        CHECK(!request_ids[static_cast<std::size_t>(index)].empty());
    }

    // 全部仍在 pending：全树叶子置灰，勾选一个都没被乐观翻过去。
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            for (int index = 0; index < kLeaves; ++index) {
                MenuNode const* node =
                    find_frame_node(f, "rapid-root", "rapid-" + std::to_string(index));
                if (node == nullptr || node->enabled || node->checked) {
                    return false;
                }
            }
            return true;
        },
        5000, frame));

    // 同一项 pending 时再次点击拒绝，不产生额外 POST。
    CHECK(send_menu_click(window, "rapid-root", "rapid-1", "rush-1", reply, error));
    CHECK(reply == ControlReply::Rejected);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(menu_server.post_count(), kLeaves);

    // 只给 rapid-1 回执：它恢复可点，其它项继续 pending。
    CHECK(menu_server.publish_result(request_ids[1], "unchanged", 0));
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* enabled = find_frame_node(f, "rapid-root", "rapid-1");
            MenuNode const* still_pending = find_frame_node(f, "rapid-root", "rapid-2");
            return enabled != nullptr && enabled->enabled && still_pending != nullptr &&
                   !still_pending->enabled;
        },
        5000, frame));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_EQ(data_server.request_count(), 1);

    stop_isolated_master(exe, scope, master, error);
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_menu_failed_post_is_not_retried_and_resyncs) {
    // POST 未获 202 只报告这一次失败：不自动重发，重新建立菜单连接拿到新 streamId 后再点才发。
    LoopbackServer data_server;
    MenuSourceServer menu_server;
    std::string error;
    CHECK(data_server.start(error));
    CHECK(menu_server.start(error));
    std::string const menus = R"json([{"id":"retry-root","label":"重试菜单","children":[{"id":"retry-leaf","label":"重试项","command":"retry-cmd"}]}])json";
    menu_server.set_menus(menus);

    std::wstring const scope = L"menuretry-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(start_menu_master(master, exe, scope, state_dir.path(), data_server.url(L"/ok"),
                            menu_server.url(L"/menu"), error));
    CHECK(wait_for_control_window(scope, 10000));
    DisplayFrameConsumer consumer;
    CHECK(attach_frame_consumer(consumer, scope, 5000, error));
    Frame frame;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "retry-root", "retry-leaf");
            return node != nullptr && node->enabled;
        },
        8000, frame));

    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    HWND const window = control_find_window(class_name);
    CHECK(window != nullptr);
    std::wstring const log_path = deskfeed_log_path(scope);
    CHECK(menu_server.wait_for_get(1, 3000));
    std::string const first_stream = menu_server.active_stream_id();
    menu_server.plan_post_response(500, 500);

    ControlReply reply = ControlReply::BadRequest;
    CHECK(send_menu_click(window, "retry-root", "retry-leaf", "retry-cmd", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(1, 5000));
    std::string const first_request = parse_menu_post(menu_server.post_bodies()[0]).request_id;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "retry-root", "retry-leaf");
            return node != nullptr && !node->enabled;
        },
        1000, frame));
    check_log_marker(log_path, L"指令提交未获受理（http-status，HTTP 500", 5000);

    // 失败后必须换一条连接重新同步：新连接的 streamId 不同，且没有自动重发旧指令。
    CHECK(menu_server.wait_for_get(2, 6000));
    check_log_marker(log_path, L"连接断开", 3000);
    CHECK(menu_server.active_stream_id() != first_stream);
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "retry-root", "retry-leaf");
            return node != nullptr && node->enabled;
        },
        5000, frame));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    CHECK_EQ(menu_server.post_count(), 1);

    // 重新同步之后用户再次点击，才用新 streamId 发新请求。
    CHECK(send_menu_click(window, "retry-root", "retry-leaf", "retry-cmd", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(2, 5000));
    {
        std::vector<std::string> const bodies = menu_server.post_bodies();
        CHECK_EQ(bodies.size(), static_cast<std::size_t>(2));
        ParsedMenuPost const post = parse_menu_post(bodies[1]);
        CHECK_EQ(post.stream_id, menu_server.active_stream_id());
        CHECK(post.stream_id != first_stream);
        CHECK(post.request_id != first_request);
        CHECK_EQ(post.command, std::string("retry-cmd"));
        CHECK(menu_server.publish_result(post.request_id, "unchanged", 0));
    }
    check_log_marker(log_path, L"指令完成（unchanged，revision 0）", 5000);
    CHECK_EQ(menu_server.get_count(), 2);
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "retry-root", "retry-leaf");
            return node != nullptr && node->enabled;
        },
        5000, frame));

    // 204 在 HTTP 层是成功的传输，但不是菜单协议的受理信号，必须重新同步。
    menu_server.plan_post_response(204, 0);
    CHECK(send_menu_click(window, "retry-root", "retry-leaf", "retry-cmd", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(3, 5000));
    CHECK(menu_server.wait_for_get(3, 6000));
    CHECK_EQ(menu_server.post_count(), 3);
    CHECK_EQ(data_server.request_count(), 1);

    stop_isolated_master(exe, scope, master, error);
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_menu_source_switch_cancels_pending_and_clears_tree) {
    // 换菜单源立即清空旧树、取消旧连接与在途指令、丢弃旧源队列；新点击只走新源，
    // 旧源的迟到回执不能改新树；省略 --menu-url 则清空菜单源、不再联网。
    LoopbackServer data_server;
    MenuSourceServer old_server;
    MenuSourceServer new_server;
    std::string error;
    CHECK(data_server.start(error));
    CHECK(old_server.start(error));
    CHECK(new_server.start(error));
    std::string const old_menus = R"json([{"id":"old-root","label":"旧菜单","children":[{"id":"old-leaf","label":"旧项","command":"old-cmd"}]}])json";
    std::string const new_menus = R"json([{"id":"new-root","label":"新菜单","children":[{"id":"new-leaf","label":"新项","command":"new-cmd"}]}])json";
    old_server.set_menus(old_menus);
    new_server.set_menus(new_menus);
    old_server.plan_post_response(202, 1200);

    std::wstring const scope = L"menuswitch-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(start_menu_master(master, exe, scope, state_dir.path(), data_server.url(L"/ok"),
                            old_server.url(L"/old?x=1"), error));
    CHECK(wait_for_control_window(scope, 10000));
    DisplayFrameConsumer consumer;
    CHECK(attach_frame_consumer(consumer, scope, 5000, error));
    Frame frame;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "old-root", "old-leaf");
            return node != nullptr && node->enabled;
        },
        8000, frame));

    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    HWND const window = control_find_window(class_name);
    CHECK(window != nullptr);
    ControlReply reply = ControlReply::BadRequest;
    CHECK(send_menu_click(window, "old-root", "old-leaf", "old-cmd", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(old_server.wait_for_post(1, 5000));
    std::string const old_request = parse_menu_post(old_server.post_bodies()[0]).request_id;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "old-root", "old-leaf");
            return node != nullptr && !node->enabled;
        },
        3000, frame));

    ControlRequest apply;
    apply.op = ControlOp::Command;
    apply.sender_pid = ::GetCurrentProcessId();
    apply.args = {L"--url", data_server.url(L"/ok"), L"--menu-url", new_server.url(L"/new?y=2")};
    std::string apply_error;
    CHECK(control_send_window(window, apply, 3000, reply, apply_error));
    CHECK(reply == ControlReply::Accepted);

    // 换源立刻清空旧树（不等新源首包）。
    CHECK(wait_for_frame(consumer, [](Frame const& f) { return f.menus.empty(); }, 3000, frame));
    CHECK(old_server.wait_for_disconnect(3000));
    CHECK(new_server.wait_for_get(1, 5000));
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "new-root", "new-leaf");
            return node != nullptr && node->enabled && find_frame_menu(f, "old-root") == nullptr;
        },
        5000, frame));
    {
        std::vector<MenuSourceServer::Record> const records = new_server.records();
        bool saw_get = false;
        for (MenuSourceServer::Record const& record : records) {
            if (record.method == "GET") {
                saw_get = true;
                CHECK_EQ(record.path, std::string("/new?y=2"));
            }
        }
        CHECK(saw_get);
    }

    CHECK(send_menu_click(window, "new-root", "new-leaf", "new-cmd", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(new_server.wait_for_post(1, 5000));
    {
        ParsedMenuPost const post = parse_menu_post(new_server.post_bodies()[0]);
        CHECK_EQ(post.stream_id, new_server.active_stream_id());
        CHECK(post.request_id != old_request);
        CHECK_EQ(post.menu, std::string("new-root"));
        CHECK_EQ(post.item, std::string("new-leaf"));
        CHECK_EQ(post.command, std::string("new-cmd"));
    }

    // 旧源的迟到回执/请求不能出现在新源上，也不会复活旧树或触发补取。
    std::this_thread::sleep_for(std::chrono::milliseconds(1400));
    CHECK_EQ(old_server.post_count(), 1);
    CHECK_EQ(new_server.post_count(), 1);
    CHECK_EQ(data_server.request_count(), 1);
    Frame latest;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            return find_frame_menu(f, "new-root") != nullptr &&
                   find_frame_menu(f, "old-root") == nullptr;
        },
        3000, latest));

    // 省略 --menu-url 即清空菜单源：旧树清空、不连新地址，点击一律拒绝。
    apply.args = {L"--url", data_server.url(L"/ok")};
    CHECK(control_send_window(window, apply, 3000, reply, apply_error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(wait_for_frame(consumer, [](Frame const& f) { return f.menus.empty(); }, 3000, frame));
    CHECK(new_server.wait_for_disconnect(3000));
    CHECK(send_menu_click(window, "new-root", "new-leaf", "new-cmd", reply, error));
    CHECK(reply == ControlReply::Rejected);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(old_server.post_count(), 1);
    CHECK_EQ(new_server.post_count(), 1);
    CHECK_EQ(data_server.request_count(), 1);
    {
        SettingsFile settings(state_dir.path() + L"\\settings.ini");
        std::wstring load_error;
        CHECK(settings.load(load_error));
        CHECK(settings.read_source().menu_url.empty());
    }

    stop_isolated_master(exe, scope, master, error);
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

TEST(master_menu_disconnect_greys_then_reconnect_resyncs) {
    // 连接断开保留最后一份树但整体置灰、点击拒绝；重连首包整份替换并恢复可点，
    // 旧连接上的 command 与新树不一致时必须拒绝。
    LoopbackServer data_server;
    MenuSourceServer menu_server;
    std::string error;
    CHECK(data_server.start(error));
    CHECK(menu_server.start(error));
    std::string const menus_v1 = R"json([{"id":"resync-root","label":"重连菜单","children":[{"id":"resync-leaf","label":"选项","command":"resync-v1"}]}])json";
    std::string const menus_v2 = R"json([{"id":"resync-root","label":"重连菜单","children":[{"id":"resync-leaf","label":"选项（新）","command":"resync-v2","checked":true}]}])json";
    menu_server.set_menus(menus_v1);

    std::wstring const scope = L"menuresync-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(++g_temp_file_counter);
    TempDirectory state_dir;
    CHECK(state_dir.create(error));
    std::wstring const exe = master_executable_path();
    ChildProcess master;
    CHECK(start_menu_master(master, exe, scope, state_dir.path(), data_server.url(L"/ok"),
                            menu_server.url(L"/menu"), error));
    CHECK(wait_for_control_window(scope, 10000));
    DisplayFrameConsumer consumer;
    CHECK(attach_frame_consumer(consumer, scope, 5000, error));
    Frame frame;
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "resync-root", "resync-leaf");
            return node != nullptr && node->enabled && node->command == "resync-v1";
        },
        8000, frame));
    CHECK(menu_server.wait_for_get(1, 3000));
    std::string const first_stream = menu_server.active_stream_id();

    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    HWND const window = control_find_window(class_name);
    CHECK(window != nullptr);
    std::wstring const log_path = deskfeed_log_path(scope);

    menu_server.set_menus(menus_v2, "epoch-2");
    menu_server.drop_sse_connection();
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "resync-root", "resync-leaf");
            return f.menus.size() == 1 && node != nullptr && !node->enabled;
        },
        2000, frame));
    check_log_marker(log_path, L"连接断开", 3000);
    ControlReply reply = ControlReply::Accepted;
    CHECK(send_menu_click(window, "resync-root", "resync-leaf", "resync-v1", reply, error));
    CHECK(reply == ControlReply::Rejected);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK_EQ(menu_server.post_count(), 0);

    CHECK(menu_server.wait_for_get(2, 6000));
    CHECK(menu_server.active_stream_id() != first_stream);
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "resync-root", "resync-leaf");
            return node != nullptr && node->enabled && node->checked &&
                   node->command == "resync-v2";
        },
        5000, frame));

    // 旧连接的 command 不再属于当前树，必须拒绝；新树的 command 才被接受并带新 streamId。
    CHECK(send_menu_click(window, "resync-root", "resync-leaf", "resync-v1", reply, error));
    CHECK(reply == ControlReply::Rejected);
    CHECK(send_menu_click(window, "resync-root", "resync-leaf", "resync-v2", reply, error));
    CHECK(reply == ControlReply::Accepted);
    CHECK(menu_server.wait_for_post(1, 5000));
    {
        ParsedMenuPost const post = parse_menu_post(menu_server.post_bodies()[0]);
        CHECK_EQ(post.stream_id, menu_server.active_stream_id());
        CHECK(post.stream_id != first_stream);
        CHECK_EQ(post.menu, std::string("resync-root"));
        CHECK_EQ(post.item, std::string("resync-leaf"));
        CHECK_EQ(post.command, std::string("resync-v2"));
        CHECK(menu_server.publish_result(post.request_id, "unchanged", 0));
    }
    CHECK(wait_for_frame(
        consumer,
        [](Frame const& f) {
            MenuNode const* node = find_frame_node(f, "resync-root", "resync-leaf");
            return node != nullptr && node->enabled && node->checked;
        },
        5000, frame));

    stop_isolated_master(exe, scope, master, error);
    consumer.detach();
    cleanup_isolated_instance(scope, state_dir.path());
}

// ---- 主入口 ----------------------------------------------------------------
int wmain(int argc, wchar_t** argv) {
    // 子模式：本程序被自己再起一份，充当“另一个生产者进程”（见显示邮箱的身份用例）。
    // 必须在跑用例之前返回，否则子进程会把整套用例再递归跑一遍。
    if (argc >= 3 && std::wstring(argv[1]) == L"--mailbox-owner") {
        std::wstring const scope = argv[2];
        unsigned hold_ms = 30000;
        for (int index = 3; index + 1 < argc; ++index) {
            if (std::wstring(argv[index]) == L"--hold-ms") {
                hold_ms = static_cast<unsigned>(std::wcstoul(argv[index + 1], nullptr, 10));
            }
        }
        return mailbox_owner_child(scope, hold_ms);
    }

    // 离线用例的宿主可能本身是管理员。隔离实例在这个变量下不做"降权重启"：用例要拿子进程句柄、
    // 等它退出，重启会把真正干活的进程从那条关系里摘出去。变量只对 `--scope` 非空的实例生效，
    // 生产实例（scope 为空）永远按任务栏完整性要求重启。
    ::SetEnvironmentVariableW(L"DESKFEED_TEST_NO_DEELEVATE", L"1");

    std::string filter;
    bool timing = false;
    for (int index = 1; index < argc; ++index) {
        std::wstring const arg(argv[index]);
        if (arg == L"--filter" && index + 1 < argc) {
            filter = utf8_from_wide(argv[++index]);
        } else if (arg == L"--timing") {
            // 输出每个用例的耗时：排查“整套多久、慢在哪一条”时用，默认输出保持不变。
            timing = true;
        }
    }
    g_case_timing = timing;

    int passed = 0;
    int failed = 0;
    for (testing::Case const& test : testing::cases()) {
        if (!filter.empty() && std::string(test.name).find(filter) == std::string::npos) {
            continue;
        }
        long long const started = ::GetTickCount64();
        try {
            test.body();
            ++passed;
            console_write_stdout(std::string("ok   ") + test.name + timing_suffix(started) + "\n");
        } catch (testing::Failure const& failure) {
            ++failed;
            console_write_stdout(std::string("FAIL ") + test.name + ": " + failure.message +
                                 timing_suffix(started) + "\n");
        } catch (std::exception const& error) {
            ++failed;
            console_write_stdout(std::string("FAIL ") + test.name + ": exception " + error.what() +
                                 timing_suffix(started) + "\n");
        }
    }
    console_write_stdout(std::to_string(passed) + " passed, " + std::to_string(failed) + " failed\n");
    return failed == 0 ? 0 : 1;
}
