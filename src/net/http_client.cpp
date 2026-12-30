#include "net/http_client.h"

#include "core/utf8.h"
#include "net/url.h"
#include "platform/win32_util.h"

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// 一次请求（快照 GET、指令 POST 或菜单 SSE）的截止与取消。
//
// 为什么必须是异步 WinHTTP：同步句柄的四段超时（解析/连接/发送/接收）各自独立，且
// WinHttpSetTimeouts 只在请求发出前可靠生效。所以“每次阻塞调用前按剩余预算重设超时”
// 既约束不了已在途的响应头等待，也约束不了逐块滴流的正文——慢头部 + 慢滴流可以让一次
// 取数花掉好几个预算（实测：预算 800/1200/3000 ms 都在约 4 s 的固定天花板返回）。
//
// 异步模型下才有一条可证明的边界，而且取消是文档化行为（Concurrency in WinHTTP：
// 异步操作尚未完成时，应用可以通过关闭相关句柄来请求取消）。线程模型固定为：
// **驱动线程**（调用 http_get/http_post/http_sse 的那一条）独占所有 WinHTTP 句柄操作——发起操作、等到完成
// 通知、再发起下一个；完成回调只做“记下状态 + 唤醒”，不碰任何 WinHTTP 调用。取消时驱动
// 线程没有卡在 WinHTTP 里，可以合法地自己关掉请求句柄，不存在跨线程关句柄的竞态。
//
// 生命周期是这份实现里最容易写错的地方，规则有三条：
//
// 1. **每个句柄持一份强引用，只有它自己的 HANDLE_CLOSING 才还**。文档保证 HANDLE_CLOSING
//    是某个句柄的最后一次回调（“There will be no more callbacks for this handle”）。所以
//    只要有句柄还没收到它，上下文就一定活着；驱动线程最后还掉自己那一份时，即使还有句柄
//    在收尾也只是“还引用”，不会把还活着的对象删掉。收尾时那次等待只是礼貌等待，
//    正确性不依赖它超不超时。
// 2. **异步读的落地缓冲区跟着上下文活**（read_scratch），不能放在会被提前销毁的局部
//    std::string 上：取消时可能还有一次 WinHttpReadData 在途，而它写入的正是那块内存。
//    只有读完成之后，驱动线程才把读到的字节拷进组装用的 body。
// 3. **异步操作的 OUT 参数一律传 NULL**（官方安全须知：注册了回调就等于可能有异步操作，
//    lpdwDataAvailable / lpdwBytesRead 这类指针可能在线程结束后被写，必须传 NULL）。
//    字节数从完成通知里取——DATA_AVAILABLE 的 lpvStatusInformation 是 DWORD 字节数，
//    READ_COMPLETE 的 lpvStatusInformation 是**我们交出去的缓冲区**、字节数在
//    dwStatusInformationLength 里。

namespace deskfeed {
namespace {

constexpr long long kDefaultTimeoutMs = 8000;
constexpr long long kAbortPollMs = 50;     // 取消标志的轮询间隔（换源/退出要够快）
constexpr long long kCloseWaitMs = 1500;   // 收句柄的礼貌等待上限（不是正确性依赖）
// 指令回传的响应正文只“读掉丢弃”：封顶 4 KiB（与 docs/http.md 的「指令回传」一致），
// 避免一个话痨端点把整次回传拖到预算边缘。
constexpr std::size_t kMaxDrainedBytes = 4 * 1024;
// SSE 菜单流：没有整次预算，只按“多久没有收到任何字节”计空闲；注释心跳同样算活动。
constexpr long long kSseIdleTimeoutMs = 45 * 1000;
// 单行缓冲的上限比 data 的 1 MiB 稍宽，给字段名与 `data: ` 前缀留出空间。
constexpr std::size_t kMaxSseLineBytes = kMaxBodyBytes + 64;
// 流式读取每次最多向 WinHTTP 要这么多字节，避免服务端报一个巨大 available 时先分配同样大的缓冲。
constexpr DWORD kSseReadChunkBytes = 16 * 1024;

long long now_ms() { return static_cast<long long>(::GetTickCount64()); }

std::string to_utf8_safe(std::wstring const& text) { return utf8_from_wide(text); }

int to_timeout_ms(long long remaining) {
    if (remaining <= 0) {
        return 1;
    }
    if (remaining > INT_MAX) {
        return INT_MAX;
    }
    return static_cast<int>(remaining);
}

bool is_redirect_status(DWORD status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

HttpFailure classify(DWORD code, HttpFailure fallback) {
    switch (code) {
        case ERROR_WINHTTP_TIMEOUT:
            return HttpFailure::Timeout;
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        case ERROR_WINHTTP_CANNOT_CONNECT:
        case ERROR_WINHTTP_CONNECTION_ERROR:
        case ERROR_WINHTTP_SECURE_FAILURE:
        case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:
        case ERROR_WINHTTP_INCORRECT_HANDLE_STATE:
            return HttpFailure::Connect;
        default:
            return fallback;
    }
}

HttpResult fail(HttpFailure failure, std::string error, long status = 0) {
    HttpResult result;
    result.ok = false;
    result.status = status;
    result.failure = failure;
    result.error = std::move(error);
    return result;
}

bool query_header_string(HINTERNET request, DWORD query, std::wstring& out) {
    DWORD bytes = 0;
    ::WinHttpQueryHeaders(request, query, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
                          &bytes, WINHTTP_NO_HEADER_INDEX);
    if (bytes < sizeof(wchar_t)) {
        return false;
    }
    std::wstring buffer(bytes / sizeof(wchar_t) + 1, L'\0');
    if (::WinHttpQueryHeaders(request, query, WINHTTP_HEADER_NAME_BY_INDEX,
                              buffer.data(), &bytes, WINHTTP_NO_HEADER_INDEX) == FALSE) {
        return false;
    }
    buffer.resize(::wcslen(buffer.c_str()));
    out = buffer;
    return !out.empty();
}

bool query_location(HINTERNET request, std::wstring& out) {
    return query_header_string(request, WINHTTP_QUERY_LOCATION, out);
}

std::wstring trim_ows(std::wstring_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && (text[begin] == L' ' || text[begin] == L'\t')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == L' ' || text[end - 1] == L'\t')) {
        --end;
    }
    return std::wstring(text.substr(begin, end - begin));
}

std::wstring ascii_lower(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t character : text) {
        if (character >= L'A' && character <= L'Z') {
            out.push_back(static_cast<wchar_t>(character - L'A' + L'a'));
        } else {
            out.push_back(character);
        }
    }
    return out;
}

// SSE 的媒体类型必须是 text/event-stream；charset 可以省略（SSE 默认 UTF-8），若出现则必须是 UTF-8。
bool validate_sse_content_type(std::wstring const& raw, std::string& error) {
    std::wstring const lowered = ascii_lower(raw);
    std::wstring const media = ascii_lower(trim_ows(std::wstring_view(lowered).substr(0, lowered.find(L';'))));
    if (media != L"text/event-stream") {
        error = "SSE 响应的 Content-Type 不是 text/event-stream";
        return false;
    }
    std::size_t cursor = lowered.find(L';');
    while (cursor != std::wstring::npos) {
        ++cursor;
        std::size_t const next = lowered.find(L';', cursor);
        std::wstring const part = trim_ows(std::wstring_view(lowered).substr(
            cursor, next == std::wstring::npos ? std::wstring::npos : next - cursor));
        cursor = next;
        if (part.empty()) {
            continue;
        }
        std::size_t const equals = part.find(L'=');
        if (equals == std::wstring::npos) {
            continue;
        }
        std::wstring const name = trim_ows(std::wstring_view(part).substr(0, equals));
        if (name != L"charset") {
            continue;
        }
        std::wstring value = trim_ows(std::wstring_view(part).substr(equals + 1));
        if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
            value = value.substr(1, value.size() - 2);
            value = trim_ows(value);
        }
        if (value != L"utf-8") {
            error = "SSE Content-Type 的 charset 不是 UTF-8";
            return false;
        }
    }
    return true;
}

enum class SseAction { Continue, Stop, Failed };

// 增量 SSE 解析器。只关心 data 的完整事件；注释心跳、event/id/retry 等字段按标准忽略。
// 行结束符支持 LF、CRLF 与单独的 CR（包括跨网络块拆分的情况）；每行按 UTF-8 校验。
struct SseParser {
    std::string line;
    std::string data;
    bool has_data = false;
    bool skip_lf = false;       // 上一个字节是 CR，下一字节若是 LF 属于同一个 CRLF
    bool bom_pending = true;    // 流开头的 UTF-8 BOM 可能跨块到达，先留最多 3 字节判断
    std::string bom_probe;
    HttpFailure failure = HttpFailure::None;
    std::string error;

    void fail(HttpFailure kind, std::string message) {
        if (failure == HttpFailure::None) {
            failure = kind;
            error = std::move(message);
        }
    }

    SseAction append_data(std::string_view value) {
        if (value.size() > kMaxBodyBytes) {
            fail(HttpFailure::TooLarge,
                 "SSE 单个事件的 data 超过 " + std::to_string(kMaxBodyBytes) + " 字节");
            return SseAction::Failed;
        }
        std::size_t const extra = value.size() + (has_data ? 1 : 0);
        if (extra > kMaxBodyBytes || data.size() > kMaxBodyBytes - extra) {
            fail(HttpFailure::TooLarge,
                 "SSE 单个事件的 data 超过 " + std::to_string(kMaxBodyBytes) + " 字节");
            return SseAction::Failed;
        }
        if (has_data) {
            data.push_back('\n');
        }
        data.append(value);
        has_data = true;
        return SseAction::Continue;
    }

    SseAction dispatch(std::function<bool(std::string_view)> const& on_data) {
        if (!has_data) {
            data.clear();
            return SseAction::Continue;
        }
        if (!utf8_validate(data)) {
            fail(HttpFailure::Receive, "SSE 事件的 data 不是合法 UTF-8");
            return SseAction::Failed;
        }
        bool const keep_reading = on_data(std::string_view(data));
        data.clear();
        has_data = false;
        return keep_reading ? SseAction::Continue : SseAction::Stop;
    }

    SseAction end_line(std::function<bool(std::string_view)> const& on_data) {
        if (line.empty()) {
            return dispatch(on_data);
        }
        if (!utf8_validate(line)) {
            fail(HttpFailure::Receive, "SSE 流包含非法 UTF-8");
            line.clear();
            return SseAction::Failed;
        }
        if (line[0] != ':') {  // ':' 开头的是注释（心跳）
            std::size_t const colon = line.find(':');
            std::string_view field = std::string_view(line).substr(0, colon);
            if (field == "data") {
                std::string_view value = colon == std::string::npos
                                             ? std::string_view()
                                             : std::string_view(line).substr(colon + 1);
                if (!value.empty() && value.front() == ' ') {
                    value.remove_prefix(1);
                }
                SseAction const appended = append_data(value);
                if (appended != SseAction::Continue) {
                    line.clear();
                    return appended;
                }
            }
        }
        line.clear();
        return SseAction::Continue;
    }

    SseAction feed_bytes(std::string_view bytes, std::function<bool(std::string_view)> const& on_data) {
        for (char const raw : bytes) {
            unsigned char const byte = static_cast<unsigned char>(raw);
            if (skip_lf) {
                skip_lf = false;
                if (byte == '\n') {
                    continue;
                }
            }
            if (byte == '\r') {
                SseAction const ended = end_line(on_data);
                if (ended != SseAction::Continue) {
                    return ended;
                }
                skip_lf = true;
            } else if (byte == '\n') {
                SseAction const ended = end_line(on_data);
                if (ended != SseAction::Continue) {
                    return ended;
                }
            } else {
                if (line.size() >= kMaxSseLineBytes) {
                    fail(HttpFailure::TooLarge,
                         "SSE 单行超过 " + std::to_string(kMaxSseLineBytes) + " 字节");
                    return SseAction::Failed;
                }
                line.push_back(raw);
            }
        }
        return SseAction::Continue;
    }

    SseAction feed(std::string_view bytes, std::function<bool(std::string_view)> const& on_data) {
        // 只在流开头探测并丢弃一个 UTF-8 BOM；非 BOM 的字节立刻交给行解析。
        while (bom_pending && !bytes.empty()) {
            bom_probe.push_back(bytes.front());
            bytes.remove_prefix(1);
            bool decided = false;
            bool strip = false;
            if (bom_probe.size() == 1) {
                decided = static_cast<unsigned char>(bom_probe[0]) != 0xEF;
            } else if (bom_probe.size() == 2) {
                decided = static_cast<unsigned char>(bom_probe[1]) != 0xBB;
            } else {
                decided = true;
                strip = static_cast<unsigned char>(bom_probe[2]) == 0xBF;
            }
            if (decided) {
                bom_pending = false;
                std::string probe = std::move(bom_probe);
                bom_probe.clear();
                if (!strip) {
                    SseAction const fed = feed_bytes(probe, on_data);
                    if (fed != SseAction::Continue) {
                        return fed;
                    }
                }
            }
        }
        if (bytes.empty()) {
            return SseAction::Continue;
        }
        return feed_bytes(bytes, on_data);
    }

    SseAction finish() {
        if (bom_pending && !bom_probe.empty()) {
            line.append(bom_probe);
            bom_probe.clear();
            bom_pending = false;
        }
        if (!line.empty() || has_data) {
            fail(HttpFailure::Receive, "SSE 流在事件或行结束前关闭");
            return SseAction::Failed;
        }
        return SseAction::Continue;
    }
};

// 驱动线程等待的完成通知位。与 WinHTTP 的状态码一一对应，只保留这一层真正要用的几个。
constexpr std::uint32_t kFlagSendComplete = 0x01;
constexpr std::uint32_t kFlagHeaders = 0x02;
constexpr std::uint32_t kFlagDataAvailable = 0x04;
constexpr std::uint32_t kFlagReadComplete = 0x08;

enum class WaitResult { Signaled, Timeout, Aborted, Failed };

// 一次取数的共享上下文。回调线程与驱动线程都在它上面同步。
struct CallContext {
    std::mutex mutex;
    std::condition_variable cv;

    std::uint32_t flags = 0;   // 已到达的完成通知
    bool failed = false;       // 收到 WINHTTP_CALLBACK_STATUS_REQUEST_ERROR
    DWORD failed_api = 0;      // 哪一个异步 API 失败（API_* 常量，只进日志）
    DWORD failed_code = 0;     // 失败的错误码

    DWORD available = 0;       // DATA_AVAILABLE 报的可用字节数
    DWORD bytes_read = 0;      // READ_COMPLETE 报的实际读到的字节数

    // 当前正在等哪一个请求句柄的完成通知。重定向会一跳一跳地关掉旧请求再建新请求，
    // 旧句柄的迟到通知（尤其是取消/收尾时产生的 REQUEST_ERROR）绝不能计进下一跳的
    // 完成标志或失败标志里——完成通知只在 handle 与它相符时才生效。
    HINTERNET watch_handle = nullptr;

    // 异步读的落地缓冲区。它跟着上下文活到最后一个 HANDLE_CLOSING，所以取消时在途的
    // WinHttpReadData 仍然有一块合法的内存可写。读完成之后才把字节拷进组装用的 body。
    std::vector<unsigned char> read_scratch;

    // 已创建、尚未收到 HANDLE_CLOSING 的句柄数。每创建一个句柄就多持一份引用。
    int open_handles = 0;

    std::atomic<long> refs{1};

    void add_ref() { refs.fetch_add(1, std::memory_order_relaxed); }
    void release() {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
};

void CALLBACK status_callback(HINTERNET handle, DWORD_PTR context, DWORD status, void* info,
                              DWORD info_length) {
    auto* ctx = reinterpret_cast<CallContext*>(context);
    if (ctx == nullptr) {
        return;
    }
    // 回调可能跑在 WinHTTP 自己的线程池线程上，而且同一线程可能被重入，所以状态一律
    // 在锁里改。入口这一份引用保证对象在整个回调期间活着。
    ctx->add_ref();
    bool handle_closed = false;
    {
        std::lock_guard<std::mutex> guard(ctx->mutex);
        // 只有当前这一跳的请求句柄的完成通知才算数；别的句柄（会话/连接/已经关掉的旧请求）
        // 的通知一律不参与等待判定。HANDLE_CLOSING 例外：任何句柄的都要结算引用。
        bool const watched = ctx->watch_handle != nullptr && handle == ctx->watch_handle;
        switch (status) {
            case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
                if (watched) {
                    ctx->flags |= kFlagSendComplete;
                }
                break;
            case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
                if (watched) {
                    ctx->flags |= kFlagHeaders;
                }
                break;
            case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
                if (watched) {
                    ctx->flags |= kFlagDataAvailable;
                    if (info != nullptr && info_length >= sizeof(DWORD)) {
                        ctx->available = *static_cast<DWORD const*>(info);
                    }
                }
                break;
            case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
                if (watched) {
                    ctx->flags |= kFlagReadComplete;
                    // lpvStatusInformation 是我们交给 WinHttpReadData 的缓冲区，
                    // 真正的字节数在 dwStatusInformationLength 里；数据已经写进缓冲区。
                    ctx->bytes_read = info_length;
                }
                break;
            case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
                if (watched && !ctx->failed) {
                    ctx->failed = true;
                    if (info != nullptr && info_length >= sizeof(WINHTTP_ASYNC_RESULT)) {
                        auto const* async_result = static_cast<WINHTTP_ASYNC_RESULT const*>(info);
                        ctx->failed_api = static_cast<DWORD>(async_result->dwResult);
                        ctx->failed_code = async_result->dwError;
                    }
                }
                break;
            case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
                // 这个句柄不会再有回调了：还掉它那一份引用。
                if (ctx->open_handles > 0) {
                    --ctx->open_handles;
                }
                handle_closed = true;
                break;
            default:
                break;
        }
    }
    ctx->cv.notify_all();
    if (handle_closed) {
        // 必须在锁外还：这一份可能就是最后一份，删除会销毁互斥量与条件变量。
        ctx->release();
    }
    ctx->release();
}

bool set_context(HINTERNET handle, CallContext* ctx) {
    // 每个句柄都显式设一次，不依赖“子句柄继承父句柄上下文”的行为。
    // WinHttpSetOption 在异步模式下也是同步生效的。
    DWORD_PTR value = reinterpret_cast<DWORD_PTR>(ctx);
    return ::WinHttpSetOption(handle, WINHTTP_OPTION_CONTEXT_VALUE, &value,
                              static_cast<DWORD>(sizeof(value))) != FALSE;
}

void reset_flags(CallContext& ctx, HINTERNET watch) {
    std::lock_guard<std::mutex> guard(ctx.mutex);
    ctx.flags = 0;
    ctx.failed = false;
    ctx.failed_api = 0;
    ctx.failed_code = 0;
    ctx.available = 0;
    ctx.bytes_read = 0;
    ctx.watch_handle = watch;
}

DWORD read_available(CallContext& ctx) {
    std::lock_guard<std::mutex> guard(ctx.mutex);
    return ctx.available;
}

DWORD read_bytes_read(CallContext& ctx) {
    std::lock_guard<std::mutex> guard(ctx.mutex);
    return ctx.bytes_read;
}

// 为一次异步读准备落地缓冲区，并返回它的地址。缓冲区属于上下文，取消时也不会提前释放。
unsigned char* prepare_read_scratch(CallContext& ctx, DWORD size) {
    std::lock_guard<std::mutex> guard(ctx.mutex);
    ctx.read_scratch.assign(static_cast<std::size_t>(size), 0);
    return ctx.read_scratch.data();
}

// 等某个完成通知，或者到墙钟截止，或者被要求取消。这是整次预算的唯一出处。
WaitResult wait_for(CallContext& ctx, std::uint32_t wanted, long long deadline,
                    std::atomic<bool> const* abort) {
    std::unique_lock<std::mutex> lock(ctx.mutex);
    for (;;) {
        if ((ctx.flags & wanted) != 0) {
            return WaitResult::Signaled;
        }
        if (ctx.failed) {
            return WaitResult::Failed;
        }
        long long const remaining = deadline - now_ms();
        if (remaining <= 0) {
            return WaitResult::Timeout;
        }
        if (abort != nullptr && abort->load()) {
            return WaitResult::Aborted;
        }
        long long const slice = remaining < kAbortPollMs ? remaining : kAbortPollMs;
        ctx.cv.wait_for(lock, std::chrono::milliseconds(slice));
    }
}

// 驱动线程已经决定结果，等所有句柄收到 HANDLE_CLOSING。这只是礼貌等待：等不到也没关系，
// 上下文由每个句柄自己那一份引用持有，最后一次 HANDLE_CLOSING 会把它释放掉。
void wait_for_close(CallContext& ctx) {
    std::unique_lock<std::mutex> lock(ctx.mutex);
    ctx.cv.wait_for(lock, std::chrono::milliseconds(kCloseWaitMs),
                    [&ctx] { return ctx.open_handles <= 0; });
}

}  // namespace

char const* http_failure_name(HttpFailure failure) {
    switch (failure) {
        case HttpFailure::None: return "none";
        case HttpFailure::InvalidUrl: return "invalid-url";
        case HttpFailure::Connect: return "connect";
        case HttpFailure::Timeout: return "timeout";
        case HttpFailure::Send: return "send";
        case HttpFailure::Receive: return "receive";
        case HttpFailure::Redirect: return "redirect";
        case HttpFailure::Status: return "http-status";
        case HttpFailure::TooLarge: return "too-large";
        case HttpFailure::Empty: return "empty";
        case HttpFailure::Aborted: return "aborted";
        case HttpFailure::Internal: return "internal";
    }
    return "unknown";
}

namespace {

// 三种请求共用的描述。差别在方法、请求体与响应策略：普通取数要完整正文并接受有界重定向；
// 指令回传只要 2xx、不跟重定向并把正文读掉；SSE 只接受 200 的 text/event-stream、不跟重定向，
// 正文交给增量解析器逐事件回调。
enum class ResponseMode { FullBody, Drain, Sse };

struct RequestSpec {
    wchar_t const* method = L"GET";
    std::string body;
    std::wstring content_type;
    std::wstring accept;
    bool follow_redirects = true;
    ResponseMode mode = ResponseMode::FullBody;
    std::function<bool(std::string_view)> const* on_sse_data = nullptr;
};

HttpResult run_request(std::wstring const& url, RequestSpec const& spec, HttpLimits const& limits,
                       std::atomic<bool> const* abort) {
    long long const budget = limits.timeout_ms > 0 ? limits.timeout_ms : kDefaultTimeoutMs;
    long long deadline = now_ms() + budget;

    if (abort != nullptr && abort->load()) {
        return fail(HttpFailure::Aborted, "取数已取消");
    }

    auto* ctx = new CallContext();

    // NO_PROXY：回环地址走代理没有意义，且无网络时 WinHTTP 的自动代理探测会白等很久。
    HINTERNET const session = ::WinHttpOpen(L"DeskFeed/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                            WINHTTP_FLAG_ASYNC);
    if (session == nullptr) {
        DWORD const code = ::GetLastError();
        ctx->release();
        return fail(HttpFailure::Connect, "WinHttpOpen 失败：" + to_utf8_safe(last_error_text(code)));
    }

    // 回调与上下文都必须挂上，否则完成通知永远不会来、每个操作都会等到截止。
    // 挂之前没有任何操作在途，所以不存在“回调先于上下文到达”的窗口。
    if (::WinHttpSetStatusCallback(session, &status_callback,
                                   WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE |
                                       WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE |
                                       WINHTTP_CALLBACK_FLAG_DATA_AVAILABLE |
                                       WINHTTP_CALLBACK_FLAG_READ_COMPLETE |
                                       WINHTTP_CALLBACK_FLAG_REQUEST_ERROR |
                                       WINHTTP_CALLBACK_FLAG_HANDLES,
                                   0) == WINHTTP_INVALID_STATUS_CALLBACK) {
        DWORD const code = ::GetLastError();
        ::WinHttpCloseHandle(session);
        ctx->release();
        return fail(HttpFailure::Connect,
                    "装不上 WinHTTP 状态回调：" + to_utf8_safe(last_error_text(code)));
    }
    if (!set_context(session, ctx)) {
        DWORD const code = ::GetLastError();
        ::WinHttpCloseHandle(session);
        ctx->release();
        return fail(HttpFailure::Connect,
                    "记不住 WinHTTP 会话上下文：" + to_utf8_safe(last_error_text(code)));
    }

    // 会话句柄的强引用：只有它的 HANDLE_CLOSING 才还这一份。
    {
        std::lock_guard<std::mutex> guard(ctx->mutex);
        ctx->open_handles = 1;
    }
    ctx->add_ref();

    // WinHTTP 自己的四段超时只是兜底：真正的整次截止由驱动线程守，取消靠关请求句柄。
    ::WinHttpSetTimeouts(session, to_timeout_ms(budget), to_timeout_ms(budget),
                         to_timeout_ms(budget), to_timeout_ms(budget));

    auto timeout_error = [&spec, budget] {
        if (spec.mode == ResponseMode::Sse) {
            return fail(HttpFailure::Timeout,
                        "SSE 流空闲超过 " + std::to_string(kSseIdleTimeoutMs) + " ms");
        }
        return fail(HttpFailure::Timeout,
                    "超过 " + std::to_string(budget) + " ms 整次取数预算");
    };

    HttpResult result;
    std::wstring current = url;
    int redirects = 0;

    HINTERNET connection = nullptr;
    HINTERNET request = nullptr;

    // 新建的句柄：先记下“它那一份引用”，再挂上下文。挂上下文之前没有任何操作在途，
    // 所以不会有回调抢在前面。挂不上就自己把这一份还掉，避免引用泄漏。
    auto adopt_handle = [&](HINTERNET handle) -> bool {
        {
            std::lock_guard<std::mutex> guard(ctx->mutex);
            ++ctx->open_handles;
        }
        ctx->add_ref();
        if (set_context(handle, ctx)) {
            return true;
        }
        {
            std::lock_guard<std::mutex> guard(ctx->mutex);
            if (ctx->open_handles > 0) {
                --ctx->open_handles;
            }
        }
        ctx->release();
        return false;
    };

    // 发起一个操作并等它的完成通知。issue 返回 FALSE 时只有 ERROR_IO_PENDING 是正常的：
    // 异步模式下所有请求操作的完成都靠回调。
    auto finish_wait = [&](WaitResult waited, HttpFailure fallback,
                           std::string const& what) -> bool {
        switch (waited) {
            case WaitResult::Signaled:
                return true;
            case WaitResult::Timeout:
                result = timeout_error();
                return false;
            case WaitResult::Aborted:
                result = fail(HttpFailure::Aborted, "取数已取消");
                return false;
            case WaitResult::Failed: {
                DWORD code = 0;
                {
                    std::lock_guard<std::mutex> guard(ctx->mutex);
                    code = ctx->failed_code;
                }
                if (code == ERROR_WINHTTP_TIMEOUT) {
                    result = timeout_error();
                } else {
                    result = fail(classify(code, fallback),
                                  what + "失败：" + to_utf8_safe(last_error_text(code)));
                }
                return false;
            }
        }
        return false;
    };

    auto close_hop = [&] {
        // 顺序固定：先请求、再连接；会话留到整次取数结束。每个句柄只关一次。
        if (request != nullptr) {
            ::WinHttpCloseHandle(request);
            request = nullptr;
        }
        if (connection != nullptr) {
            ::WinHttpCloseHandle(connection);
            connection = nullptr;
        }
    };

    for (;;) {
        if (abort != nullptr && abort->load()) {
            result = fail(HttpFailure::Aborted, "取数已取消");
            break;
        }
        if (deadline - now_ms() <= 0) {
            result = timeout_error();
            break;
        }

        UrlParts parts;
        std::wstring url_error;
        if (!url_crack(current, parts, url_error)) {
            result = fail(HttpFailure::InvalidUrl, to_utf8_safe(url_error));
            break;
        }

        connection = ::WinHttpConnect(session, parts.host.c_str(), parts.port, 0);
        if (connection == nullptr) {
            DWORD const code = ::GetLastError();
            result = fail(classify(code, HttpFailure::Connect),
                          "连接失败：" + to_utf8_safe(last_error_text(code)));
            break;
        }
        if (!adopt_handle(connection)) {
            result = fail(HttpFailure::Connect, "记不住 WinHTTP 连接上下文");
            break;
        }

        request = ::WinHttpOpenRequest(connection, spec.method, parts.path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       parts.secure ? WINHTTP_FLAG_SECURE : 0);
        if (request == nullptr) {
            DWORD const code = ::GetLastError();
            result = fail(classify(code, HttpFailure::Connect),
                          "建不了请求：" + to_utf8_safe(last_error_text(code)));
            break;
        }
        if (!adopt_handle(request)) {
            result = fail(HttpFailure::Connect, "记不住 WinHTTP 请求上下文");
            break;
        }

        // 重定向由这一层自己跟：策略设为“从不自动跟”，这样每一跳的协议都能自己检查。
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        ::WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));

        // 1) 发送请求（POST 带请求体与 Content-Type；SSE 带标准 Accept；普通 GET 两者都没有）
        std::wstring headers;
        if (!spec.content_type.empty()) {
            headers += L"Content-Type: " + spec.content_type + L"\r\n";
        }
        if (!spec.accept.empty()) {
            headers += L"Accept: " + spec.accept + L"\r\n";
        }
        reset_flags(*ctx, request);
        if (::WinHttpSendRequest(request,
                                 headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                                 headers.empty() ? 0 : -1L,
                                 spec.body.empty() ? WINHTTP_NO_REQUEST_DATA
                                                   : static_cast<LPVOID>(
                                                         const_cast<char*>(spec.body.data())),
                                 static_cast<DWORD>(spec.body.size()),
                                 static_cast<DWORD>(spec.body.size()), 0) == FALSE) {
            DWORD const code = ::GetLastError();
            if (code != ERROR_IO_PENDING) {
                result = fail(classify(code, HttpFailure::Send),
                              "请求发送失败：" + to_utf8_safe(last_error_text(code)));
                break;
            }
        }
        if (!finish_wait(wait_for(*ctx, kFlagSendComplete, deadline, abort), HttpFailure::Send,
                         "请求发送")) {
            break;
        }

        // 2) 接收响应头
        reset_flags(*ctx, request);
        if (::WinHttpReceiveResponse(request, nullptr) == FALSE) {
            DWORD const code = ::GetLastError();
            if (code != ERROR_IO_PENDING) {
                result = fail(classify(code, HttpFailure::Receive),
                              "没有收到响应：" + to_utf8_safe(last_error_text(code)));
                break;
            }
        }
        if (!finish_wait(wait_for(*ctx, kFlagHeaders, deadline, abort), HttpFailure::Receive,
                         "接收响应")) {
            break;
        }

        DWORD status = 0;
        DWORD status_size = sizeof(status);
        if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                                  WINHTTP_NO_HEADER_INDEX) == FALSE) {
            DWORD const code = ::GetLastError();
            result = fail(classify(code, HttpFailure::Receive),
                          "读不到响应状态码：" + to_utf8_safe(last_error_text(code)));
            break;
        }

        if (is_redirect_status(status)) {
            if (!spec.follow_redirects) {
                // 指令回传与 SSE 都不跟随重定向：307/308 会把请求发到别的主机，SSE 也会漏掉
                // 原地址的完整树；配置里保存的地址才是唯一目标。
                result = fail(HttpFailure::Redirect,
                              "上游返回 " + std::to_string(status) + "，该请求不跟随重定向",
                              static_cast<long>(status));
                break;
            }
            std::wstring location;
            if (!query_location(request, location)) {
                result = fail(HttpFailure::Status,
                              "上游返回 " + std::to_string(status) + " 但没有 Location",
                              static_cast<long>(status));
                break;
            }
            if (redirects >= limits.max_redirects) {
                result = fail(HttpFailure::Redirect,
                              "重定向超过 " + std::to_string(limits.max_redirects) + " 跳",
                              static_cast<long>(status));
                break;
            }
            std::wstring next;
            std::wstring resolve_error;
            if (!url_resolve(current, location, next, resolve_error)) {
                result = fail(HttpFailure::Redirect, "无法解析重定向目标：" + to_utf8_safe(resolve_error),
                              static_cast<long>(status));
                break;
            }
            UrlParts next_parts;
            if (!url_crack(next, next_parts, resolve_error)) {
                result = fail(HttpFailure::Redirect,
                              "重定向目标不合法：" + to_utf8_safe(resolve_error),
                              static_cast<long>(status));
                break;
            }
            if (parts.secure && !next_parts.secure) {
                result = fail(HttpFailure::Redirect, "禁止从 HTTPS 降级到 HTTP",
                              static_cast<long>(status));
                break;
            }
            ++redirects;
            current = std::move(next);
            close_hop();  // 这一跳的句柄立刻收掉，下一跳重新建连接
            continue;
        }

        result.status = static_cast<long>(status);
        // 取数与 SSE 只认 200（204 / 304 都不是快照/流）；指令回传认 2xx（201 / 202 / 204 都
        // 表示收下了，而且它根本不看正文）。
        bool const acceptable = spec.mode == ResponseMode::Drain
                                    ? (status >= 200 && status < 300)
                                    : status == 200;
        if (!acceptable) {
            // 204 / 304 / 3xx（没有 Location）/ 4xx / 5xx 都不是合法的成功应答。
            result = fail(HttpFailure::Status, "上游状态码 " + std::to_string(status),
                          static_cast<long>(status));
            break;
        }

        if (spec.mode == ResponseMode::Sse) {
            std::wstring content_type;
            if (!query_header_string(request, WINHTTP_QUERY_CONTENT_TYPE, content_type)) {
                result = fail(HttpFailure::Receive,
                              "SSE 响应缺少 Content-Type: text/event-stream",
                              static_cast<long>(status));
                break;
            }
            std::string content_type_error;
            if (!validate_sse_content_type(content_type, content_type_error)) {
                result = fail(HttpFailure::Receive, content_type_error, static_cast<long>(status));
                break;
            }

            SseParser parser;
            bool stream_done = false;
            bool stream_failed = false;
            bool stopped_by_callback = false;
            for (;;) {
                reset_flags(*ctx, request);
                if (::WinHttpQueryDataAvailable(request, nullptr) == FALSE) {
                    DWORD const code = ::GetLastError();
                    if (code != ERROR_IO_PENDING) {
                        result = fail(classify(code, HttpFailure::Receive),
                                      "读取 SSE 响应长度失败：" +
                                          to_utf8_safe(last_error_text(code)));
                        stream_failed = true;
                        break;
                    }
                }
                if (!finish_wait(wait_for(*ctx, kFlagDataAvailable, deadline, abort),
                                 HttpFailure::Receive, "读取 SSE 响应长度")) {
                    stream_failed = true;
                    break;
                }

                DWORD const available = read_available(*ctx);
                if (available == 0) {
                    stream_done = true;
                    break;
                }
                DWORD const want = available < kSseReadChunkBytes ? available : kSseReadChunkBytes;
                unsigned char* const scratch = prepare_read_scratch(*ctx, want);
                reset_flags(*ctx, request);
                if (::WinHttpReadData(request, scratch, want, nullptr) == FALSE) {
                    DWORD const code = ::GetLastError();
                    if (code != ERROR_IO_PENDING) {
                        result = fail(classify(code, HttpFailure::Receive),
                                      "读取 SSE 响应失败：" +
                                          to_utf8_safe(last_error_text(code)));
                        stream_failed = true;
                        break;
                    }
                }
                if (!finish_wait(wait_for(*ctx, kFlagReadComplete, deadline, abort),
                                 HttpFailure::Receive, "读取 SSE 响应")) {
                    stream_failed = true;
                    break;
                }
                DWORD const read = read_bytes_read(*ctx);
                if (read == 0) {
                    stream_done = true;
                    break;
                }
                // 任何字节（包括注释心跳）都算这一条流还活着；下一次等待重新获得完整 45 秒。
                deadline = now_ms() + kSseIdleTimeoutMs;
                SseAction action = SseAction::Continue;
                try {
                    action = parser.feed(
                        std::string_view(reinterpret_cast<char const*>(scratch),
                                         static_cast<std::size_t>(read)),
                        *spec.on_sse_data);
                } catch (...) {
                    // 回调是可替换的用户代码；抛出时也要走正常收尾，关掉在途句柄并归还上下文。
                    result = fail(HttpFailure::Internal, "SSE 数据回调抛出异常",
                                  static_cast<long>(status));
                    stream_failed = true;
                    break;
                }
                if (action == SseAction::Stop) {
                    stopped_by_callback = true;
                    break;
                }
                if (action == SseAction::Failed) {
                    result = fail(parser.failure, parser.error, static_cast<long>(status));
                    stream_failed = true;
                    break;
                }
            }
            if (stream_failed) {
                break;
            }
            if (!stopped_by_callback) {
                if (!stream_done) {
                    result = timeout_error();
                    break;
                }
                if (parser.finish() == SseAction::Failed) {
                    result = fail(parser.failure, parser.error, static_cast<long>(status));
                    break;
                }
            }
            result.status = static_cast<long>(status);
            result.ok = true;
            result.failure = HttpFailure::None;
            break;
        }

        // 3) 逐块读正文（边读边判上限）。读到的字节先落在上下文持有的 read_scratch 上，
        //    读完成之后才拷进 body：取消时在途的那次读仍然有合法的内存可写。
        //    指令回传不需要正文，但仍然读掉丢弃（让连接正常收尾），并且封顶——
        //    目的是“把服务器的话收干净”，不是收下它。
        std::string body;
        std::size_t drained = 0;
        std::size_t const drain_cap = limits.max_body_bytes < kMaxDrainedBytes
                                          ? limits.max_body_bytes
                                          : kMaxDrainedBytes;
        bool body_done = false;
        bool body_failed = false;
        for (;;) {
            reset_flags(*ctx, request);
            // 异步操作：OUT 参数必须是 NULL（官方安全须知），字节数从完成通知里取。
            if (::WinHttpQueryDataAvailable(request, nullptr) == FALSE) {
                DWORD const code = ::GetLastError();
                if (code != ERROR_IO_PENDING) {
                    result = fail(classify(code, HttpFailure::Receive),
                                  "读取响应长度失败：" + to_utf8_safe(last_error_text(code)));
                    body_failed = true;
                    break;
                }
            }
            if (!finish_wait(wait_for(*ctx, kFlagDataAvailable, deadline, abort),
                             HttpFailure::Receive, "读取响应长度")) {
                body_failed = true;
                break;
            }

            DWORD const available = read_available(*ctx);
            if (available == 0) {
                body_done = true;
                break;
            }
            if (body.size() + available > limits.max_body_bytes) {
                result = fail(HttpFailure::TooLarge,
                              "正文超过 " + std::to_string(limits.max_body_bytes) + " 字节");
                body_failed = true;
                break;
            }

            unsigned char* const scratch = prepare_read_scratch(*ctx, available);
            reset_flags(*ctx, request);
            if (::WinHttpReadData(request, scratch, available, nullptr) == FALSE) {
                DWORD const code = ::GetLastError();
                if (code != ERROR_IO_PENDING) {
                    result = fail(classify(code, HttpFailure::Receive),
                                  "读取响应失败：" + to_utf8_safe(last_error_text(code)));
                    body_failed = true;
                    break;
                }
            }
            if (!finish_wait(wait_for(*ctx, kFlagReadComplete, deadline, abort),
                             HttpFailure::Receive, "读取响应")) {
                body_failed = true;
                break;
            }

            DWORD const read = read_bytes_read(*ctx);
            if (read > 0) {
                if (spec.mode == ResponseMode::FullBody) {
                    body.append(reinterpret_cast<char const*>(scratch),
                                static_cast<std::size_t>(read));
                } else {
                    drained += static_cast<std::size_t>(read);
                    if (drained >= drain_cap) {
                        body_done = true;  // 收够了：剩下的不要了，直接结束这一跳
                        break;
                    }
                }
            }
            if (read == 0) {
                body_done = true;
                break;
            }
        }
        if (body_failed) {
            break;
        }
        if (!body_done) {
            result = timeout_error();
            break;
        }

        if (spec.mode == ResponseMode::FullBody && body.empty()) {
            result = fail(HttpFailure::Empty, "响应正文是空的");
            break;
        }
        result.ok = true;
        result.failure = HttpFailure::None;
        if (spec.mode == ResponseMode::FullBody) {
            result.body = std::move(body);
        }
        break;
    }

    // 收尾：把这一跳还没收的句柄按固定顺序关掉。取消/超时就是在这里请求取消
    // （异步操作未完成时关闭相关句柄是文档化的取消方式，而驱动线程此刻没有在 WinHTTP 里）。
    close_hop();
    ::WinHttpCloseHandle(session);
    wait_for_close(*ctx);
    ctx->release();  // 驱动线程那一份；还有句柄未收完时对象继续活着
    return result;
}

}  // namespace

HttpResult http_get(std::wstring const& url, HttpLimits const& limits,
                    std::atomic<bool> const* abort) {
    return run_request(url, RequestSpec{}, limits, abort);
}

HttpResult http_post(std::wstring const& url, std::string const& body, HttpLimits const& limits,
                     std::atomic<bool> const* abort) {
    RequestSpec spec;
    spec.method = L"POST";
    spec.body = body;
    spec.content_type = L"application/json";
    spec.follow_redirects = false;  // 指令只能回到保存的那份地址
    spec.mode = ResponseMode::Drain;  // 2xx 就是“收下了”，正文读掉丢弃
    return run_request(url, spec, limits, abort);
}

HttpResult http_sse(std::wstring const& url,
                    std::function<bool(std::string_view)> const& on_data,
                    std::atomic<bool> const* abort) {
    if (!on_data) {
        return fail(HttpFailure::Internal, "缺少 SSE 数据回调");
    }
    RequestSpec spec;
    spec.accept = L"text/event-stream";
    spec.follow_redirects = false;  // SSE 必须来自保存的原地址，不能跟着 3xx 换源
    spec.mode = ResponseMode::Sse;
    spec.on_sse_data = &on_data;
    HttpLimits limits;
    limits.timeout_ms = kSseIdleTimeoutMs;
    limits.max_body_bytes = kMaxBodyBytes;
    limits.max_redirects = 0;
    return run_request(url, spec, limits, abort);
}

}  // namespace deskfeed
