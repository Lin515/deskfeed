#include "master/menu_transport.h"

#include <algorithm>
#include <chrono>
#include <exception>

namespace deskfeed {

namespace {

constexpr long long kMenuReconnectMinMs = 200;
constexpr long long kMenuReconnectMaxMs = 5000;

std::string json_quoted(std::string const& text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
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
                    static char const hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[ch >> 4]);
                    out.push_back(hex[ch & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(ch));  // UTF-8 原样透传
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

}  // namespace

void MenuWorkerControl::request_resync() {
    {
        std::lock_guard<std::mutex> guard(mutex);
        if (stop) {
            return;
        }
        resync = true;
    }
    abort.store(true);
    cv.notify_all();
}

void MenuWorkerControl::request_stop() {
    {
        std::lock_guard<std::mutex> guard(mutex);
        stop = true;
        resync = true;
    }
    abort.store(true);
    cv.notify_all();
}

bool MenuWorkerControl::begin_attempt() {
    std::lock_guard<std::mutex> guard(mutex);
    if (stop) {
        return false;
    }
    resync = false;
    abort.store(false);
    return true;
}

bool MenuWorkerControl::stopped() {
    std::lock_guard<std::mutex> guard(mutex);
    return stop;
}

bool MenuWorkerControl::end_attempt() {
    std::lock_guard<std::mutex> guard(mutex);
    bool const wanted = resync;
    resync = false;
    return wanted;
}

bool MenuWorkerControl::wait_backoff_ms(long long ms, bool& wake_resync) {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait_for(lock, std::chrono::milliseconds(ms), [this] { return stop || resync; });
    wake_resync = resync;
    resync = false;
    return !stop;
}

DWORD WINAPI menu_worker_entry(void* parameter) {
    std::unique_ptr<MenuWorkerContext> context(static_cast<MenuWorkerContext*>(parameter));
    if (!context || !context->control || !context->queue) {
        return 0;
    }
    auto push_incoming = [&context](MenuIncoming::Kind kind, MenuEvent event,
                                    std::string detail) -> bool {
        auto item = std::make_unique<MenuIncoming>();
        item->kind = kind;
        item->generation = context->generation;
        item->event = std::move(event);
        item->detail = std::move(detail);
        bool const control_event = kind == MenuIncoming::Kind::Connecting ||
                                   kind == MenuIncoming::Kind::Disconnected;
        bool const accepted = control_event
                                  ? context->queue->push_replacing_oldest(std::move(item))
                                  : context->queue->push(std::move(item));
        if (!accepted) {
            return false;
        }
        if (context->notify != nullptr) {
            ::PostMessageW(context->notify, kMsgMenuEvent, 0, 0);  // 只叫醒，不带指针
        }
        return true;
    };
    try {
        long long backoff = kMenuReconnectMinMs;
        for (;;) {
            if (!context->control->begin_attempt()) {
                break;
            }
            push_incoming(MenuIncoming::Kind::Connecting, MenuEvent{}, std::string());
            bool protocol_error = false;
            bool first_event = true;
            std::string protocol_detail;
            auto on_data = [&](std::string_view data) -> bool {
                if (context->control->stopped()) {
                    return false;
                }
                MenuEvent event;
                ValidationResult const validation = menu_event_validate(data, event);
                if (!validation.ok) {
                    protocol_error = true;
                    protocol_detail = std::string("菜单事件不合法：") +
                                      validation_kind_name(validation.kind);
                    return false;
                }
                if (first_event) {
                    if (event.type != "menu.snapshot") {
                        protocol_error = true;
                        protocol_detail = "菜单连接的首条事件不是 menu.snapshot";
                        return false;
                    }
                    first_event = false;
                }
                MenuIncoming::Kind const kind = event.type == "menu.snapshot"
                                                    ? MenuIncoming::Kind::Snapshot
                                                    : MenuIncoming::Kind::Result;
                if (!push_incoming(kind, std::move(event), std::string())) {
                    protocol_error = true;
                    protocol_detail = "菜单事件没能交回主进程";
                    return false;
                }
                return true;
            };
            HttpResult result;
            try {
                result = http_sse(context->url, on_data, &context->control->abort);
            } catch (std::exception const& error) {
                result = HttpResult{};
                result.failure = HttpFailure::Internal;
                result.error = std::string("菜单连接线程内异常：") + error.what();
            } catch (...) {
                result = HttpResult{};
                result.failure = HttpFailure::Internal;
                result.error = "菜单连接线程内未知异常";
            }
            if (context->control->stopped()) {
                break;
            }
            bool const was_resync = context->control->end_attempt();
            std::string detail;
            if (protocol_error) {
                detail = protocol_detail;
            } else if (!result.ok) {
                detail = result.error.empty() ? http_failure_name(result.failure) : result.error;
            } else {
                detail = "菜单连接已结束";
            }
            push_incoming(MenuIncoming::Kind::Disconnected, MenuEvent{}, detail);
            if (was_resync) {
                backoff = kMenuReconnectMinMs;
                continue;
            }
            bool wake_resync = false;
            bool const keep_going = context->control->wait_backoff_ms(backoff, wake_resync);
            if (!keep_going) {
                break;
            }
            if (wake_resync) {
                backoff = kMenuReconnectMinMs;
                continue;
            }
            backoff = std::min(backoff * 2, kMenuReconnectMaxMs);
        }
    } catch (...) {
    }
    return 0;
}

DWORD WINAPI menu_post_thread_entry(void* parameter) {
    std::unique_ptr<MenuPostContext> context(static_cast<MenuPostContext*>(parameter));
    if (!context || !context->queue) {
        return 0;
    }
    HttpResult result;
    try {
        result = http_post(context->url, context->body, context->limits, context->abort.get());
    } catch (...) {
        result = HttpResult{};
        result.failure = HttpFailure::Internal;
        result.error = "菜单指令线程内部异常";
    }
    auto outcome = std::make_unique<MenuPostOutcome>();
    outcome->generation = context->generation;
    outcome->request_id = context->request_id;
    outcome->stream_id = context->stream_id;
    outcome->result = std::move(result);
    if (context->queue->push(std::move(outcome))) {
        if (context->notify != nullptr) {
            ::PostMessageW(context->notify, kMsgMenuPostDone, 0, 0);  // 只叫醒，不带指针
        }
    }
    return 0;
}

std::string menu_command_body(std::string const& stream_id, std::string const& request_id,
                              std::string const& menu_id, std::string const& item_id,
                              std::string const& command) {
    std::string body = "{\"version\":1,\"streamId\":";
    body += json_quoted(stream_id);
    body += ",\"requestId\":";
    body += json_quoted(request_id);
    body += ",\"menu\":";
    body += json_quoted(menu_id);
    body += ",\"item\":";
    body += json_quoted(item_id);
    body += ",\"command\":";
    body += json_quoted(command);
    body += "}";
    return body;
}

}  // namespace deskfeed
