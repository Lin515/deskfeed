#include "master/master.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/health.h"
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
#include "master/taskbar_supervisor.h"
#include "net/http_client.h"
#include "net/url.h"
#include "platform/console.h"
#include "platform/log.h"
#include "platform/paths.h"
#include "platform/screens.h"
#include "platform/shell_open.h"
#include "platform/user_scope.h"
#include "platform/win32_util.h"
#include "widget/preferences.h"
#include "widget/window.h"

namespace deskfeed {
namespace {

constexpr UINT kMsgFetchDone = WM_APP + 1;   // 唤醒消息，不带载荷（结果在有界队列里）
constexpr UINT kMsgBindingExit = WM_APP + 2; // wParam = 绑定代次
constexpr UINT kMsgQuit = WM_APP + 3;
// 任务栏组件（载荷 DLL）提出的动作请求。控制窗口过程只**投递**这两条消息就返回，
// 真正的取数/显窗在主循环里做：窗口过程在 SendMessageTimeoutW 的调用方线程上，
// 在那里做网络或磁盘工作会把别人的 UI 线程按 3 秒的预算挂住。
constexpr UINT kMsgRefreshRequested = WM_APP + 4;
constexpr UINT kMsgShowRequested = WM_APP + 5;
// 菜单连接线程有事件（菜单、结果、连接状态）：唤醒消息同样**不带指针**，事件在下面的队列里。
constexpr UINT kMsgMenuEvent = WM_APP + 6;
// 菜单指令 POST 线程结束：唤醒消息同样**不带指针**，结果在下面的队列里。
constexpr UINT kMsgMenuPostDone = WM_APP + 11;
// 任务栏/悬浮窗菜单点中了一个生产端叶子：控制通道与窗口回调只把（菜单根 id、节点 id）
// 排进队列，主循环再按当前菜单树解析并提交。
constexpr UINT kMsgMenuCommand = WM_APP + 7;
// 心跳：主循环在嵌套模态循环（右键菜单的 TrackPopupMenu）期间跑不到，靠这个定时器把状态机
// 继续推下去。1 s 只是“模态期间”的兜底粒度；没有模态时主循环自己按精确的到期时刻醒来，
// 心跳只做一次空转（revision 没变就不发帧，代价可以忽略）。
constexpr UINT kHeartbeatMs = 1000;
constexpr unsigned kControlSendTimeoutMs = 3000;
constexpr unsigned kShutdownJoinMs = 2000;
// 菜单源的连接、重连与指令回传。菜单与读数健康无关：断开时菜单保留并置灰，换源/清空才清空。
constexpr long long kMenuReconnectMinMs = 200;
constexpr long long kMenuReconnectMaxMs = 5000;
constexpr long long kMenuPostTimeoutMs = 5000;    // 提交一条指令的整次墙钟预算
constexpr long long kMenuResultTimeoutMs = 30000;  // 收到 202 之后等 command.result 的上限（生产端操作可能较慢）
constexpr std::size_t kMaxMenuPending = 32;       // 同时在等的指令上限（每项独立，不会堵别的项）
constexpr std::size_t kMaxMenuEvents = 64;        // 连接线程 → 主进程的事件队列上限
constexpr std::size_t kMaxMenuPostOutcomes = 64;  // POST 线程 → 主进程的完成队列上限
// 菜单点击的初始交接队列上限：满了丢最旧的一条并显式记日志（不合并不同点击）。
constexpr std::size_t kMaxPendingMenuClicks = 8;
// 悬浮窗自己的窗口类名基础部分（与隔离实例的 scope 一起由 scoped_name 展开，见
// platform/paths.h）。控制窗口用 DeskFeedControl，这里的窗口只有主进程自己用。
constexpr wchar_t kWidgetWindowClassBase[] = L"DeskFeedWidget";
// 同时在跑的“有效”取数上限。取消现在是真的（HTTP 层到点或被要求就关掉在途请求句柄），
// 所以一个被放弃的作业只占几十毫秒；它不再挡着新源的首取——名额按 active 计数，
// 一取消就释放。kMaxFetchJobs 是作业记录的硬上限，只用来兜住极端情况下的堆积。
constexpr std::size_t kMaxLiveFetches = 2;
constexpr std::size_t kMaxFetchJobs = 8;

// 测试注入点最多同时延迟这么多条退出消息（见 Master 的 defer_quits_）：到顶就当场消费，
// 队列不会无界增长。
constexpr std::size_t kMaxDeferredQuits = 8;
// 延迟注入点允许的最大毫秒数（只对 scope 非空 + headless 生效）。
constexpr long long kMaxDeferQuitMs = 10000;

long long monotonic_ms() { return static_cast<long long>(::GetTickCount64()); }

// 健康/到期用的是快照里的绝对时间（Unix 毫秒），所以这一层必须有真实的墙钟；
// 调度与超时用单调时钟（monotonic_ms），两者不能混用，也不能互相换算。
long long wall_ms() {
    FILETIME file_time{};
    ::GetSystemTimeAsFileTime(&file_time);
    ULARGE_INTEGER value{};
    value.LowPart = file_time.dwLowDateTime;
    value.HighPart = file_time.dwHighDateTime;
    return static_cast<long long>(value.QuadPart / 10000ULL) - 11644473600000LL;
}

std::wstring redact(std::wstring const& url) {
    bool removed = false;
    std::wstring const out = url_redact(url, &removed);
    return out;
}

std::string json_escape(std::string const& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (unsigned char const byte : text) {
        switch (byte) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (byte < 0x20) {
                    char buffer[8]{};
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", byte);
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(byte));
                }
        }
    }
    return out;
}

std::string json_string(std::string const& text) { return "\"" + json_escape(text) + "\""; }

std::string json_wstring(std::wstring const& text) { return json_string(utf8_from_wide(text)); }

// 隔离实例专用开关用的环境变量读取。只给测试失败注入点用；生产实例根本不查它。
std::wstring read_test_environment(std::wstring const& name) {
    wchar_t buffer[64]{};
    DWORD const chars =
        ::GetEnvironmentVariableW(name.c_str(), buffer, static_cast<DWORD>(std::size(buffer)));
    if (chars == 0 || chars >= std::size(buffer)) {
        return std::wstring();
    }
    return std::wstring(buffer, chars);
}

// `[taskbar] component` 的读取：只认 true / false（大小写不敏感），缺省 true，写坏的值按缺省
// 处理。口径与 widget/preferences.cpp 的 read_bool 一致，免得同一个键出现两种解释。
// 这一份是**用户的持久意图**；它和“本次运行有没有能力提供”是两件事（见 Master 的成员说明）。
bool read_taskbar_component_intent(SettingsFile const* settings) {
    if (settings == nullptr) {
        return true;
    }
    std::wstring text;
    if (!settings->get(L"taskbar", L"component", text)) {
        return true;
    }
    std::wstring body;
    for (wchar_t const ch : text) {
        if (ch != L' ' && ch != L'\t') {
            body.push_back(ch);
        }
    }
    if (_wcsicmp(body.c_str(), L"true") == 0) {
        return true;
    }
    if (_wcsicmp(body.c_str(), L"false") == 0) {
        return false;
    }
    return true;
}

// `[taskbar] screens` 的读取。`configured=false` 表示键不存在（按“仅主屏”的向后兼容缺省）；
// `configured=true` 且 ids 为空表示用户明确关闭了所有任务栏显示。
// 非空但整行都解析不出合法标识时按缺省处理，不让一行坏值把显示意外关掉。
struct TaskbarScreensConfig {
    bool configured = false;
    std::vector<std::wstring> ids;
};

TaskbarScreensConfig read_taskbar_screens_config(SettingsFile const* settings) {
    TaskbarScreensConfig config;
    if (settings == nullptr) {
        return config;
    }
    std::wstring text;
    if (!settings->get(L"taskbar", L"screens", text)) {
        return config;
    }
    bool malformed = false;
    config.ids = parse_taskbar_screen_list(text, &malformed);
    if (config.ids.empty() && malformed && !text.empty()) {
        // 整行都解析不出来：按缺省（仅主屏）处理，不让一行坏值把显示意外关掉。
        // 这里不写日志：本函数每轮 pump 都会被调用，坏配置不能让日志每秒刷一行。
        return TaskbarScreensConfig{};
    }
    config.configured = true;
    return config;
}

// 配置的“生效集合”：没有 `[taskbar] screens` 键时是当前主屏（与旧行为一致），
// 而不是“所有屏幕”。明确写成空表则返回空表（用户选择不在任何任务栏显示）。
std::vector<std::wstring> effective_taskbar_screens(SettingsFile const* settings, bool& configured) {
    TaskbarScreensConfig const config = read_taskbar_screens_config(settings);
    configured = config.configured;
    if (config.configured) {
        return config.ids;
    }
    std::wstring const primary = primary_screen_id();
    if (primary.empty()) {
        return {};
    }
    return {primary};
}

struct FetchOutcome {
    std::uint64_t job_id = 0;
    std::uint64_t generation = 0;
    HttpResult http;
    ValidationResult validation;
    Snapshot snapshot;
};

// 取数结果从工作线程交回主进程的唯一通道：**有界队列** + 一条不带指针的唤醒消息。
//
// 上限就是作业记录的硬上限：同时在跑的作业不可能比它多，超了只可能是重复投递。
constexpr std::size_t kOutcomeQueueMax = kMaxFetchJobs;
//
// 为什么不是“PostMessage 一个 new 出来的指针”：主进程的消息可能被**嵌套模态循环**派发
// （右键菜单的 TrackPopupMenu 就在主进程线程上开一个模态循环）。带指针的 WM_APP 一旦落进
// 那个循环，只有控制窗口过程认识它才行；落到 DefWindowProc 上指针就被静默丢掉——结果丢失，
// 还漏一块内存。所以这里把结果放进队列，唤醒消息的 wParam/lParam 一个字节的载荷都不带：
// 谁派发这条消息都只会触发“去队列里取”，取不到东西也不会丢任何指针。
//
// **生命周期**：这个对象用 shared_ptr 共享所有权——主进程持一份，每个工作线程在它整个运行
// 期间也持一份。主进程收尾时只是停止接受新结果并丢掉自己那一份；只要还有线程没真正 return，
// 队列（连同它那把锁）就还活着。绝不允许出现“主进程析构了队列，而某个迟到的线程还在往里
// push”的那种 use-after-free：收尾那 2 秒的等待是兜底，不是生命周期保证。
class OutcomeQueue {
public:
    static std::shared_ptr<OutcomeQueue> create() {
        // 不能用 make_shared：构造函数/析构函数是私有的，要的就是“只能从这里建”。
        return std::shared_ptr<OutcomeQueue>(new OutcomeQueue());
    }

    ~OutcomeQueue() { ::DeleteCriticalSection(&lock_); }

    OutcomeQueue(OutcomeQueue const&) = delete;
    OutcomeQueue& operator=(OutcomeQueue const&) = delete;

    // 主进程不再接受新结果。之后工作线程入队一律被拒（它们自己会按“入队失败”处理）。
    void stop_accepting() {
        ::EnterCriticalSection(&lock_);
        accepting_ = false;
        items_.clear();
        ::LeaveCriticalSection(&lock_);
    }

    // 入队。满员或已经停止接受时返回 false（调用方据此把这次取数当失败收尾）。
    // RAII 持有锁：即使 vector 的扩容抛异常，锁也一定会释放。
    bool push(std::unique_ptr<FetchOutcome> outcome) {
        CriticalSectionGuard const guard(lock_);
        if (!accepting_ || items_.size() >= kOutcomeQueueMax) {
            return false;
        }
        items_.push_back(std::move(outcome));
        return true;
    }

    // 取走一条。空队列返回 nullptr。
    std::unique_ptr<FetchOutcome> pop() {
        CriticalSectionGuard const guard(lock_);
        if (items_.empty()) {
            return nullptr;
        }
        std::unique_ptr<FetchOutcome> outcome = std::move(items_.front());
        items_.erase(items_.begin());
        return outcome;
    }

private:
    OutcomeQueue() {
        // 顺序是有意的：**先 reserve，再建锁**。
        //
        // vector::reserve 失败会抛 std::bad_alloc，而构造函数一旦抛出，析构函数**不会**被调用
        // （对象从未构造完成），于是先建好的 CRITICAL_SECTION 就没人 DeleteCriticalSection 了。
        // 反过来先 reserve：分配失败时还没有任何需要归还的资源，构造失败是干净的。
        // 这里不存在“先拿锁再分配”的逆序问题——reserve 不碰锁，锁也只在成员函数里用。
        items_.reserve(kOutcomeQueueMax);
        // 预分配之后 push 不会再扩容（满员由 kOutcomeQueueMax 提前挡住），push 里因此不分配。
        ::InitializeCriticalSection(&lock_);
    }

    // 一把锁的 RAII 帮手：这个文件里只有这一处用到锁，不值得单开一个头。
    class CriticalSectionGuard {
    public:
        explicit CriticalSectionGuard(CRITICAL_SECTION& lock) : lock_(lock) {
            ::EnterCriticalSection(&lock_);
        }
        ~CriticalSectionGuard() { ::LeaveCriticalSection(&lock_); }
        CriticalSectionGuard(CriticalSectionGuard const&) = delete;
        CriticalSectionGuard& operator=(CriticalSectionGuard const&) = delete;

    private:
        CRITICAL_SECTION& lock_;
    };

    CRITICAL_SECTION lock_{};
    bool accepting_ = true;
    std::vector<std::unique_ptr<FetchOutcome>> items_;
};

struct FetchJobContext {
    std::uint64_t job_id = 0;
    std::uint64_t generation = 0;
    std::wstring url;
    HttpLimits limits;
    std::shared_ptr<std::atomic<bool>> abort;
    HWND notify = nullptr;
    // 这个线程**自己持有一份**队列所有权：只要它还没 return，队列与那把锁就不会被销毁。
    std::shared_ptr<OutcomeQueue> queue;
    // 结果没能入队（满员 / 已经停止接受 / 线程内异常）时置起来：主进程据此立刻把这次取数
    // 当失败收尾并释放名额，不用干等墙钟预算。
    std::shared_ptr<std::atomic<bool>> finished_without_result;
    // 测试失败注入点（见 Master::test_refuse_outcome_）：让这一次的入队**必定失败**，
    // 用来覆盖“结果没能交回主进程 ⇒ 立刻按内部失败收尾”这条路径。只在隔离实例里为真。
    bool refuse_outcome = false;
};

// 工作线程的实际工作体。它**不是**异常边界，调用方 `fetch_thread_entry` 才是。
//
// 这里保留一条**诊断用**的内层 catch（把异常降级成一条带 what() 的“内部失败”结果），因为它
// 能给出可读的原因。但它不构成安全边界：`std::string` 拼接与 `what()` 自己也会抛。
void fetch_worker_body(FetchJobContext* context, std::shared_ptr<OutcomeQueue> const& queue) {
    auto outcome = std::make_unique<FetchOutcome>();
    outcome->job_id = context->job_id;
    outcome->generation = context->generation;
    bool failed = false;
    try {
        outcome->http = http_get(context->url, context->limits, context->abort.get());
        if (outcome->http.ok) {
            outcome->validation = snapshot_validate(outcome->http.body, outcome->snapshot);
        }
    } catch (std::exception const& error) {
        outcome->http = HttpResult{};
        outcome->http.ok = false;
        outcome->http.failure = HttpFailure::None;
        outcome->http.error = std::string("取数线程内异常：") + error.what();
        failed = true;
    } catch (...) {
        outcome->http = HttpResult{};
        outcome->http.ok = false;
        outcome->http.failure = HttpFailure::None;
        outcome->http.error = "取数线程内未知异常";
        failed = true;
    }
    if (failed) {
        outcome->http.failure = HttpFailure::Aborted;  // 主进程按“内部失败”收尾，不当成上游错误
    }

    // 入队；队列满了或已经停止接受就把这块结果丢掉（有上限的降级，绝不无界增长），
    // 并置 finished_without_result 让主进程立刻收尾这次取数。
    bool queued = false;
    if (queue && !context->refuse_outcome) {
        queued = queue->push(std::move(outcome));
    }
    if (!queued) {
        log_format(L"fetch: 结果没能入队，丢弃 job %llu 的结果", context->job_id);
        if (context->finished_without_result) {
            context->finished_without_result->store(true);
        }
    }
    ::PostMessageW(context->notify, kMsgFetchDone, 0, 0);  // 只叫醒，不带指针
}

// 工作线程入口：这里是**普通线程的真实出口**，异常一旦跨出去就是 std::terminate（整个主进程
// 直接没）。所以整个函数体都压在一条最外层边界里，包括以前漏在外面的三处：
//   * `std::make_unique<FetchOutcome>()`（分配失败）；
//   * 诊断 catch 里的 `std::string` 拼接与 `what()`（它们自己也会抛）；
//   * `queue->push`，以及入队失败时的 `log_format`。
// 最外层 catch 只做两件**不分配、不记日志、不碰别的对象**的事：置“结果没能入队”标志、投递
// 一条不带指针的唤醒消息。这不是一套 OOM 兜底框架，只保证当前这条 OS 线程有一个安全的出口；
// `context` 这个 unique_ptr 由本函数持有（在边界之外），无论走哪条路都会安全析构。
DWORD WINAPI fetch_thread_entry(void* parameter) {
    std::unique_ptr<FetchJobContext> context(static_cast<FetchJobContext*>(parameter));
    try {
        if (context) {
            std::shared_ptr<OutcomeQueue> const queue = context->queue;
            fetch_worker_body(context.get(), queue);
        }
    } catch (...) {
        // 能走到这里，说明工作体在“结果成功入队”之前就抛了：push 成功之后只剩原子写与一次
        // PostMessageW，两者都不抛。所以置这个标志不会把一条已经交回来的结果误判成丢失。
        if (context) {
            if (context->finished_without_result) {
                context->finished_without_result->store(true);
            }
            if (context->notify != nullptr) {
                ::PostMessageW(context->notify, kMsgFetchDone, 0, 0);
            }
        }
    }
    return 0;
}

FailureKind failure_from_http(HttpFailure failure) {
    switch (failure) {
        case HttpFailure::InvalidUrl: return FailureKind::Transport;
        case HttpFailure::Connect: return FailureKind::Transport;
        case HttpFailure::Timeout: return FailureKind::Timeout;
        case HttpFailure::Send: return FailureKind::Transport;
        case HttpFailure::Receive: return FailureKind::Transport;
        case HttpFailure::Redirect: return FailureKind::Redirect;
        case HttpFailure::Status: return FailureKind::HttpStatus;
        case HttpFailure::TooLarge: return FailureKind::TooLarge;
        case HttpFailure::Empty: return FailureKind::Validation;
        case HttpFailure::Aborted: return FailureKind::None;
        case HttpFailure::Internal: return FailureKind::Internal;
        case HttpFailure::None: return FailureKind::None;
    }
    return FailureKind::Transport;
}

FailureKind failure_from_validation(ValidationKind kind) {
    switch (kind) {
        case ValidationKind::Encoding: return FailureKind::Encoding;
        case ValidationKind::TooLarge: return FailureKind::TooLarge;
        case ValidationKind::Parse: return FailureKind::Parse;
        default: return FailureKind::Validation;
    }
}

// ---------- 菜单源（独立 SSE 连接与指令回传）----------
//
// 菜单源独立于读数：GET SSE 收完整菜单与执行结果，POST JSON 提交点击指令；两者都打到同一份
// 菜单地址且不跟随重定向。连接线程只做网络与逐条校验，把事件推进有界队列并投递不带指针的
// 唤醒消息；状态机、pending 与显示帧合成全部留在主进程线程上。

struct MenuWorkerControl {
    std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
    bool resync = false;
    std::atomic<bool> abort{false};

    void request_resync() {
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
    void request_stop() {
        {
            std::lock_guard<std::mutex> guard(mutex);
            stop = true;
            resync = true;
        }
        abort.store(true);
        cv.notify_all();
    }
    bool begin_attempt() {
        std::lock_guard<std::mutex> guard(mutex);
        if (stop) {
            return false;
        }
        resync = false;
        abort.store(false);
        return true;
    }
    bool stopped() {
        std::lock_guard<std::mutex> guard(mutex);
        return stop;
    }
    bool end_attempt() {
        std::lock_guard<std::mutex> guard(mutex);
        bool const wanted = resync;
        resync = false;
        return wanted;
    }
    bool wait_backoff_ms(long long ms, bool& wake_resync) {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_for(lock, std::chrono::milliseconds(ms), [this] { return stop || resync; });
        wake_resync = resync;
        resync = false;
        return !stop;
    }
};

struct MenuIncoming {
    enum class Kind { Connecting, Snapshot, Result, Disconnected };
    Kind kind = Kind::Connecting;
    std::uint64_t generation = 0;
    MenuEvent event;
    std::string detail;
};

// 连接/POST 线程 → 主进程的有界队列：一条不带指针的唤醒消息 + 共享所有权的队列，
// 所以嵌套模态循环吞掉唤醒消息也不会丢指针或丢结果；主进程停止接受后队列由线程自己持有。
template <typename T>
class BoundedQueue {
public:
    static std::shared_ptr<BoundedQueue<T>> create(std::size_t capacity) {
        return std::shared_ptr<BoundedQueue<T>>(new BoundedQueue<T>(capacity));
    }
    ~BoundedQueue() = default;
    BoundedQueue(BoundedQueue const&) = delete;
    BoundedQueue& operator=(BoundedQueue const&) = delete;

    void stop_accepting() {
        std::lock_guard<std::mutex> guard(mutex_);
        accepting_ = false;
        items_.clear();
    }
    bool push(std::unique_ptr<T> item) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!accepting_ || items_.size() >= capacity_) {
            return false;
        }
        items_.push_back(std::move(item));
        return true;
    }
    std::unique_ptr<T> pop() {
        std::lock_guard<std::mutex> guard(mutex_);
        if (items_.empty()) {
            return nullptr;
        }
        std::unique_ptr<T> item = std::move(items_.front());
        items_.erase(items_.begin());
        return item;
    }

private:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {
        items_.reserve(capacity);
    }
    std::mutex mutex_;
    bool accepting_ = true;
    std::size_t capacity_ = 0;
    std::vector<std::unique_ptr<T>> items_;
};

using MenuEventQueue = BoundedQueue<MenuIncoming>;
struct MenuWorkerContext {
    std::uint64_t generation = 0;
    std::wstring url;
    HWND notify = nullptr;
    std::shared_ptr<MenuEventQueue> queue;
    std::shared_ptr<MenuWorkerControl> control;
};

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
        if (!context->queue->push(std::move(item))) {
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

struct MenuPostOutcome {
    std::uint64_t generation = 0;
    std::string request_id;
    std::string stream_id;
    HttpResult result;
};

using MenuPostQueue = BoundedQueue<MenuPostOutcome>;
struct MenuPostContext {
    std::uint64_t generation = 0;
    std::wstring url;
    std::string body;
    std::string request_id;
    std::string stream_id;
    HttpLimits limits;
    std::shared_ptr<std::atomic<bool>> abort;
    std::shared_ptr<MenuPostQueue> queue;
    HWND notify = nullptr;
};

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
    context->queue->push(std::move(outcome));
    if (context->notify != nullptr) {
        ::PostMessageW(context->notify, kMsgMenuPostDone, 0, 0);  // 只叫醒，不带指针
    }
    return 0;
}

// 指令回传的请求体：
//   {"version":1,"streamId":"...","requestId":"...","menu":"...","item":"...","command":"..."}
// 消费端不加工 command，只做 JSON 字符串转义——这一层不做任何遮蔽或过滤。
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

struct MenuPendingKey {
    std::string menu_id;
    std::string item_id;
};

MenuNode const* find_menu_leaf_in_nodes(std::vector<MenuNode> const& nodes,
                                        std::string const& item_id, bool ancestors_enabled) {
    for (MenuNode const& node : nodes) {
        bool const reachable = ancestors_enabled && node.enabled;
        if (node.id == item_id) {
            return reachable && node.children.empty() && !node.command.empty() ? &node : nullptr;
        }
        if (!node.children.empty()) {
            if (MenuNode const* found =
                    find_menu_leaf_in_nodes(node.children, item_id, reachable)) {
                return found;
            }
        }
    }
    return nullptr;
}

MenuNode const* find_menu_leaf(std::vector<Menu> const& menus, std::string const& menu_id,
                               std::string const& item_id) {
    for (Menu const& menu : menus) {
        if (menu.id == menu_id) {
            return find_menu_leaf_in_nodes(menu.children, item_id, true);
        }
    }
    return nullptr;
}


bool menu_key_pending(std::vector<MenuPendingKey> const& pending, std::string const& menu_id,
                      std::string const& item_id) {
    for (MenuPendingKey const& key : pending) {
        if (key.menu_id == menu_id && key.item_id == item_id) {
            return true;
        }
    }
    return false;
}

void apply_menu_node_state(std::vector<MenuNode>& nodes, std::string const& root_id,
                           bool connected, std::vector<MenuPendingKey> const& pending) {
    for (MenuNode& node : nodes) {
        if (!connected) {
            node.enabled = false;
        } else if (node.children.empty() && menu_key_pending(pending, root_id, node.id)) {
            node.enabled = false;
        }
        apply_menu_node_state(node.children, root_id, connected, pending);
    }
}

std::vector<Menu> effective_menus(std::vector<Menu> const& raw, bool connected,
                                  std::vector<MenuPendingKey> const& pending) {
    std::vector<Menu> menus = raw;
    for (Menu& menu : menus) {
        apply_menu_node_state(menu.children, menu.id, connected, pending);
    }
    return menus;
}

std::string utf8_prefix(std::string const& text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return text.substr(0, cut);
}

std::wstring menu_feedback_text(std::string const& status, std::string const& message) {
    std::wstring text;
    if (status == "rejected") {
        text = L"操作被拒绝";
    } else if (status == "conflict") {
        text = L"操作冲突";
    } else if (status == "failed") {
        text = L"操作失败";
    } else if (status == "unknown") {
        text = L"操作结果未知";
    } else {
        text = L"操作未完成";
    }
    if (!message.empty()) {
        text += L"：";
        text += wide_from_utf8(utf8_prefix(message, 200));
    }
    return text;
}

// View → Frame 的映射只有一份，在 display/frame.h（离线量具与主进程共用同一份实现，
// 免得“量具算出来的帧”与“主进程真的发出去的帧”各有一半解释）。这里不再自己抄一份。

class Master {
public:
    Master(Command command, std::wstring scope, std::wstring startup_notice)
        : command_(std::move(command)),
          scope_(std::move(scope)),
          startup_notice_(std::move(startup_notice)) {
        no_taskbar_ = command_.no_taskbar;
        hidden_ = command_.hidden;
        // 失败注入点只在隔离实例里生效（见成员的说明）。
        test_fail_thread_ =
            !scope_.empty() && read_test_environment(L"DESKFEED_TEST_FAIL_FETCH_THREAD") == L"1";
        test_refuse_outcome_ =
            !scope_.empty() && read_test_environment(L"DESKFEED_TEST_REFUSE_OUTCOME") == L"1";
        // 第三个注入点：把**已投递**的退出消息延迟到 pump 里再消费（见 defer_quits_ 的成员说明）。
        // 只在“隔离实例 + 无界面”里生效，生产实例（scope 恒为空）打不开。
        if (!scope_.empty() && command_.headless) {
            std::wstring const value = read_test_environment(L"DESKFEED_TEST_DEFER_QUIT_MS");
            if (!value.empty()) {
                wchar_t* end = nullptr;
                long long const parsed = std::wcstoll(value.c_str(), &end, 10);
                if (end != value.c_str() && *end == L'\0' && parsed > 0) {
                    defer_quit_ms_ = static_cast<unsigned long>(
                        std::min<long long>(parsed, kMaxDeferQuitMs));
                    defer_quits_ = true;
                }
            }
        }
    }
    ~Master();

    int run();

private:
    struct Job {
        std::uint64_t id = 0;
        std::uint64_t generation = 0;
        HANDLE thread = nullptr;
        bool active = false;
        bool timed_out = false;
        std::shared_ptr<std::atomic<bool>> abort;
        // 工作线程报告“结果没能入队”：主进程据此立刻收尾这次取数（不必干等墙钟预算）。
        std::shared_ptr<std::atomic<bool>> finished_without_result;
    };

    // 第一阶段：**只做控制平面**。单实例仲裁已经在 master_main 里完成，这里建接收端、开日志、
    // 读设置文件。它绝不建显示面：不建悬浮窗、不建显示邮箱、不武装任务栏编排、不取数。
    //
    // 理由就是契约里的“先仲裁后副作用”：首份命令被拒绝（地址非法、PID 非法、落盘失败）时，
    // 这个进程除了一个控制窗口和一行日志之外什么都不该留下——尤其不能留下一个按生产命名
    // 建好的显示邮箱或一次已经发出去的注入。
    bool initialize_control();
    // 第二阶段：只有“首份状态已经被接受”之后才调用：
    //   * `--url` 命令：apply_command 返回 Accepted；
    //   * 无参数启动：保存的设置读出来了，URL 校验过（或明确判定为“未配置 URL”）。
    // 从这一刻起才有显示面：显示邮箱、悬浮窗、任务栏编排，以及随后的第一次取数。
    bool start_display_face();
    ControlReply on_control(ControlRequest const& request);
    ControlReply apply_command(Command const& command, std::uint32_t sender_pid);
    void start_job();
    void cancel_active_job();
    void reap_jobs();
    Job* find_job(std::uint64_t id);
    void on_fetch_done(std::unique_ptr<FetchOutcome> outcome);
    void on_binding_exit(std::uint64_t generation);
    // 退出请求的**唯一**消费点。`wanted` 是投递时记下的绑定代次，0 表示无条件退出。
    // 条件退出在这里**重新核验**：代次已经被更新的接管取代（或绑定已经不在了）就丢弃，
    // 绝不让一条旧的退出消息关掉新的绑定。核验通过才真正进入退出流程（closing_ + quit_requested_）。
    void consume_quit(std::uint64_t wanted);
    // 把延迟注入点里到期的退出消息按顺序交给 consume_quit（只在本隔离实例的测试里非空）。
    void drain_pending_quits(long long now);
    // 把当前显示模型发出去：显示邮箱与悬浮窗吃**同一份** Frame（frame_from_view 只算一次），
    // 各自按自己的“已发布代次”判断要不要发。force 用于“模型没变但读端需要一帧”的场合
    // （启动时、任务栏组件被重新打开/重新注入时）。
    void publish_display_outputs(bool force);

    // 悬浮窗交回来的动作（见 widget/window.h 的重入与生命周期契约）：它们都是同步调用的，
    // 实现里绝不销毁窗口、绝不重入 apply / show_from_request，也绝不让 SettingsFile 失效。
    void on_widget_refresh();
    void on_widget_quit();
    // 悬浮窗/托盘菜单里点中一棵生产端菜单的叶子：只把（菜单根 id、节点 id）交给主进程，
    // 主进程按当前菜单树校验并解析 command，窗口不解释语义、也不改写指令文本。
    void on_widget_menu_command(std::wstring const& menu_id, std::wstring const& node_id,
                                std::wstring const& command);
    // 菜单「打开日志」：用系统默认程序打开当前实例的日志；文件不在时打开它所在目录。
    // 路径只有主进程知道（隔离实例的目录不同），窗口不碰磁盘。
    void on_widget_open_log();
    // 菜单源（独立 SSE 连接与指令回传）。菜单不依赖读数健康：断开保留并置灰，换源/清空才清空。
    void start_menu_source(std::wstring const& url);
    void stop_menu_worker();
    void reap_menu_threads();
    void drain_menu_events();
    void on_menu_incoming(std::unique_ptr<MenuIncoming> incoming);
    void drain_menu_post_outcomes();
    void handle_menu_snapshot(MenuEvent const& event);
    void handle_menu_result(MenuEvent const& event);
    void handle_menu_disconnected(std::string const& detail);
    void pump_menu_pending(long long now);
    void request_menu_resync();
    void abort_menu_posts();
    void clear_menu_state_for_source_change();
    bool menu_click_allowed(std::string const& menu_id, std::string const& item_id,
                            MenuNode const** node, wchar_t const** reason) const;
    void enqueue_menu_click(std::string const& menu_id, std::string const& item_id);
    void process_pending_menu_clicks();
    void process_menu_click(std::string const& menu_id, std::string const& item_id);
    void drop_pending_menu_clicks(wchar_t const* reason);
    void set_menu_feedback(std::string const& status, std::string const& message);
    void clear_menu_feedback();
    std::vector<Menu> current_effective_menus() const;
    std::vector<MenuPendingKey> current_pending_keys() const;
    void touch_menu_view();
    bool on_widget_set_taskbar_component(bool enabled);
    // 悬浮窗「托盘屏幕」子菜单：只读枚举/读配置，以及一次落盘的勾选切换。两项都复用负载
    // 那条统一的屏幕标识（platform/screens.h），不另造一套命名。
    bool on_widget_list_screens(std::vector<widget::WidgetScreenEntry>& screens);
    bool on_widget_set_screen(std::wstring const& screen_id, bool enabled);
    bool on_widget_save_preferences(widget::WindowPreferences const& preferences,
                                    std::wstring* error);
    // 组件开关的落盘：候选克隆 → 原子替换 → 成功才接过来（与 apply_command 同一套语义）。
    // 返回 false 时正在用的那一份一个字节都没被碰过。
    bool persist_component_intent(bool enabled);
    // 托盘屏幕配置的落盘：与组件开关同一套候选克隆语义。ids 是完整的启用集合；
    // 空表写成显式空值（表示不在任何任务栏显示）。
    bool persist_taskbar_screens(std::vector<std::wstring> const& ids);

    // 交给 WidgetCallbacks 的普通函数指针（context 就是 this）。
    static void widget_refresh_entry(void* context);
    static void widget_quit_entry(void* context);
    static void widget_menu_command_entry(void* context, std::wstring const& menu_id,
                                          std::wstring const& node_id,
                                          std::wstring const& command);
    static void widget_open_log_entry(void* context);
    static bool widget_set_taskbar_component_entry(void* context, bool enabled);
    static bool widget_list_screens_entry(void* context,
                                          std::vector<widget::WidgetScreenEntry>& screens);
    static bool widget_set_screen_entry(void* context, std::wstring const& screen_id, bool enabled);
    static bool widget_save_preferences_entry(void* context,
                                              widget::WindowPreferences const& preferences,
                                              std::wstring* error);
    // 主进程**唯一**那条状态推进逻辑：到期 tick、墙钟截止、结果出队、绑定退出、发帧。
    //
    // 它有两个入口，但只有一份实现：
    //   * 主循环每轮调一次（之后才进入阻塞等待）；
    //   * 控制窗口过程收到 WM_APP / 心跳 WM_TIMER 时调一次——**嵌套模态循环期间**（右键菜单
    //     的 TrackPopupMenu）主循环跑不到，这是唯一还能推进状态机的入口。
    // `pumping_` 是防重入闸门：模态循环里再派发到同一条消息时直接返回，绝不递归。
    void pump(bool from_modal_dispatch);
    void drain_outcomes();
    bool on_window_message(UINT message, WPARAM wparam, LPARAM lparam);
    void shutdown();
    std::string inspect_json() const;

    Command command_;
    std::wstring scope_;
    // 启动阶段留给日志的说明：降权重启失败时，主进程仍以当前完整性继续跑，但要把"任务栏动作
    // 收不到"的原因记下来（这时还没有日志文件，见 initialize_control）。
    std::wstring startup_notice_;
    std::wstring class_name_;
    std::wstring settings_path_;
    std::wstring log_path_;
    ControlServer server_;
    std::unique_ptr<SettingsFile> settings_;
    bool settings_usable_ = true;

    ScheduleConfig schedule_{};
    std::wstring url_;
    bool configured_ = false;
    HealthState health_;
    ProcessBinding binding_;
    FetchScheduler scheduler_;

    std::vector<Job> jobs_;
    std::uint64_t next_job_id_ = 1;
    std::uint64_t active_job_id_ = 0;
    long long fetch_deadline_ms_ = 0;

    // 菜单源（独立于读数）。
    enum class MenuConnectionState { Disabled, Connecting, Connected, Disconnected };
    struct MenuPending {
        std::string menu_id;
        std::string item_id;
        std::string request_id;
        bool acked = false;
        long long deadline_ms = 0;
        std::shared_ptr<std::atomic<bool>> abort;
    };
    struct MenuPostJob {
        HANDLE thread = nullptr;
        std::shared_ptr<std::atomic<bool>> abort;
        std::uint64_t generation = 0;
        std::string request_id;
    };
    struct MenuClick {
        std::string menu_id;
        std::string item_id;
    };
    struct MenuFeedback {
        bool present = false;
        std::string status;
        std::string message;
    };
    std::wstring menu_url_;
    std::uint64_t menu_generation_ = 0;
    MenuConnectionState menu_state_ = MenuConnectionState::Disabled;
    bool menu_conn_has_snapshot_ = false;
    std::string menu_epoch_;
    std::string menu_stream_id_;
    bool menu_has_revision_ = false;
    long long menu_revision_ = 0;
    std::vector<Menu> menu_menus_;
    std::vector<MenuPending> menu_pending_;
    MenuFeedback menu_feedback_;
    HANDLE menu_thread_ = nullptr;
    std::shared_ptr<MenuWorkerControl> menu_control_;
    std::vector<HANDLE> retired_menu_threads_;
    std::shared_ptr<MenuEventQueue> menu_events_ = MenuEventQueue::create(kMaxMenuEvents);
    std::shared_ptr<MenuPostQueue> menu_post_outcomes_ =
        MenuPostQueue::create(kMaxMenuPostOutcomes);
    std::vector<MenuPostJob> menu_post_jobs_;
    std::mutex pending_menu_clicks_mutex_;
    std::vector<MenuClick> pending_menu_clicks_;
    std::uint64_t next_menu_request_serial_ = 1;
    std::uint64_t menu_view_serial_ = 0;
    std::uint64_t published_menu_serial_ = 0;
    std::uint64_t widget_menu_serial_ = 0;
    std::uint64_t source_generation_ = 0;
    std::uint64_t binding_generation_ = 0;
    // 绑定代次的分配计数器：**从不复用**。prepare 会立刻启动等待者，所以一次最终没有提交的
    // 尝试（落盘失败被 discard）也可能已经把自己的代次投递进消息队列，而 discard 收不回
    // 已排队的窗口消息。用 binding_generation_ + 1 的话，下一次成功的绑定会拿到同一个值，
    // 那条迟到的旧消息就会误伤新绑定。
    std::uint64_t next_binding_generation_ = 1;
    bool quit_requested_ = false;
    // “退出已经排定、本实例不会再继续服务”的硬标志。与 quit_requested_ 分开：
    //   * 无条件退出（`--quit`、悬浮窗菜单「退出」）在**返回接受之前**就置位——不能先 ACK
    //     “命令已接受”，随后又明知自己在退出还去接受一条新的接管；
    //   * 条件退出（绑定生产者退出 / `--quit-if-bound`）**不**在投递时置位：那条消息带着绑定代次，
    //     允许被随后到达的新绑定取消（契约：被新生产者接管则不退出）。只有它真的被消费、退出
    //     已经不可撤销时才置位。
    // 置位之后 `on_control` 拒绝新的 Apply（返回 Rejected，绝不假 Accepted）。
    bool closing_ = false;
    // 测试注入点：把已投递的退出消息**延迟**到 pump 里再消费（`DESKFEED_TEST_DEFER_QUIT_MS`，
    // 只对 scope 非空 + headless 生效）。它把“退出消息已经投递、但还没被消费”这段窗口从几微秒
    // 变成确定的若干毫秒，用例才能稳定地在这段时间里提交一次新接管，从而真正分辨
    // “条件退出带不带代次”。生产实例（scope 恒为空）不可能打开它。
    bool defer_quits_ = false;
    unsigned long defer_quit_ms_ = 0;
    struct PendingQuit {
        std::uint64_t wanted = 0;
        long long due_ms = 0;
    };
    std::vector<PendingQuit> pending_quits_;
    // 任务栏那块的双击/「打开桌面悬浮窗」把这条置起来。主循环据此请悬浮窗显示自己
    // （它会顺手把用户的隐藏意图清掉落盘）。它**不**触发一次新的取数：显示是显示，取数是取数。
    bool show_requested_ = false;
    bool no_taskbar_ = false;
    bool hidden_ = false;

    // 任务栏组件刻意分成三件事（缺一个就会写错状态）：
    //   * component_actual_：**用户/磁盘上的意图**（`[taskbar] component`，缺省 true）。
    //   * component_capability_：**本次运行有没有能力**提供它——用户没关掉任务栏、显示邮箱
    //     建起来了、注入器也真的在。它决定菜单项灰不灰（WidgetOptions.taskbar_available）。
    //   * component_effective_ = actual && capability：**现在到底是不是开着**（菜单的勾、
    //     也是交给编排层的目标状态）。
    // 把 capability 当成“当前开关”是错的：那样用户一关组件，菜单项就永久置灰，再也打不开。
    bool component_actual_ = true;
    bool component_capability_ = false;
    bool component_effective_ = false;
    TaskbarSupervisor supervisor_;

    // 悬浮窗。窗口、邮箱与主进程同一条线程：窗口的 HWND 建在主进程这条线程上，主循环的
    // MsgWaitForMultipleObjects + PeekMessage 已经会泵它的消息，不需要第二条消息循环。
    // widget_revision_ 是窗口那一份“已发布代次”。
    widget::WidgetWindow widget_;
    bool widget_created_ = false;
    std::uint64_t widget_revision_ = 0;

    // 显示邮箱：显式要求（--frame-mailbox）或“本次运行真的有任务栏显示面”时才建。
    // 建起来之后它是主进程 → 负载 DLL 唯一的输出通道；发布失败只记日志，绝不影响取数。
    DisplayFrameProducer frame_producer_;
    bool mailbox_ok_ = false;
    std::uint64_t published_revision_ = 0;
    // 已发布到显示帧里的屏幕配置。它不属于 health 的 revision，但配置变化也必须让邮箱重发，
    // 否则负载会一直按旧屏幕表显示。发布失败时这两个值不推进。
    bool published_screens_configured_ = false;
    std::vector<std::string> published_screens_;

    // 取数结果队列（工作线程入队、主进程出队）。主进程持一份所有权，每个工作线程也持一份：
    // 主进程收尾时只停止接受并丢掉自己那一份，队列本身活到最后一个线程 return。
    std::shared_ptr<OutcomeQueue> outcomes_ = OutcomeQueue::create();
    bool pumping_ = false;

    // 测试用的失败注入点：让 start_job() 走 CreateThread 失败那条收尾路径。
    //
    // 只在**隔离实例**里生效（scope 非空）：生产实例的 scope 恒为空，所以这个开关在生产上
    // 不可能被打开，也就不会成为一个“远程可触发”的行为。它的价值是让“start_job 当场改模型、
    // 而这次改动必须在阻塞等待之前发布”这条时序有一个可复现的用例，而不是只靠读代码断言。
    bool test_fail_thread_ = false;
    // 第二个注入点：让工作线程的入队必定失败（`DESKFEED_TEST_REFUSE_OUTCOME=1`），用来永久
    // 覆盖 “finished_without_result ⇒ pump 立刻按内部失败收尾、不等墙钟预算” 这条路径。
    // 同样只在 scope 非空时生效。它不伪造结果、不改变线程的真实出口，只是让“队列拒绝”这个
    // 分支在一个用例里必然发生。
    bool test_refuse_outcome_ = false;
};

Master::~Master() {
    for (Job& job : jobs_) {
        if (job.thread != nullptr) {
            if (job.abort) {
                job.abort->store(true);
            }
            ::WaitForSingleObject(job.thread, kShutdownJoinMs);
            ::CloseHandle(job.thread);
            job.thread = nullptr;
        }
    }
    jobs_.clear();
    // 菜单连接线程与菜单指令线程同样要收：先取消，再有界等待；超时只记日志，不阻塞退出。
    stop_menu_worker();
    for (HANDLE& handle : retired_menu_threads_) {
        if (handle != nullptr) {
            ::WaitForSingleObject(handle, kShutdownJoinMs);
            ::CloseHandle(handle);
            handle = nullptr;
        }
    }
    retired_menu_threads_.clear();
    abort_menu_posts();
    for (MenuPostJob& job : menu_post_jobs_) {
        if (job.thread != nullptr) {
            ::WaitForSingleObject(job.thread, kShutdownJoinMs);
            ::CloseHandle(job.thread);
            job.thread = nullptr;
        }
    }
    menu_post_jobs_.clear();
    menu_pending_.clear();
    if (menu_events_) {
        menu_events_->stop_accepting();
    }
    if (menu_post_outcomes_) {
        menu_post_outcomes_->stop_accepting();
    }
    outcomes_->stop_accepting();  // 停止接受新结果；队列本身由 shared_ptr 活到最后一个线程结束
    outcomes_.reset();
}

bool Master::initialize_control() {
    class_name_ = scoped_name(kControlWindowClassBase, scope_);
    settings_path_ = command_.state_dir.empty() ? deskfeed_settings_path(scope_)
                                                : command_.state_dir + L"\\settings.ini";
    log_path_ = deskfeed_log_path(scope_);

    // 顺序按契约：先仲裁（已在 master_main 完成）与接收端就绪，再截断日志、再动网络。
    std::wstring directory_error;
    if (!ensure_parent_directory(log_path_, directory_error)) {
        console_write_stderr(L"deskfeed: " + directory_error + L"\n");
        return false;
    }
    std::string error;
    if (!server_.create(class_name_, nullptr, error)) {
        console_write_stderr(L"deskfeed: 建不了控制窗口：" + wide_from_utf8(error) + L"\n");
        return false;
    }
    server_.set_handler([this](ControlRequest const& request) { return on_control(request); });
    // 主进程自己的窗口消息与心跳都走同一个窗口过程：主循环的 PeekMessage 与嵌套模态循环
    // （右键菜单）的派发都会到这里，所以状态机在两种循环下都能继续推进。
    server_.set_pump(
        [this](UINT message, WPARAM wparam, LPARAM lparam) {
            return on_window_message(message, wparam, lparam);
        });
    bool const have_heartbeat = server_.start_heartbeat(kHeartbeatMs);
    if (!have_heartbeat && !command_.headless) {
        // 心跳是**嵌套模态循环**（右键菜单的 TrackPopupMenu）期间唯一还能推进状态机的入口：
        // 模态期间主循环那次 PeekMessage 根本跑不到。没有它，菜单开着的时候取数结果、到期与
        // 整体失效都不会被发布，两个显示面会各自停在旧状态上——而契约明确要求到期由主进程
        // 独立判定、两面同状态。这不是可以默默降级的东西：要开悬浮窗就可能出现模态菜单，
        // 建不出心跳就只能 fail closed。（无界面运行没有模态循环，心跳本来也用不上，见下。）
        console_write_stderr(
            L"deskfeed: 心跳定时器建不起来；带界面运行时模态菜单期间无法推进状态机，拒绝启动\n");
        server_.destroy();
        return false;
    }

    if (!log_open(log_path_, false)) {
        console_write_stderr(L"deskfeed: 建不了日志文件 " + log_path_ + L"\n");
        return false;
    }
    if (!have_heartbeat) {
        // 只有**无界面**运行会走到这里：没有悬浮窗就没有模态菜单，主循环仍按精确的到期时刻醒来，
        // 控制窗口过程也照样在 WM_APP 上推进状态。这是有界、可解释的降级，不是“正常服务”。
        log_line(L"deskfeed: 心跳定时器建不起来；本次运行没有界面，不存在模态循环，按无界面继续");
    }
    log_format(L"deskfeed: master starting (pid=%lu scope=%s class=%s)",
               ::GetCurrentProcessId(), scope_.empty() ? L"(production)" : scope_.c_str(),
               class_name_.c_str());
    // 完整性决定任务栏负载能不能把动作发回来（UIPI）：中完整性 0x2000。把实际值写进日志，
    // 下次"任务栏菜单点了没反应"时一眼就能看出是不是主进程被更高完整性的宿主拉起。
    {
        unsigned integrity_rid = 0;
        if (current_integrity_rid(integrity_rid)) {
            log_format(L"deskfeed: 进程完整性 RID = 0x%04x", integrity_rid);
        }
    }
    if (!startup_notice_.empty()) {
        log_line(startup_notice_);
    }
    // 只有**降权重启成功**的这次运行会带着这个继承来的标记：任务栏负载与主进程同在中完整性。
    if (running_after_medium_relaunch()) {
        log_line(L"deskfeed: 以中完整性运行（任务栏负载与主进程同完整性，动作可以回传）");
    }

    settings_ = std::make_unique<SettingsFile>(settings_path_);
    std::wstring settings_error;
    if (!settings_->load(settings_error)) {
        settings_usable_ = false;
        log_line(L"settings: " + settings_error + L"；本次运行不会写配置");
    }
    if (no_taskbar_) {
        log_line(L"deskfeed: --no-inject 生效：本次运行不碰任务栏");
    }
    if (hidden_) {
        log_line(L"deskfeed: --hidden 生效：本次运行悬浮窗保持隐藏");
    }
    // 到这里为止只有控制平面：控制窗口、心跳、日志、设置文件。**没有**显示邮箱、悬浮窗、
    // 任务栏编排，也没有第一次取数——那些都在 start_display_face() 里，只有首份状态被
    // 接受之后才建。首份 `--url` 命令被拒绝时，这个进程不该留下任何显示面或注入副作用。
    return true;
}

bool Master::start_display_face() {
    // 先把“能力”算清楚再动界面：菜单项灰不灰、编排层武装不武装、悬浮窗拿到的勾是什么，
    // 全都取决于它。
    bool const taskbar_wanted = !command_.headless && !no_taskbar_;

    // 1. 显示邮箱。两种情况要建：显式要求（--frame-mailbox，隔离的离线验收通道），或本次运行
    //    真的有任务栏显示面（负载 DLL 是邮箱唯一的读者）。它只建一块按 scope 命名的共享内存
    //    与一个通知事件，不碰界面、不注入——但只在首份状态被接受之后才建。
    if (command_.frame_mailbox || taskbar_wanted) {
        UserSecurity security;
        if (!security.build()) {
            log_line(L"display: 建不了用户安全描述符，显示邮箱改用系统默认 ACL");
        }
        std::string mailbox_error;
        if (frame_producer_.create(scope_, &security, mailbox_error)) {
            mailbox_ok_ = true;
            log_line(command_.frame_mailbox
                         ? L"display: 显示邮箱已建立（--frame-mailbox：只建隔离的命名对象，不碰界面）"
                         : L"display: 显示邮箱已建立（任务栏负载的显示帧通道）");
        } else {
            std::wstring const message = wide_from_utf8(mailbox_error);
            if (command_.frame_mailbox) {
                // 显式要求了这条 seam，建不起来就是失败：静默继续会让离线验收“跑通了但什么也没验”。
                console_write_stderr(L"deskfeed: 建不了显示邮箱：" + message + L"\n");
                log_line(L"display: 建不了显示邮箱：" + message);
                return false;
            }
            // 生产路径：邮箱建不起来只说明“这次没有任务栏显示面”，不该拦住取数与悬浮窗。
            log_line(L"display: 建不了显示邮箱：" + message + L"；本次运行不提供任务栏组件");
        }
    }

    // 2. 任务栏编排。武装它之前先把“注入器在不在”问清楚：这个答案本身就是能力的一部分。
    //    start() 只记配置并检查文件，**不 spawn 任何东西**；组件本来就关着时它也一次动作都不发。
    component_actual_ = read_taskbar_component_intent(settings_.get());
    // 初始目标状态 = 用户的持久意图 **且** 这次真的有显示面（邮箱建起来了）。
    // 少了后半截就是一种很难看的错法：邮箱没建起来（菜单也因为能力不成立而置灰），但编排层已经
    // 被武装成“开”，pump 每轮 tick 都会去 spawn `--load`——装进去的负载没有帧可读，只会一直
    // 失败重试。**没有邮箱就一个动作都不许发**：下面干脆连武装都不做。
    bool const taskbar_enabled_at_start = component_actual_ && mailbox_ok_;
    if (taskbar_wanted && mailbox_ok_) {
        TaskbarSupervisorOptions options;
        options.scope = scope_;
        options.master_pid = ::GetCurrentProcessId();
        std::string error;
        if (supervisor_.start(options, taskbar_enabled_at_start, error)) {
            log_line(L"taskbar: 任务栏编排已武装");
        } else {
            log_line(L"taskbar: " + wide_from_utf8(error) + L"；本次运行不提供任务栏组件");
        }
    } else if (taskbar_wanted) {
        // 没有显示邮箱：不进这条路径（不是“武装成关”，是根本不存在）。tick 对未武装的编排层
        // 是空操作，所以“绝不盲装负载”这件事是结构上成立的，不靠一个可能被写错的标志位。
        log_line(L"taskbar: 没有显示邮箱，本次运行不武装任务栏编排（绝不盲装负载）");
    }
    component_capability_ = taskbar_wanted && mailbox_ok_ && supervisor_.started();
    component_effective_ = taskbar_enabled_at_start && supervisor_.started();

    // 3. 悬浮窗。--headless / --mock 不建（命令解析已经把 hidden 一起置上）。
    if (!command_.headless) {
        widget::WidgetOptions options;
        options.instance = ::GetModuleHandleW(nullptr);
        options.class_name = scoped_name(kWidgetWindowClassBase, scope_);
        // 这一项是**能力**，不是当前开关。用 effective 去填就错了：用户一关组件，菜单项就永久
        // 置灰，再也没有把它打开的办法。能力在（注入器在、邮箱在、没关任务栏）就不置灰。
        options.taskbar_available = component_capability_;
        options.force_hidden = command_.hidden;  // --hidden 是本次运行的开关，绝不落盘
        options.preferences = settings_ ? widget::read_window_preferences(*settings_)
                                        : widget::WindowPreferences{};
        // 读到的 `taskbar_component` 缺省是 true；这里按主进程这份 effective 状态填，它是
        // 菜单的勾、也是交给编排层的目标状态。
        options.preferences.taskbar_component = component_effective_;

        widget::WidgetCallbacks callbacks;
        callbacks.context = this;
        callbacks.refresh = &Master::widget_refresh_entry;
        callbacks.quit = &Master::widget_quit_entry;
        callbacks.menu_command = &Master::widget_menu_command_entry;
        callbacks.open_log = &Master::widget_open_log_entry;
        callbacks.set_taskbar_component = &Master::widget_set_taskbar_component_entry;
        callbacks.list_screens = &Master::widget_list_screens_entry;
        callbacks.set_screen_enabled = &Master::widget_set_screen_entry;
        callbacks.save_preferences = &Master::widget_save_preferences_entry;

        std::wstring error;
        if (widget_.create(options, callbacks, &error)) {
            widget_created_ = true;
            log_line(L"widget: 悬浮窗已建立");
        } else {
            // 建不了窗口不是致命失败：取数与任务栏那块是独立的两条显示面，照样跑。
            log_line(L"widget: 建不了悬浮窗：" + error + L"；主进程继续运行");
        }
    }

    log_format(L"deskfeed: display face ready (mailbox=%s widget=%s taskbar=%s component=%s)",
               mailbox_ok_ ? L"yes" : L"no", widget_created_ ? L"yes" : L"no",
               component_capability_ ? L"yes" : L"no", component_effective_ ? L"on" : L"off");
    return true;
}

void Master::publish_display_outputs(bool force) {
    std::uint64_t const revision = health_.revision();

    // 屏幕配置不属于 health 的 revision：用户改一次勾选不会让快照变代，但读端必须收到新表。
    TaskbarScreensConfig const screens = read_taskbar_screens_config(settings_.get());
    std::vector<std::string> screen_bytes;
    screen_bytes.reserve(screens.ids.size());
    for (std::wstring const& id : screens.ids) {
        screen_bytes.push_back(utf8_from_wide(id));
    }
    bool const screens_due = screens.configured != published_screens_configured_ ||
                             screen_bytes != published_screens_;
    // 菜单树有自己的合成代次：菜单更新/置灰/pending 变化必须独立于读数 revision 触发重发。
    std::uint64_t const menu_serial = menu_view_serial_;
    bool const mailbox_due =
        frame_producer_.created() && (force || revision != published_revision_ ||
                                      menu_serial != published_menu_serial_ || screens_due);
    bool const widget_due = widget_created_ &&
                            (force || revision != widget_revision_ ||
                             menu_serial != widget_menu_serial_);
    if (!mailbox_due && !widget_due) {
        return;  // 模型与屏幕配置都没变：不往跨进程 seqlock 里白写一帧，也不白刷一次窗口
    }
    // 两个显示面吃**同一份** Frame：各算一遍是显示分叉的源头，也是“一面正常、一面失效”的来源。
    // 菜单由主进程按菜单源当前状态合成：断线整棵置灰、pending 叶子禁用；读数失败/过期时菜单照旧保留。
    View display_view = health_.view();
    display_view.menus = current_effective_menus();
    Frame frame = frame_from_view(display_view);
    frame.screens_configured = screens.configured;
    frame.screens = screen_bytes;
    if (mailbox_due) {
        if (frame_producer_.publish(frame, wall_ms())) {
            published_revision_ = revision;
            published_screens_configured_ = frame.screens_configured;
            published_screens_ = frame.screens;
            published_menu_serial_ = menu_serial;
        } else {
            // 失败**不推进**代次：下一轮还会重发，不会把一次失败的发布当成已经发出去了。
            log_line(L"display: 发布显示帧失败（不影响取数）");
        }
    }
    if (widget_due) {
        widget_.apply(frame);
        widget_revision_ = revision;
        widget_menu_serial_ = menu_serial;
    }
}

// ---------- 菜单源：连接状态、点击校验、pending 与回执 ----------
//
// 菜单与读数彼此独立：菜单源地址为空时不联网；连接断开时保留菜单树但全部置灰；换源/清空才
// 清空菜单、取消 pending 并换代。点击只按当前菜单树解析，不信任调用方带来的 command 文本，
// 过期、置灰、分组、待处理或断线时的点击一律拒绝；按下后不乐观翻勾。

void Master::touch_menu_view() { ++menu_view_serial_; }

std::vector<MenuPendingKey> Master::current_pending_keys() const {
    std::vector<MenuPendingKey> keys;
    keys.reserve(menu_pending_.size());
    for (MenuPending const& pending : menu_pending_) {
        keys.push_back(MenuPendingKey{pending.menu_id, pending.item_id});
    }
    return keys;
}

std::vector<Menu> Master::current_effective_menus() const {
    bool const connected = menu_state_ == MenuConnectionState::Connected && menu_conn_has_snapshot_;
    return effective_menus(menu_menus_, connected, current_pending_keys());
}

void Master::set_menu_feedback(std::string const& status, std::string const& message) {
    menu_feedback_.present = true;
    menu_feedback_.status = status;
    menu_feedback_.message = message;
    std::wstring const text = menu_feedback_text(status, message);
    log_format(L"menu: %s", text.c_str());
    if (widget_created_) {
        widget_.show_notification(text);
    }
}

void Master::clear_menu_feedback() {
    menu_feedback_ = MenuFeedback{};
}

void Master::drop_pending_menu_clicks(wchar_t const* reason) {
    std::vector<MenuClick> dropped;
    {
        std::lock_guard<std::mutex> guard(pending_menu_clicks_mutex_);
        dropped.swap(pending_menu_clicks_);
    }
    if (!dropped.empty()) {
        log_format(L"menu: %s；丢弃 %zu 条待处理点击", reason, dropped.size());
    }
}

void Master::abort_menu_posts() {
    for (MenuPostJob& job : menu_post_jobs_) {
        if (job.abort) {
            job.abort->store(true);
        }
    }
}

bool Master::menu_click_allowed(std::string const& menu_id, std::string const& item_id,
                                MenuNode const** node, wchar_t const** reason) const {
    if (closing_ || quit_requested_) {
        if (reason != nullptr) *reason = L"实例正在退出";
        return false;
    }
    if (menu_url_.empty() || menu_state_ != MenuConnectionState::Connected ||
        !menu_conn_has_snapshot_) {
        if (reason != nullptr) *reason = L"菜单未连接";
        return false;
    }
    MenuNode const* found = find_menu_leaf(menu_menus_, menu_id, item_id);
    if (found == nullptr) {
        if (reason != nullptr) *reason = L"菜单项不存在或已过期";
        return false;
    }
    if (!found->enabled) {
        if (reason != nullptr) *reason = L"菜单项已置灰";
        return false;
    }
    for (MenuPending const& pending : menu_pending_) {
        if (pending.menu_id == menu_id && pending.item_id == item_id) {
            if (reason != nullptr) *reason = L"菜单项有待处理的操作";
            return false;
        }
    }
    if (node != nullptr) *node = found;
    return true;
}

void Master::enqueue_menu_click(std::string const& menu_id, std::string const& item_id) {
    bool overflow = false;
    {
        std::lock_guard<std::mutex> guard(pending_menu_clicks_mutex_);
        if (pending_menu_clicks_.size() >= kMaxPendingMenuClicks) {
            pending_menu_clicks_.erase(pending_menu_clicks_.begin());
            overflow = true;
        }
        pending_menu_clicks_.push_back(MenuClick{menu_id, item_id});
    }
    if (overflow) {
        log_format(L"menu: 点击交接队列溢出（容量 %zu），丢弃最旧的一条",
                   kMaxPendingMenuClicks);
    }
    if (!::PostMessageW(server_.window(), kMsgMenuCommand, 0, 0)) {
        log_line(L"menu: 点击入队后唤醒失败");
    }
}

void Master::process_pending_menu_clicks() {
    std::vector<MenuClick> queued;
    {
        std::lock_guard<std::mutex> guard(pending_menu_clicks_mutex_);
        queued.swap(pending_menu_clicks_);
    }
    for (MenuClick const& click : queued) {
        process_menu_click(click.menu_id, click.item_id);
    }
}

void Master::process_menu_click(std::string const& menu_id, std::string const& item_id) {
    MenuNode const* node = nullptr;
    wchar_t const* reason = nullptr;
    if (!menu_click_allowed(menu_id, item_id, &node, &reason)) {
        std::wstring text = L"菜单项当前不可用";
        if (reason != nullptr && *reason != L'\0') {
            text += L"：";
            text += reason;
        }
        log_line(L"menu: 忽略点击：" + text);
        if (widget_created_) {
            widget_.show_notification(text);
        }
        return;
    }
    if (menu_pending_.size() >= kMaxMenuPending) {
        log_line(L"menu: 待处理指令已达上限，忽略点击");
        if (widget_created_) {
            widget_.show_notification(L"操作进行中，请稍后再试");
        }
        return;
    }
    std::string const request_id = "req_" + std::to_string(menu_generation_) + "_" +
                                   std::to_string(next_menu_request_serial_++);
    std::string const command = node->command;
    std::string const body =
        menu_command_body(menu_stream_id_, request_id, menu_id, item_id, command);
    auto abort = std::make_shared<std::atomic<bool>>(false);
    auto* context = new MenuPostContext();
    context->generation = menu_generation_;
    context->url = menu_url_;
    context->body = body;
    context->request_id = request_id;
    context->stream_id = menu_stream_id_;
    context->limits = HttpLimits{kMaxBodyBytes, 0, kMenuPostTimeoutMs};
    context->abort = abort;
    context->queue = menu_post_outcomes_;
    context->notify = server_.window();
    HANDLE const thread = ::CreateThread(nullptr, 0, &menu_post_thread_entry, context, 0, nullptr);
    if (thread == nullptr) {
        delete context;
        log_format(L"menu: 创建指令线程失败：%s", last_error_text().c_str());
        set_menu_feedback("failed", std::string());
        return;
    }
    MenuPending pending;
    pending.menu_id = menu_id;
    pending.item_id = item_id;
    pending.request_id = request_id;
    pending.deadline_ms = monotonic_ms() + kMenuPostTimeoutMs;
    pending.abort = abort;
    menu_pending_.push_back(std::move(pending));
    menu_post_jobs_.push_back(MenuPostJob{thread, abort, menu_generation_, request_id});
    clear_menu_feedback();
    touch_menu_view();
    log_format(L"menu: 提交指令（菜单 %s，项 %s，请求 %s，地址 %s，%zu 字节）：%s",
               wide_from_utf8(menu_id).c_str(), wide_from_utf8(item_id).c_str(),
               wide_from_utf8(request_id).c_str(), redact(menu_url_).c_str(), body.size(),
               wide_from_utf8(command).c_str());
}

void Master::handle_menu_snapshot(MenuEvent const& event) {
    if (!menu_conn_has_snapshot_) {
        menu_conn_has_snapshot_ = true;
        menu_state_ = MenuConnectionState::Connected;
        menu_epoch_ = event.epoch;
        menu_stream_id_ = event.stream_id;
        menu_revision_ = event.revision;
        menu_has_revision_ = true;
        menu_menus_ = event.menus;
        touch_menu_view();
        log_format(L"menu: 已连接（revision %lld，%zu 棵菜单）", event.revision,
                   event.menus.size());
        return;
    }
    if (event.stream_id != menu_stream_id_ || event.epoch != menu_epoch_) {
        log_line(L"menu: 同一连接的 epoch/streamId 发生变化，丢弃并重新同步");
        request_menu_resync();
        return;
    }
    if (event.revision <= menu_revision_) {
        log_format(L"menu: 丢弃重复或旧 revision（%lld <= %lld）", event.revision,
                   menu_revision_);
        return;
    }
    menu_revision_ = event.revision;
    menu_menus_ = event.menus;
    touch_menu_view();
    log_format(L"menu: 菜单已更新（revision %lld，%zu 棵）", event.revision, event.menus.size());
}

void Master::handle_menu_result(MenuEvent const& event) {
    if (menu_state_ != MenuConnectionState::Connected || !menu_conn_has_snapshot_) {
        return;
    }
    auto found = menu_pending_.end();
    for (auto it = menu_pending_.begin(); it != menu_pending_.end(); ++it) {
        if (it->request_id == event.request_id) {
            found = it;
            break;
        }
    }
    if (found == menu_pending_.end()) {
        log_format(L"menu: 忽略没有对应 pending 的执行结果（请求 %s）",
                   wide_from_utf8(event.request_id).c_str());
        return;
    }
    menu_pending_.erase(found);
    touch_menu_view();
    if (event.status == "committed" || event.status == "unchanged") {
        if (event.status == "committed" && event.revision > menu_revision_) {
            log_line(L"menu: 收到 committed 结果但还没见到新 revision 的全量菜单，重新同步");
            request_menu_resync();
        }
        clear_menu_feedback();
        log_format(L"menu: 指令 %s 完成（%s，revision %lld）",
                   wide_from_utf8(event.request_id).c_str(), wide_from_utf8(event.status).c_str(),
                   event.revision);
        return;
    }
    set_menu_feedback(event.status, event.message);
    log_format(L"menu: 指令 %s 未成功（%s，revision %lld）",
               wide_from_utf8(event.request_id).c_str(), wide_from_utf8(event.status).c_str(),
               event.revision);
}

void Master::handle_menu_disconnected(std::string const& detail) {
    MenuConnectionState const previous = menu_state_;
    menu_conn_has_snapshot_ = false;
    menu_state_ = menu_url_.empty() ? MenuConnectionState::Disabled
                                    : MenuConnectionState::Disconnected;
    bool const had_pending = !menu_pending_.empty();
    if (had_pending) {
        for (MenuPending& pending : menu_pending_) {
            if (pending.abort) {
                pending.abort->store(true);
            }
        }
        menu_pending_.clear();
        set_menu_feedback("unknown", std::string());
    }
    abort_menu_posts();
    if (previous != menu_state_ || had_pending) {
        touch_menu_view();
    }
    log_format(L"menu: 连接断开（%s）%s", wide_from_utf8(detail).c_str(),
               had_pending ? L"；待处理指令结果未知" : L"");
}

void Master::request_menu_resync() {
    if (menu_control_) {
        menu_control_->request_resync();
    }
}

void Master::pump_menu_pending(long long now) {
    bool timed_out = false;
    for (auto it = menu_pending_.begin(); it != menu_pending_.end();) {
        if (now >= it->deadline_ms) {
            if (it->abort) {
                it->abort->store(true);
            }
            it = menu_pending_.erase(it);
            timed_out = true;
        } else {
            ++it;
        }
    }
    if (timed_out) {
        touch_menu_view();
        set_menu_feedback("unknown", std::string());
        log_line(L"menu: 指令在规定时间内没有回执，结果未知，重新同步");
        request_menu_resync();
    }
}

void Master::drain_menu_events() {
    if (!menu_events_) {
        return;
    }
    while (std::unique_ptr<MenuIncoming> incoming = menu_events_->pop()) {
        if (incoming->generation != menu_generation_) {
            continue;
        }
        switch (incoming->kind) {
            case MenuIncoming::Kind::Connecting:
                menu_conn_has_snapshot_ = false;
                if (menu_state_ != MenuConnectionState::Connecting) {
                    menu_state_ = MenuConnectionState::Connecting;
                    touch_menu_view();
                }
                break;
            case MenuIncoming::Kind::Snapshot:
                handle_menu_snapshot(incoming->event);
                break;
            case MenuIncoming::Kind::Result:
                handle_menu_result(incoming->event);
                break;
            case MenuIncoming::Kind::Disconnected:
                handle_menu_disconnected(incoming->detail);
                break;
        }
    }
}

void Master::drain_menu_post_outcomes() {
    if (!menu_post_outcomes_) {
        return;
    }
    while (std::unique_ptr<MenuPostOutcome> outcome = menu_post_outcomes_->pop()) {
        if (outcome->generation != menu_generation_) {
            continue;
        }
        if (menu_state_ != MenuConnectionState::Connected || !menu_conn_has_snapshot_ ||
            outcome->stream_id != menu_stream_id_) {
            continue;
        }
        auto found = menu_pending_.end();
        for (auto it = menu_pending_.begin(); it != menu_pending_.end(); ++it) {
            if (it->request_id == outcome->request_id) {
                found = it;
                break;
            }
        }
        if (found == menu_pending_.end()) {
            continue;
        }
        if (outcome->result.ok && outcome->result.status == 202) {
            found->acked = true;
            found->deadline_ms = monotonic_ms() + kMenuResultTimeoutMs;
            log_format(L"menu: 生产端已接收指令（HTTP 202，请求 %s）",
                       wide_from_utf8(outcome->request_id).c_str());
            continue;
        }
        std::string const status = outcome->result.ok ? "failed" : "unknown";
        if (found->abort) {
            found->abort->store(true);
        }
        menu_pending_.erase(found);
        touch_menu_view();
        set_menu_feedback(status, std::string());
        log_format(L"menu: 指令提交未获受理（%s，HTTP %ld，请求 %s）：%s",
                   wide_from_utf8(http_failure_name(outcome->result.failure)).c_str(),
                   outcome->result.status, wide_from_utf8(outcome->request_id).c_str(),
                   wide_from_utf8(outcome->result.error).c_str());
        request_menu_resync();
    }
}

void Master::clear_menu_state_for_source_change() {
    for (MenuPending& pending : menu_pending_) {
        if (pending.abort) {
            pending.abort->store(true);
        }
    }
    menu_pending_.clear();
    menu_menus_.clear();
    menu_epoch_.clear();
    menu_stream_id_.clear();
    menu_has_revision_ = false;
    menu_revision_ = 0;
    menu_conn_has_snapshot_ = false;
    clear_menu_feedback();
    drop_pending_menu_clicks(L"菜单源已切换");
    touch_menu_view();
}

void Master::start_menu_source(std::wstring const& url) {
    if (menu_control_) {
        menu_control_->request_stop();
        if (menu_thread_ != nullptr) {
            retired_menu_threads_.push_back(menu_thread_);
            menu_thread_ = nullptr;
        }
        menu_control_.reset();
    }
    abort_menu_posts();
    clear_menu_state_for_source_change();
    menu_url_ = url;
    ++menu_generation_;
    touch_menu_view();
    if (menu_url_.empty()) {
        menu_state_ = MenuConnectionState::Disabled;
        log_line(L"menu: 菜单源已清空，不建立菜单连接");
        return;
    }
    menu_state_ = MenuConnectionState::Connecting;
    auto control = std::make_shared<MenuWorkerControl>();
    auto* context = new MenuWorkerContext();
    context->generation = menu_generation_;
    context->url = menu_url_;
    context->notify = server_.window();
    context->queue = menu_events_;
    context->control = control;
    HANDLE const thread = ::CreateThread(nullptr, 0, &menu_worker_entry, context, 0, nullptr);
    if (thread == nullptr) {
        delete context;
        menu_state_ = MenuConnectionState::Disconnected;
        log_format(L"menu: 创建菜单连接线程失败：%s", last_error_text().c_str());
        return;
    }
    menu_control_ = control;
    menu_thread_ = thread;
    log_format(L"menu: 菜单源已设置：%s（generation %llu）", redact(menu_url_).c_str(),
               menu_generation_);
}

void Master::stop_menu_worker() {
    if (menu_control_) {
        menu_control_->request_stop();
    }
    if (menu_thread_ != nullptr) {
        if (::WaitForSingleObject(menu_thread_, kShutdownJoinMs) != WAIT_OBJECT_0) {
            log_line(L"deskfeed: 菜单连接线程未在预算内退出，放弃等待");
        }
        ::CloseHandle(menu_thread_);
        menu_thread_ = nullptr;
    }
    for (HANDLE handle : retired_menu_threads_) {
        if (handle != nullptr) {
            if (::WaitForSingleObject(handle, kShutdownJoinMs) != WAIT_OBJECT_0) {
                log_line(L"deskfeed: 旧菜单连接线程未在预算内退出，放弃等待");
            }
            ::CloseHandle(handle);
        }
    }
    retired_menu_threads_.clear();
    menu_control_.reset();
}

void Master::reap_menu_threads() {
    for (auto it = retired_menu_threads_.begin(); it != retired_menu_threads_.end();) {
        if (*it == nullptr || ::WaitForSingleObject(*it, 0) == WAIT_OBJECT_0) {
            if (*it != nullptr) {
                ::CloseHandle(*it);
            }
            it = retired_menu_threads_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = menu_post_jobs_.begin(); it != menu_post_jobs_.end();) {
        if (it->thread != nullptr && ::WaitForSingleObject(it->thread, 0) == WAIT_OBJECT_0) {
            ::CloseHandle(it->thread);
            it = menu_post_jobs_.erase(it);
        } else {
            ++it;
        }
    }
}



// ---------- 悬浮窗交回来的动作 ----------
//
// 它们都在主进程这条线程上被窗口**同步**调用（见 widget/window.h 的契约），所以：
//   * 绝不在这里销毁窗口、也绝不重入 apply / show_from_request；
//   * 只投递消息或做一次有界的落盘，不做网络；
//   * `settings_` 在窗口 destroy() 返回之前一直有效（Master 不提前释放它）。

void Master::widget_refresh_entry(void* context) {
    auto* self = static_cast<Master*>(context);
    if (self != nullptr) {
        self->on_widget_refresh();
    }
}

void Master::on_widget_refresh() {
    // 只投递一条消息：这里还在窗口过程里，而取数要开线程。真正的取数在主循环里做，
    // 而且它**不改地址、不改调度配置、不重绑**。
    ::PostMessageW(server_.window(), kMsgRefreshRequested, 0, 0);
}

void Master::widget_menu_command_entry(void* context, std::wstring const& menu_id,
                                       std::wstring const& node_id,
                                       std::wstring const& command) {
    if (auto* self = static_cast<Master*>(context)) {
        self->on_widget_menu_command(menu_id, node_id, command);
    }
}

void Master::on_widget_menu_command(std::wstring const& menu_id, std::wstring const& node_id,
                                    std::wstring const& command) {
    (void)command;  // 不信任窗口带来的指令文本：按当前菜单树解析并重新校验。
    enqueue_menu_click(utf8_from_wide(menu_id), utf8_from_wide(node_id));
}

void Master::widget_open_log_entry(void* context) {
    if (auto* self = static_cast<Master*>(context)) {
        self->on_widget_open_log();
    }
}

void Master::on_widget_open_log() {
    // 逐级退让（默认程序 → 系统记事本 → 所在目录）：文件的关联程序可能已经被卸载，
    // 只试一次默认程序会变成“菜单点了没有反应”。隔离实例的路径走同一条路。
    ShellOpenOutcome const outcome = open_log_with_fallback(log_path_);
    auto const code = [](ShellOpenOutcome::Attempt const& attempt) {
        return static_cast<long long>(attempt.attempted ? attempt.result : -1);
    };
    switch (outcome.step) {
        case ShellOpenOutcome::Step::default_app:
            log_line(L"log: 已用系统默认程序打开日志");
            return;
        case ShellOpenOutcome::Step::notepad:
            log_format(L"log: 默认程序打不开日志（ShellExecute 返回 %lld），已用记事本打开",
                       code(outcome.default_attempt));
            return;
        case ShellOpenOutcome::Step::directory:
            if (outcome.file_existed) {
                log_format(L"log: 默认程序与记事本都打不开日志（返回 %lld / %lld），已打开所在目录",
                           code(outcome.default_attempt), code(outcome.notepad_attempt));
            } else {
                log_line(L"log: 日志文件还不存在，已打开所在目录");
            }
            return;
        case ShellOpenOutcome::Step::none:
            break;
    }
    log_format(L"log: 打不开日志（默认程序 %lld，记事本 %lld，目录 %lld）",
               code(outcome.default_attempt), code(outcome.notepad_attempt),
               code(outcome.directory_attempt));
}

void Master::widget_quit_entry(void* context) {
    auto* self = static_cast<Master*>(context);
    if (self != nullptr) {
        self->on_widget_quit();
    }
}

void Master::on_widget_quit() {
    // 同样只投递：在回调里同步销毁窗口会在窗口过程还压在栈上的时候把窗口拆掉。
    // 菜单「退出」是**无条件**退出：先把 closing_ 置上（本实例不会再接受新接管），再投递。
    closing_ = true;
    ::PostMessageW(server_.window(), kMsgQuit, 0, 0);
}

bool Master::widget_set_taskbar_component_entry(void* context, bool enabled) {
    auto* self = static_cast<Master*>(context);
    return self != nullptr && self->on_widget_set_taskbar_component(enabled);
}

bool Master::on_widget_set_taskbar_component(bool enabled) {
    if (!component_capability_) {
        // 能力不成立（--no-inject / 找不到注入器 / 邮箱建不起来）：菜单这一项本来就是灰的。
        // 这里绝不产生任何副作用，也绝不谎称“打开了”。
        return false;
    }
    if (!persist_component_intent(enabled)) {
        // 没落盘：实际状态一个字节都没变，如实把**当前**状态交回去，菜单的勾才不会骗人。
        return component_effective_;
    }
    component_actual_ = enabled;
    component_effective_ = component_actual_ && component_capability_;
    // 只改编排层的目标状态：它不阻塞、不等注入器，真正的注入/卸载由 tick 异步驱动。
    supervisor_.set_enabled(component_effective_);
    log_format(L"taskbar: the component switch is now %s (persisted)",
               component_effective_ ? L"on" : L"off");
    return component_effective_;
}

bool Master::persist_component_intent(bool enabled) {
    if (settings_ == nullptr || !settings_usable_) {
        // 设置文件不可用（读不出来 = 行是空的）：写下去会把用户的文件覆盖成只剩这一行。
        log_line(L"taskbar: 设置文件不可用，组件开关不落盘");
        return false;
    }
    // 与 apply_command 同一套事务语义：候选克隆 → 原子替换 → 成功才接过来。写失败的候选
    // 绝不会把正在用的那一份（URL / 调度）带脏。
    SettingsFile candidate = *settings_;
    std::wstring error;
    candidate.set(L"taskbar", L"component", enabled ? L"true" : L"false", nullptr, error);
    if (!candidate.save_as(settings_->path(), error)) {
        log_line(L"taskbar: 保存组件开关失败：" + error + L"；实际状态不变");
        return false;
    }
    settings_->adopt(candidate);
    return true;
}

bool Master::widget_list_screens_entry(void* context,
                                       std::vector<widget::WidgetScreenEntry>& screens) {
    auto* self = static_cast<Master*>(context);
    return self != nullptr && self->on_widget_list_screens(screens);
}

bool Master::on_widget_list_screens(std::vector<widget::WidgetScreenEntry>& screens) {
    screens.clear();
    if (!component_capability_) {
        return false;
    }
    bool configured = false;
    std::vector<std::wstring> const enabled = effective_taskbar_screens(settings_.get(), configured);
    std::vector<TaskbarWindowInfo> const windows = enumerate_taskbar_windows();

    auto enabled_contains = [&enabled](std::wstring const& id) {
        for (std::wstring const& existing : enabled) {
            if (taskbar_screen_ids_equal(existing, id)) {
                return true;
            }
        }
        return false;
    };

    // 有任务栏的屏幕按物理顺序列出。勾按**配置**画，不按当前生效的退化结果画：退化不修改配置。
    for (TaskbarWindowInfo const& window : windows) {
        bool duplicate = false;
        for (widget::WidgetScreenEntry const& entry : screens) {
            if (taskbar_screen_ids_equal(entry.id, window.screen_id)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        widget::WidgetScreenEntry entry;
        entry.id = window.screen_id;
        entry.label = window.label.empty() ? std::wstring(L"屏幕") : window.label;
        entry.checked = enabled_contains(window.screen_id);
        entry.available = true;
        screens.push_back(std::move(entry));
    }

    // 配置里启用、但当前没有任务栏的屏幕也要出现：否则用户无法把一块已经拔掉的屏幕从配置里
    // 取消，退化状态就会一直跟着他。这类条目只允许“取消”，不允许“启用”。
    for (std::wstring const& id : enabled) {
        bool known = false;
        for (widget::WidgetScreenEntry const& entry : screens) {
            if (taskbar_screen_ids_equal(entry.id, id)) {
                known = true;
                break;
            }
        }
        if (known) {
            continue;
        }
        widget::WidgetScreenEntry entry;
        entry.id = id;
        entry.label = L"已断开的屏幕";
        entry.checked = true;
        entry.available = false;
        screens.push_back(std::move(entry));
    }
    return true;
}

bool Master::widget_set_screen_entry(void* context, std::wstring const& screen_id, bool enabled) {
    auto* self = static_cast<Master*>(context);
    return self != nullptr && self->on_widget_set_screen(screen_id, enabled);
}

bool Master::on_widget_set_screen(std::wstring const& screen_id, bool enabled) {
    if (!component_capability_ || !taskbar_screen_id_valid(screen_id)) {
        return false;
    }
    bool configured = false;
    std::vector<std::wstring> screens = effective_taskbar_screens(settings_.get(), configured);
    bool present = false;
    std::size_t present_at = 0;
    for (std::size_t index = 0; index < screens.size(); ++index) {
        if (taskbar_screen_ids_equal(screens[index], screen_id)) {
            present = true;
            present_at = index;
            break;
        }
    }
    if (enabled) {
        if (!present) {
            if (screens.size() >= kMaxTaskbarScreens) {
                log_line(L"taskbar: 托盘屏幕数量已达上限，未勾选新屏幕");
                return false;
            }
            screens.push_back(screen_id);
        }
    } else if (present) {
        screens.erase(screens.begin() + static_cast<std::ptrdiff_t>(present_at));
    }
    bool const reached = enabled;
    if ((enabled && present) || (!enabled && !present)) {
        return reached;  // 目标状态已经成立，不产生一次多余的写盘
    }
    if (!persist_taskbar_screens(screens)) {
        // 没落盘：实际状态没有变，菜单的勾不能骗人。
        return !enabled;
    }
    log_format(L"taskbar: screen %s -> %s (persisted)", screen_id.c_str(),
               reached ? L"on" : L"off");
    return reached;
}

bool Master::persist_taskbar_screens(std::vector<std::wstring> const& ids) {
    if (settings_ == nullptr || !settings_usable_) {
        log_line(L"taskbar: 设置文件不可用，托盘屏幕配置不落盘");
        return false;
    }
    std::wstring text;
    if (!format_taskbar_screen_list(ids, text)) {
        log_line(L"taskbar: 托盘屏幕配置不合法，拒绝落盘");
        return false;
    }
    SettingsFile candidate = *settings_;
    std::wstring error;
    candidate.set(L"taskbar", L"screens", text, nullptr, error);
    if (!candidate.save_as(settings_->path(), error)) {
        log_line(L"taskbar: 保存托盘屏幕配置失败：" + error + L"；实际状态不变");
        return false;
    }
    settings_->adopt(candidate);
    return true;
}

bool Master::widget_save_preferences_entry(void* context,
                                           widget::WindowPreferences const& preferences,
                                           std::wstring* error) {
    auto* self = static_cast<Master*>(context);
    return self != nullptr && self->on_widget_save_preferences(preferences, error);
}

bool Master::on_widget_save_preferences(widget::WindowPreferences const& preferences,
                                        std::wstring* error) {
    if (settings_ == nullptr || !settings_usable_) {
        if (error != nullptr) {
            *error = L"设置文件不可用";
        }
        return false;
    }
    // 界面偏好只写 `[window]` 一节；`[taskbar] component` 由组件开关那条路径自己写一次。
    // 同样在**候选克隆**上写：write_window_preferences 失败时可能会重新 load，直接对正在用的
    // 那一份调用会把内存里的 URL / 调度拖进一次可能也失败的回滚里。
    SettingsFile candidate = *settings_;
    std::wstring local_error;
    if (!widget::write_window_preferences(candidate, preferences, &local_error)) {
        if (error != nullptr) {
            *error = local_error;
        }
        return false;
    }
    settings_->adopt(candidate);
    return true;
}

ControlReply Master::on_control(ControlRequest const& request) {
    if (request.op == ControlOp::Inspect) {
        std::string const json = inspect_json();
        std::wstring const path = deskfeed_inspect_path(scope_, request.sender_pid);
        std::wstring error;
        if (!write_file_bytes(path, json, error)) {
            log_line(L"inspect: " + error);
            return ControlReply::Rejected;
        }
        log_format(L"inspect: wrote %s (%zu bytes)", path.c_str(), json.size());
        return ControlReply::Accepted;
    }

    // 任务栏组件的两个动作请求：只投递一条消息，立刻应答。
    //
    // 这里**不做**任何网络、磁盘或注入工作，也不等待：窗口过程跑在 SendMessageTimeoutW 的
    // 调用方线程上，DLL 那边即使是从自己的 worker 上发出来的，也不该让它按别人的预算挂住。
    // Accepted 只表示“动作已经排进主进程的消息队列”，取数是否成功要由显示帧自己说明。
    if (request.op == ControlOp::Refresh || request.op == ControlOp::ShowWidget) {
        if (!request.args.empty()) {
            log_line(L"control: 任务栏动作请求带了多余参数，拒绝");
            return ControlReply::BadRequest;
        }
        bool const refresh = request.op == ControlOp::Refresh;
        if (!::PostMessageW(server_.window(), refresh ? kMsgRefreshRequested : kMsgShowRequested, 0,
                            0)) {
            log_line(L"control: 任务栏动作请求投递失败");
            return ControlReply::Rejected;
        }
        log_format(L"control: 任务栏动作请求已排队（%s，来自 pid %lu）",
                   refresh ? L"刷新读数" : L"打开悬浮窗", request.sender_pid);
        return ControlReply::Accepted;
    }

    // 托盘屏幕配置：args 是完整启用集合。它必须**同步**落盘再应答，因为负载的菜单勾选语义
    // 是“主进程接受并保存了才算数”；写入只是一行 INI，不涉及网络或注入。
    if (request.op == ControlOp::SetScreens) {
        if (request.args.size() > kMaxTaskbarScreens) {
            log_line(L"control: 托盘屏幕数量超过上限，拒绝");
            return ControlReply::BadRequest;
        }
        std::vector<std::wstring> screens;
        screens.reserve(request.args.size());
        for (std::wstring const& id : request.args) {
            if (!taskbar_screen_id_valid(id)) {
                log_line(L"control: 托盘屏幕标识不合法，拒绝");
                return ControlReply::BadRequest;
            }
            bool duplicate = false;
            for (std::wstring const& existing : screens) {
                if (taskbar_screen_ids_equal(existing, id)) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                screens.push_back(id);
            }
        }
        if (!persist_taskbar_screens(screens)) {
            log_line(L"control: 托盘屏幕配置落盘失败，拒绝");
            return ControlReply::Rejected;
        }
        log_format(L"control: 托盘屏幕配置已落盘（%zu 项，来自 pid %lu）", screens.size(),
                   request.sender_pid);
        // 配置变化会在随后的 pump 里被 publish_display_outputs 看见并重发显示帧；不在这里
        // 直接发布，避免在控制窗口过程里碰共享内存与悬浮窗。
        return ControlReply::Accepted;
    }

    // 生产端菜单的一次点击：args 固定三项（菜单根 id、被点节点 id、指令原文）。command 只做
    // 长度校验，主进程**不信任**调用方带来的指令文本，按当前菜单树解析；这里只做校验与入队
    // （窗口过程不做网络、不等待），真正的 POST 在主循环里发。
    if (request.op == ControlOp::MenuCommand) {
        if (request.args.size() != 3) {
            log_line(L"control: 菜单指令参数个数不对，拒绝");
            return ControlReply::BadRequest;
        }
        std::string const menu_id = utf8_from_wide(request.args[0]);
        std::string const item_id = utf8_from_wide(request.args[1]);
        std::string const command = utf8_from_wide(request.args[2]);
        if (menu_id.empty() || item_id.empty()) {
            log_line(L"control: 菜单指令里的 id 为空，拒绝");
            return ControlReply::BadRequest;
        }
        if (menu_id.size() > kMaxIdBytes || item_id.size() > kMaxIdBytes ||
            command.size() > kMaxCommandBytes) {
            log_line(L"control: 菜单指令的字段超过协议上限，拒绝");
            return ControlReply::BadRequest;
        }
        MenuNode const* node = nullptr;
        wchar_t const* reason = nullptr;
        if (!menu_click_allowed(menu_id, item_id, &node, &reason)) {
            log_format(L"control: 菜单点击被拒绝（菜单 %s，项 %s，来自 pid %lu）：%s",
                       wide_from_utf8(menu_id).c_str(), wide_from_utf8(item_id).c_str(),
                       request.sender_pid, reason != nullptr ? reason : L"不可用");
            return ControlReply::Rejected;
        }
        enqueue_menu_click(menu_id, item_id);
        log_format(L"control: 菜单指令已入队（来自 pid %lu）", request.sender_pid);
        return ControlReply::Accepted;
    }

    Command command;
    std::wstring error;
    if (!command_parse(request.args, command, error)) {
        log_line(L"control: 参数不合法：" + error);
        return ControlReply::BadRequest;
    }
    switch (command.kind) {
        case CommandKind::QuitIfBound:
            if (!binding_.active() || binding_.pid() != command.pid) {
                log_format(L"control: --quit-if-bound %lu 不匹配（当前绑定 %s）", command.pid,
                           binding_.active() ? std::to_wstring(binding_.pid()).c_str() : L"无");
                return ControlReply::NotBound;
            }
            log_format(L"control: --quit-if-bound %lu 匹配；准备正常退出", command.pid);
            // 条件退出：消息带着当前绑定代次。**不**在这里置 closing_——随后到达的新接管
            // （新生产者）应当能取消这次退出，契约要求“被接管则不退出”。
            ::PostMessageW(server_.window(), kMsgQuit,
                           static_cast<WPARAM>(binding_generation_), 0);
            return ControlReply::Accepted;
        case CommandKind::Quit:
            log_line(L"control: --quit；准备正常退出");
            // 无条件退出：在返回接受**之前**就置 closing_。这是诚实的顺序——既然这条命令已经被
            // 接受、本实例马上要退出，就不能让紧接着到达的接管拿到一个“已接受”的假确认。
            closing_ = true;
            ::PostMessageW(server_.window(), kMsgQuit, 0, 0);
            return ControlReply::Accepted;
        case CommandKind::Apply:
            if (closing_) {
                // 退出已经排定（无条件退出已确认，或条件退出已经被消费）：本实例不会再继续服务，
                // 拒绝这条接管并如实返回 Rejected，绝不 ACK Accepted 之后马上消失。
                log_line(L"control: 实例已在退出流程里，拒绝新的接管（不假称已接受）");
                return ControlReply::Rejected;
            }
            return apply_command(command, request.sender_pid);
        case CommandKind::Start:
            log_line(L"control: 无参数命令：不改变地址与绑定");
            return ControlReply::Accepted;
        case CommandKind::Inspect:
        case CommandKind::Help:
            return ControlReply::BadRequest;
    }
    return ControlReply::BadRequest;
}

ControlReply Master::apply_command(Command const& command, std::uint32_t sender_pid) {
    // 1. 地址
    UrlParts parts;
    std::wstring url_error;
    if (!url_crack(command.url, parts, url_error)) {
        log_line(L"apply: 地址被拒绝：" + url_error);
        return ControlReply::Rejected;
    }
    // 菜单源地址与数据源分开校验：空表示没有菜单源；非空必须能解析成 http/https。
    UrlParts menu_parts;
    std::wstring menu_error;
    if (!command.menu_url.empty() &&
        !url_crack(command.menu_url, menu_parts, menu_error)) {
        log_line(L"apply: 菜单地址被拒绝：" + menu_error);
        return ControlReply::Rejected;
    }

    // 2. 生产者句柄（准备阶段：失败时不碰旧绑定）
    unsigned long const pid = command.has_pid ? command.pid : 0;
    std::uint64_t const next_binding_generation = next_binding_generation_++;
    ProcessBinding::Prepared prepared;
    if (command.has_pid) {
        if (pid == 0 || pid == 4 || pid == ::GetCurrentProcessId() ||
            (sender_pid != 0 && pid == sender_pid)) {
            log_format(L"apply: PID %lu 不合法（0 / System / 本进程 / 转发进程都不接受）", pid);
            return ControlReply::Rejected;
        }
        HANDLE const process = ::OpenProcess(SYNCHRONIZE, FALSE, pid);

        if (process == nullptr) {
            log_format(L"apply: 打不开 PID %lu：%s", pid, last_error_text().c_str());
            return ControlReply::Rejected;
        }
        std::string binding_error;
        if (!ProcessBinding::prepare(process, pid, next_binding_generation, server_.window(),
                                     kMsgBindingExit, prepared, binding_error)) {
            ::CloseHandle(process);  // 失败时句柄仍归调用方
            log_format(L"apply: 绑定 PID %lu 失败：%s", pid, wide_from_utf8(binding_error).c_str());
            return ControlReply::Rejected;
        }
    }

    // 3. 落盘：**候选克隆 + 原子替换 + 接过来**（先落盘、后提交内存）。
    //
    // 为什么不是“直接在正在用的这一份上改，失败再 load 回来”：save 失败时那一份已经带着被拒
    // 的候选值了，而“读回磁盘状态”这次回滚本身也可能失败（盘打不开、文件被占），于是内存里
    // 会留下一份既没落盘、又不像旧的脏状态。这里改成在**克隆**上改，落盘成功了才把克隆接进
    // 正在用的这一份；任何一步失败，正在用的那一份一个字节都没被碰过。
    bool changed = false;
    std::wstring settings_error;
    if (!settings_usable_) {
        ProcessBinding::discard(prepared);
        log_line(L"apply: 设置文件不可用，拒绝整条命令");
        return ControlReply::Rejected;
    }
    SettingsFile candidate = *settings_;
    candidate.set(L"source", L"url", command.url, &changed, settings_error);
    candidate.set(L"menu", L"url", command.menu_url, &changed, settings_error);
    if (command.has_poll_ms) {
        candidate.set(L"source", L"poll_ms",
                      std::to_wstring(schedule_clamp_poll(command.poll_ms).value), &changed,
                      settings_error);
    }
    if (command.has_retry_ms) {
        candidate.set(L"source", L"retry_ms",
                      std::to_wstring(schedule_clamp_retry(command.retry_ms).value), &changed,
                      settings_error);
    }
    if (command.has_timeout_ms) {
        candidate.set(L"source", L"timeout_ms",
                      std::to_wstring(schedule_clamp_timeout(command.timeout_ms).value), &changed,
                      settings_error);
    }
    if (!candidate.save_as(settings_->path(), settings_error)) {
        ProcessBinding::discard(prepared);
        log_line(L"apply: 保存设置失败：" + settings_error + L"；拒绝整条接管");
        // 正在用的那一份没被改过，不需要“回读”这种可能再失败一次的回滚。
        return ControlReply::Rejected;
    }
    settings_->adopt(candidate);  // 落盘成功：把候选接过来（内存与磁盘一致，且不回读）

    // 4. 提交运行时状态
    ScheduleConfig next_schedule = schedule_;
    if (command.has_poll_ms) {
        next_schedule.poll_ms = schedule_clamp_poll(command.poll_ms).value;
    }
    if (command.has_retry_ms) {
        next_schedule.retry_ms = schedule_clamp_retry(command.retry_ms).value;
    }
    if (command.has_timeout_ms) {
        next_schedule.timeout_ms = schedule_clamp_timeout(command.timeout_ms).value;
    }

    bool const url_changed = command.url != url_;
    schedule_ = next_schedule;
    scheduler_.set_config(schedule_);
    binding_generation_ = next_binding_generation;
    if (command.has_pid) {
        binding_.commit(prepared);
    } else {
        binding_.clear();
    }

    if (url_changed) {
        // 换源：清空旧源缓存并取消旧源在途取数，立刻取新源。菜单源独立，不因读数换源而清空。
        cancel_active_job();
        ++source_generation_;
        url_ = command.url;
        configured_ = true;
        health_.set_configured(true);
        scheduler_.reset(monotonic_ms());
        log_format(L"apply: 地址已切换为 %s（source generation %llu）", redact(url_).c_str(),
                   source_generation_);
    } else {
        url_ = command.url;
        if (!configured_) {
            configured_ = true;
            health_.set_configured(true);
            scheduler_.reset(monotonic_ms());
        }
        log_format(L"apply: 地址未变（%s），按命令要求执行了重绑（binding generation %llu）",
                   redact(url_).c_str(), binding_generation_);
    }
    // 菜单源只在地址值变化时换代：换读数 URL 但菜单 URL 不变时菜单连接、菜单树、pending
    // 全部保持；新值或清空才取消旧连接/清空旧状态并立刻连接新源。
    if (command.menu_url != menu_url_) {
        start_menu_source(command.menu_url);
    }
    if (command.has_pid) {
        log_format(L"apply: 绑定生产者 PID %lu", pid);
    } else {
        log_line(L"apply: 已解除生产者绑定，转为独立运行");
    }
    return ControlReply::Accepted;
}

Master::Job* Master::find_job(std::uint64_t id) {
    for (Job& job : jobs_) {
        if (job.id == id) {
            return &job;
        }
    }
    return nullptr;
}

void Master::start_job() {
    // 先把这一次取数需要的元数据全部复制成局部量，再交给线程：
    // 线程一跑起来就会拿 context，并在结束时删掉它，之后再读 context 就是 use-after-free。
    std::uint64_t const job_id = next_job_id_++;
    std::uint64_t const generation = source_generation_;
    std::wstring const url = url_;
    HttpLimits const limits{kMaxBodyBytes, kMaxRedirects, schedule_.timeout_ms};
    std::shared_ptr<std::atomic<bool>> abort = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> finished_without_result =
        std::make_shared<std::atomic<bool>>(false);

    auto* context = new FetchJobContext();
    context->job_id = job_id;
    context->generation = generation;
    context->url = url;
    context->limits = limits;
    context->abort = abort;
    context->notify = server_.window();
    context->queue = outcomes_;  // 线程自己持有一份队列所有权（见 FetchJobContext 的说明）
    context->finished_without_result = finished_without_result;
    context->refuse_outcome = test_refuse_outcome_;

    // 失败注入点（见成员说明）在**创建线程之前**就分流：绝不允许“线程已经跑起来、再假装它
    // 没起来”。那样做等于让工作线程去读一个马上被 delete 的 context（真实的 use-after-free），
    // 测出来的就不是“创建失败这条收尾路径”，而是一个自己造出来的崩溃。
    HANDLE const thread = test_fail_thread_
                              ? nullptr
                              : ::CreateThread(nullptr, 0, &fetch_thread_entry, context, 0, nullptr);
    if (thread == nullptr) {
        if (test_fail_thread_) {
            log_line(L"fetch: 测试失败注入点生效，按 CreateThread 失败处理（未创建线程）");
        } else {
            log_format(L"fetch: CreateThread 失败：%s", last_error_text().c_str());
        }
        delete context;
        health_.apply_failure(FailureKind::Internal, "无法启动取数线程", wall_ms());
        scheduler_.on_result(false, monotonic_ms());
        return;
    }
    Job job;
    job.id = job_id;
    job.generation = generation;
    job.thread = thread;
    job.active = true;
    job.abort = abort;
    job.finished_without_result = finished_without_result;
    jobs_.push_back(std::move(job));
    active_job_id_ = job_id;
    fetch_deadline_ms_ = monotonic_ms() + schedule_.timeout_ms;
    log_format(L"fetch: 开始第 %llu 次取数（job %llu，预算 %lld ms，地址 %s）", generation, job_id,
               schedule_.timeout_ms, redact(url_).c_str());
}

void Master::cancel_active_job() {
    if (active_job_id_ == 0) {
        return;
    }
    if (Job* job = find_job(active_job_id_)) {
        job->active = false;
        job->timed_out = true;
        if (job->abort) {
            job->abort->store(true);
        }
    }
    active_job_id_ = 0;
}

void Master::reap_jobs() {
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        // 只回收“结果已经处理过或已经放弃”的作业。活动作业即使线程已经结束，
        // 也要等它那条结果消息被处理完（那时 active 才会变 false），否则会把有效结果误丢。
        if (!it->active && ::WaitForSingleObject(it->thread, 0) == WAIT_OBJECT_0) {
            ::CloseHandle(it->thread);
            it = jobs_.erase(it);
        } else {
            ++it;
        }
    }
}

void Master::on_fetch_done(std::unique_ptr<FetchOutcome> outcome) {
    if (!outcome) {
        return;
    }
    Job* job = find_job(outcome->job_id);
    bool const relevant = job != nullptr && job->active && !job->timed_out &&
                          outcome->job_id == active_job_id_ &&
                          outcome->generation == source_generation_ &&
                          outcome->http.failure != HttpFailure::Aborted;
    if (!relevant) {
        log_format(L"fetch: 丢弃迟到结果（job %llu，source generation %llu，当前 %llu）",
                   outcome->job_id, outcome->generation, source_generation_);
        return;
    }
    job->active = false;
    active_job_id_ = 0;
    long long const now = monotonic_ms();
    long long const wall = wall_ms();

    if (outcome->http.ok && outcome->validation.ok) {
        health_.apply_snapshot(outcome->snapshot, wall);
        scheduler_.on_result(true, now);
        log_format(L"fetch: 成功，%zu 条%s", outcome->snapshot.items.size(),
                   outcome->snapshot.has_expires_at ? L"，带到期时间" : L"");
        return;
    }

    FailureKind kind = FailureKind::Transport;
    std::string reason;
    if (!outcome->http.ok) {
        kind = failure_from_http(outcome->http.failure);
        reason = outcome->http.error;
        if (kind == FailureKind::None) {
            return;  // 主动取消，不当作失败
        }
    } else {
        kind = failure_from_validation(outcome->validation.kind);
        reason = outcome->validation.message;
    }
    health_.apply_failure(kind, reason, wall);
    scheduler_.on_result(false, now);
    log_format(L"fetch: 失败（%s）：%s", wide_from_utf8(failure_kind_name(kind)).c_str(),
               wide_from_utf8(reason).c_str());
}

void Master::on_binding_exit(std::uint64_t generation) {
    if (generation != binding_generation_ || !binding_.active()) {
        log_format(L"binding: 忽略旧代次的退出回调（generation %llu，当前 %llu）", generation,
                   binding_generation_);
        return;
    }
    // 代次对得上还不够：当前绑定的进程句柄必须真的已经触发。一次没提交的绑定尝试留下的
    // 迟到消息会带着一个“看起来对得上”的代次到达，只按代次判定会误退新实例。
    if (!binding_.signaled()) {
        log_format(L"binding: 代次 %llu 的回调到达，但当前绑定的 PID %lu 仍在运行；忽略",
                   generation, binding_.pid());
        return;
    }
    log_format(L"binding: 绑定生产者 PID %lu 已退出；实例准备正常退出", binding_.pid());
    // 退出请求带着**产生它的那个绑定代次**。判定放在这里、动作却要等到消息被消费，中间可能有
    // 一次新的接管把 binding_generation_ 推进——那时这条消息必须被丢弃（见 consume_quit）。
    ::PostMessageW(server_.window(), kMsgQuit, static_cast<WPARAM>(generation), 0);
}

void Master::consume_quit(std::uint64_t wanted) {
    // wanted == 0 是无条件退出（`--quit` / 悬浮窗菜单），不得被任何新绑定取消。
    // wanted != 0 是条件退出：只有它投递时对应的绑定**仍然是当前绑定**时才作数。
    // 这里必须重新核验，不能信任投递时的判定：中间可能已经有新生产者接管（binding_generation_
    // 被推进、binding_ 被换成新句柄），旧生产者的退出不得关闭当前实例。
    if (wanted != 0 && (wanted != binding_generation_ || !binding_.active())) {
        log_format(L"quit: 丢弃已被新绑定取代的条件退出（generation %llu，当前 %llu）", wanted,
                   binding_generation_);
        return;
    }
    closing_ = true;
    quit_requested_ = true;
    drop_pending_menu_clicks(L"实例准备退出");
    // 悬浮窗的右键菜单用 TrackPopupMenu 在本线程上开了一个**嵌套模态循环**；主循环在它返回
    // 之前跑不到 quit_requested_ 的判定处。EndMenu 结束的是**调用线程的**活动菜单——也就是我们
    // 自己那个窗口的菜单；没有活动菜单时它是无操作（返回值在这里不代表任何语义，所以不据此下结论）。
    // 它不会、也不该去动别的进程的窗口/菜单（别的进程的模态菜单本来就不阻塞我们的线程），
    // 所以不必枚举桌面、也不对别人的 HWND 下手。
    ::EndMenu();
    log_line(L"quit: 已调用 EndMenu 结束本线程可能存在的活动菜单");
}

void Master::drain_pending_quits(long long now) {
    if (pending_quits_.empty()) {
        return;
    }
    std::vector<PendingQuit> ready;
    std::vector<PendingQuit> waiting;
    for (PendingQuit const& item : pending_quits_) {
        (item.due_ms <= now ? ready : waiting).push_back(item);
    }
    pending_quits_.swap(waiting);
    for (PendingQuit const& item : ready) {
        consume_quit(item.wanted);  // 仍按原代次核验；被新绑定取代的照样丢弃
    }
}

void Master::shutdown() {
    log_line(L"deskfeed: shutting down");
    drop_pending_menu_clicks(L"实例正在关闭");
    // 心跳先停：收尾过程中再触发一次 pump 只会往一条正在拆的路径上加事。
    server_.stop_heartbeat();
    // 取消是真的：HTTP 层每隔约 50 ms 看一次取消标志，并会关掉在途的请求句柄，
    // 所以这里的等待通常几毫秒就结束。上限只是兜底：超时也只记日志，不阻塞退出。
    for (Job& job : jobs_) {
        if (job.abort) {
            job.abort->store(true);
        }
    }
    for (Job& job : jobs_) {
        if (job.thread != nullptr) {
            if (::WaitForSingleObject(job.thread, kShutdownJoinMs) != WAIT_OBJECT_0) {
                log_format(L"deskfeed: 取数线程 %llu 未在 %u ms 内退出，放弃等待", job.id,
                           kShutdownJoinMs);
            }
            ::CloseHandle(job.thread);
            job.thread = nullptr;
        }
    }
    jobs_.clear();
    // 菜单连接线程与菜单指令线程：先取消，再按上限等它退出；超时只记日志，不阻塞退出。
    stop_menu_worker();
    abort_menu_posts();
    for (MenuPostJob& job : menu_post_jobs_) {
        if (job.thread != nullptr) {
            if (::WaitForSingleObject(job.thread, kShutdownJoinMs) != WAIT_OBJECT_0) {
                log_line(L"deskfeed: 菜单指令线程未在预算内退出，放弃等待");
            }
            ::CloseHandle(job.thread);
            job.thread = nullptr;
        }
    }
    menu_post_jobs_.clear();
    for (MenuPending& pending : menu_pending_) {
        if (pending.abort) {
            pending.abort->store(true);
        }
    }
    menu_pending_.clear();
    if (menu_events_) {
        menu_events_->stop_accepting();
    }
    if (menu_post_outcomes_) {
        menu_post_outcomes_->stop_accepting();
    }
    // 万一还有线程没真正 return，它手里那份所有权会让队列与锁继续有效，直到它自己结束。
    // 绝不在还有线程可能碰它的时候销毁队列。
    if (outcomes_) {
        outcomes_->stop_accepting();
    }
    // 先撤任务栏那块：它是唯一会碰**别的进程**的那条路。收尾只**请求**一次停止（异步、不等待、
    // 不重试、绝不强杀）；再发一帧 closed 叫醒还挂着的负载去清理自己那部分显示。
    supervisor_.shutdown();
    if (frame_producer_.created()) {
        frame_producer_.publish_closed(wall_ms());
    }
    // 悬浮窗随后关：destroy() 会**同步**再调一次 save_preferences（补写欠着的锚点），
    // 所以 settings_ 必须活到它返回之后——Master 到析构才会释放 settings_，这里绝不能提前 reset。
    if (widget_created_) {
        widget_.destroy();
        widget_created_ = false;
    }
    binding_.clear();
    server_.destroy();
}

int Master::run() {
    if (!initialize_control()) {
        return 7;
    }

    // 先读磁盘上的调度配置：即使启动命令一个调度开关都不给，也要沿用保存的值；
    // 命令里显式给的 --poll-ms / --retry-ms / --timeout-ms 随后覆盖它。
    SourceSettings source = settings_ ? settings_->read_source() : SourceSettings{};
    std::wstring startup_menu_url;
    ScheduleConfig config;
    config.poll_ms = schedule_clamp_poll(source.poll_ms).value;
    config.retry_ms = schedule_clamp_retry(source.retry_ms).value;
    config.timeout_ms = schedule_clamp_timeout(source.timeout_ms).value;
    schedule_ = config;
    scheduler_.set_config(schedule_);

    if (command_.kind == CommandKind::Apply) {
        ControlReply const reply = apply_command(command_, 0);
        if (reply != ControlReply::Accepted) {
            log_line(L"deskfeed: 首次启动的命令被拒绝，退出");
            server_.destroy();
            log_close();
            return reply == ControlReply::Rejected ? 6 : 2;
        }
    } else {
        if (!source.url.empty()) {
            UrlParts parts;
            std::wstring url_error;
            if (url_crack(source.url, parts, url_error)) {
                url_ = source.url;
                configured_ = true;
                health_.set_configured(true);
                scheduler_.reset(monotonic_ms());
                log_format(L"deskfeed: 用保存的地址独立启动：%s", redact(url_).c_str());
            } else {
                configured_ = false;
                health_.set_configured(false);
                log_line(L"deskfeed: 保存的地址不合法：" + url_error);
            }
        } else {
            configured_ = false;
            health_.set_configured(false);
            log_line(L"deskfeed: 没有保存的地址；显示“未配置 URL”");
        }
        if (!source.menu_url.empty()) {
            UrlParts menu_parts;
            std::wstring menu_error;
            if (url_crack(source.menu_url, menu_parts, menu_error)) {
                startup_menu_url = source.menu_url;
            } else {
                log_line(L"deskfeed: 保存的菜单地址不合法：" + menu_error);
            }
        }
    }

    // 到这里为止首份状态**已经被接受**了：
    //   * `--url` 命令：apply_command 返回 Accepted（地址校验过、绑定准备过、配置落盘过）；
    //   * 无参数启动：保存的状态读出来了，地址校验过，或明确判定为“未配置 URL”。
    // 只有从这一刻起才建显示面（显示邮箱、悬浮窗、任务栏编排）——首份命令被拒绝时，上面那条
    // 分支已经带着退出码走掉了，绝不留下一块按生产命名建好的邮箱或一次注入副作用。
    if (!start_display_face()) {
        server_.destroy();
        log_close();
        return 7;
    }

    // 保存的菜单源独立于读数：没有读数地址时也可以单独建立菜单连接。
    if (command_.kind != CommandKind::Apply && !startup_menu_url.empty()) {
        start_menu_source(startup_menu_url);
    }

    // 显示面一就位就先发一帧（force）：读端一挂上就该有东西可读，不必等第一次取数回来。
    // 这也是“任务栏组件被打开/重新注入时立刻给一帧缓存”的同一条路径。
    publish_display_outputs(true);

    for (;;) {
        if (quit_requested_) {
            break;
        }
        // 状态推进与发帧都在这一处（模态循环期间由窗口过程/心跳再调它一次）。
        pump(false);
        if (quit_requested_) {
            break;
        }

        // 等待时间：时钟域不能混。调度与超时用单调时钟，到期是快照里的绝对 Unix 时间。
        long long const now = monotonic_ms();
        bool const at_valve = jobs_.size() >= kMaxFetchJobs;
        long long wait = 60000;
        if (active_job_id_ != 0) {
            wait = fetch_deadline_ms_ - now;
        } else if (at_valve) {
            wait = 1000;  // 作业记录已到硬上限：等某个被放弃的取数收手
        } else if (configured_) {
            wait = scheduler_.due_ms() - now;
        }
        long long const expiry = health_.next_expiry_ms();
        if (expiry >= 0) {
            long long const expiry_wait = expiry - wall_ms();
            if (expiry_wait < wait) {
                wait = expiry_wait;
            }
        }
        for (MenuPending const& pending : menu_pending_) {
            long long const pending_wait = pending.deadline_ms - now;
            if (pending_wait < wait) {
                wait = pending_wait;
            }
        }
        if (wait < 0) {
            wait = at_valve ? 1000 : 0;
        }
        if (wait > 60000) {
            wait = 60000;
        }
        if (wait > kHeartbeatMs) {
            // 心跳最快也就 1 s 一次：再长的等待没有意义，只会让模态循环之后的状态推进变钝。
            wait = kHeartbeatMs;
        }

        HANDLE handles[kMaxFetchJobs]{};
        DWORD count = 0;
        for (Job const& job : jobs_) {
            if (count < kMaxFetchJobs) {
                handles[count++] = job.thread;
            }
        }
        DWORD const waited = ::MsgWaitForMultipleObjects(count, count > 0 ? handles : nullptr, FALSE,
                                                         static_cast<DWORD>(wait), QS_ALLINPUT);
        if (waited == WAIT_FAILED) {
            log_format(L"deskfeed: MsgWaitForMultipleObjects 失败：%s", last_error_text().c_str());
            break;
        }

        MSG message{};
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                quit_requested_ = true;
                break;
            }
            // 主进程自己的 WM_APP / 心跳：与窗口过程走同一个处理函数（那里也有一条入口，
            // 因为嵌套模态循环只会把消息派发到窗口过程，不会回到这里）。
            if (on_window_message(message.message, message.wParam, message.lParam)) {
                continue;
            }
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }

        // 消息先处理完再回收线程：取数结果正是通过消息投递的，先回收会把结果误判成迟到。
        reap_jobs();

        // 消息处理阶段（取数结果、控制命令）改过模型的话，在本轮结束前再落地一次。
        pump(false);
    }

    shutdown();
    log_line(L"deskfeed: gone");
    log_close();
    return 0;
}

void Master::drain_outcomes() {
    if (!outcomes_) {
        return;
    }
    for (;;) {
        std::unique_ptr<FetchOutcome> outcome = outcomes_->pop();
        if (!outcome) {
            return;
        }
        on_fetch_done(std::move(outcome));
    }
}

bool Master::on_window_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
        case kMsgFetchDone:
            // 唤醒消息**不带指针**：结果在队列里，出队处理。带指针的投递会在嵌套模态循环里
            // 被 DefWindowProc 静默吞掉（结果丢失 + 内存泄漏），所以这里只认队列。
            (void)lparam;
            drain_outcomes();
            return true;
        case kMsgBindingExit:
            on_binding_exit(static_cast<std::uint64_t>(wparam));
            return true;
        case kMsgQuit: {
            // wParam = 投递时记下的绑定代次（0 = 无条件退出）。判定与动作分两处，所以真正的
            // 核验发生在 consume_quit 里——这里只负责“要不要把它推迟消费”。
            std::uint64_t const wanted = static_cast<std::uint64_t>(wparam);
            if (defer_quits_ && pending_quits_.size() < kMaxDeferredQuits) {
                pending_quits_.push_back(
                    PendingQuit{wanted, monotonic_ms() + static_cast<long long>(defer_quit_ms_)});
                log_format(L"quit: 测试注入点延迟消费退出消息 %lu ms（generation %llu，队列 %zu）",
                           defer_quit_ms_, wanted, pending_quits_.size());
                return true;
            }
            consume_quit(wanted);
            return true;
        }
        case kMsgRefreshRequested:
            // 任务栏那块被双击/点「立即刷新读数」：对**当前**地址立刻取一次数。
            // 不追加任何查询参数、不改调度配置、不动绑定与地址——一次性的取数请求。
            // 已经有一次有效取数在跑时不做第二次：刷新不是“多开一条并行请求”。
            if (configured_ && active_job_id_ == 0) {
                log_line(L"refresh: 任务栏请求立即刷新，对当前地址再取一次");
                start_job();
            } else if (!configured_) {
                log_line(L"refresh: 没有配置地址，刷新请求不产生取数");
            } else {
                log_line(L"refresh: 已经有一次取数在跑，刷新请求合并到这一次");
            }
            return true;
        case kMsgShowRequested:
            // 任务栏那块被双击：把悬浮窗叫出来。窗口本体由桌面侧负责，主进程这边要做的
            // 是**取消用户的隐藏意图**（并落盘），窗口才会真的出现；`--headless` 下没有
            // 悬浮窗可显示，请求到此为止（不建窗口、不注入）。
            show_requested_ = true;
            return true;
        case kMsgMenuEvent:
            // 菜单连接线程送来事件/状态（队列里，不在消息里带指针）：出队推进状态机后再发帧。
            (void)wparam;
            (void)lparam;
            drain_menu_events();
            pump(true);
            return true;
        case kMsgMenuPostDone:
            // 菜单指令 POST 线程结束：结果在队列里，出队结算（同样不带指针）。
            (void)wparam;
            (void)lparam;
            drain_menu_post_outcomes();
            pump(true);
            return true;
        case kMsgMenuCommand:
            // 任务栏/悬浮窗点中的生产端叶子：按当前菜单树逐条校验并提交（网络在独立线程）。
            (void)wparam;
            (void)lparam;
            process_pending_menu_clicks();
            pump(true);
            return true;
        default:
            break;
    }
    if (message == WM_TIMER) {
        // 心跳：模态循环期间主循环跑不到，靠它把状态机继续推下去。空转时 pump 什么也不做。
        pump(true);
        return true;
    }
    return false;
}

void Master::pump(bool from_modal_dispatch) {
    if (pumping_) {
        // 嵌套模态循环里再派发到同一条消息：绝不递归进状态机。
        (void)from_modal_dispatch;
        return;
    }
    pumping_ = true;

    long long const now = monotonic_ms();
    // 被测试注入点延迟的退出消息在这里到期消费：到期之前不会置 closing_/quit_requested_，
    // 所以“退出已投递、尚未生效”的那段窗口是确定可用的。
    drain_pending_quits(now);
    health_.tick(wall_ms());

    // 整次取数的墙钟预算由主进程守：到点就当场宣布失败并放弃这次取数，
    // 不等底层调用自己超时（慢速滴流也拖不过这个截止）。
    if (active_job_id_ != 0 && now >= fetch_deadline_ms_) {
        if (Job* job = find_job(active_job_id_)) {
            job->active = false;
            job->timed_out = true;
            if (job->abort) {
                job->abort->store(true);
            }
        }
        active_job_id_ = 0;
        health_.apply_failure(FailureKind::Timeout,
                              "超过 " + std::to_string(schedule_.timeout_ms) + " ms 整次取数预算",
                              wall_ms());
        scheduler_.on_result(false, now);
        log_format(L"fetch: 超过 %lld ms 墙钟预算，放弃这一次", schedule_.timeout_ms);
    }

    // 工作线程报告“结果没能入队”（队列满 / 已经停止接受 / 线程内异常）：立刻把这次取数按
    // 内部失败收尾并释放名额，不干等墙钟预算。线程本身会自己结束，reap_jobs 随后回收它。
    if (active_job_id_ != 0) {
        if (Job* job = find_job(active_job_id_)) {
            if (job->finished_without_result && job->finished_without_result->load()) {
                job->active = false;
                job->timed_out = true;  // 结果不会再来：当已放弃处理
                active_job_id_ = 0;
                health_.apply_failure(FailureKind::Internal, "取数结果没能交回主进程", wall_ms());
                scheduler_.on_result(false, now);
                log_format(L"fetch: job %llu 的结果没能入队，按内部失败收尾", job->id);
            }
        }
    }

    std::size_t live_jobs = 0;
    for (Job const& job : jobs_) {
        if (job.active) {
            ++live_jobs;
        }
    }

    if (configured_ && active_job_id_ == 0 && scheduler_.due_ms() <= now &&
        live_jobs < kMaxLiveFetches && jobs_.size() < kMaxFetchJobs) {
        start_job();
    }

    // 菜单源：回收已结束的连接/指令线程，检查 pending 是否超过回执期限。
    reap_menu_threads();
    pump_menu_pending(now);

    if (show_requested_) {
        show_requested_ = false;
        // 任务栏那块的双击/「打开桌面悬浮窗」：请悬浮窗显示自己。它会清掉用户的隐藏意图并
        // 落盘（经 save_preferences 回调），然后按全屏让位等规则决定是否真的露出来。
        // 这里**不**顺便取数：显示是显示，取数是取数；`--hidden` 只是本次运行的开关，
        // 窗口在 force_hidden 下不会露出来，也绝不会因此改掉用户保存的 hidden。
        if (widget_created_) {
            widget_.show_from_request();
        } else {
            log_line(L"show: 任务栏请求打开悬浮窗，但本次运行没有悬浮窗（--headless）");
        }
    }

    // 任务栏编排：非阻塞地回收已经退出的注入器，再按当前目标状态决定下一步动作。
    // 它绝不阻塞、绝不强杀；一次动作还在跑时只把意图记成令牌。
    supervisor_.tick(now);

    // 在阻塞等待之前发布，位置在**本轮全部状态转换之后**：到期 tick、整次取数的墙钟截止，
    // 以及 start_job() 自己（CreateThread 失败会当场 apply_failure(Internal)）。再往下主循环
    // 就要睡到下一个轮询点；只在循环末尾发布会让显示面在“模型已经变了”之后继续显示旧状态，
    // 直到下一次取数或别的消息把它叫醒。到期由主进程按绝对时间独立判定，失败一发生就进入
    // 整体失效——这两个时刻起就必须是读端看到它们的时刻。revision 没变时这里是空操作。
    publish_display_outputs(false);

    pumping_ = false;
}

std::string Master::inspect_json() const {
    bool url_removed = false;
    std::wstring const runtime_redacted = url_redact(url_, &url_removed);
    bool disk_removed = false;
    std::wstring disk_url;
    if (settings_) {
        disk_url = settings_->read_source().url;
    }
    std::wstring const disk_redacted = url_redact(disk_url, &disk_removed);

    View const view = health_.view();
    long long const now = monotonic_ms();
    long long const next_fetch =
        configured_ ? std::max<long long>(0, scheduler_.due_ms() - now) : 0;

    std::string out = "{";
    out += "\"instance\":" + json_wstring(scope_);
    out += ",\"masterPid\":" + std::to_string(::GetCurrentProcessId());
    out += ",\"runtimeUrl\":" + json_wstring(runtime_redacted);
    out += ",\"runtimeUrlRedacted\":" + std::string(url_removed ? "true" : "false");
    out += ",\"diskUrl\":" + json_wstring(disk_redacted);
    out += ",\"configured\":" + std::string(configured_ ? "true" : "false");
    if (binding_.active()) {
        out += ",\"boundPid\":" + std::to_string(binding_.pid());
    } else {
        out += ",\"boundPid\":null";
    }
    out += ",\"sourceGeneration\":" + std::to_string(source_generation_);
    out += ",\"bindingGeneration\":" + std::to_string(binding_generation_);
    out += ",\"schedule\":{\"pollMs\":" + std::to_string(schedule_.poll_ms) +
           ",\"retryMs\":" + std::to_string(schedule_.retry_ms) +
           ",\"timeoutMs\":" + std::to_string(schedule_.timeout_ms) + "}";
    out += ",\"nextFetchInMs\":" + std::to_string(next_fetch);

    // 菜单源的运行状态：只暴露脱敏地址、连接状态、代次、最后 revision、pending 数量与最近结果
    // 状态，不暴露 streamId、菜单内容、指令文本或生产端原始提示。
    bool menu_removed = false;
    std::wstring const menu_redacted = url_redact(menu_url_, &menu_removed);
    char const* menu_connection = "disabled";
    switch (menu_state_) {
        case MenuConnectionState::Disabled: menu_connection = "disabled"; break;
        case MenuConnectionState::Connecting: menu_connection = "connecting"; break;
        case MenuConnectionState::Connected: menu_connection = "connected"; break;
        case MenuConnectionState::Disconnected: menu_connection = "disconnected"; break;
    }
    out += ",\"menuUrl\":" + json_wstring(menu_redacted);
    out += ",\"menuConfigured\":" + std::string(menu_url_.empty() ? "false" : "true");
    out += ",\"menuGeneration\":" + std::to_string(menu_generation_);
    out += ",\"menuConnection\":\"";
    out += menu_connection;
    out += "\"";
    out += ",\"menuRevision\":";
    if (menu_has_revision_) {
        out += std::to_string(menu_revision_);
    } else {
        out += "null";
    }
    out += ",\"menuPendingCount\":" + std::to_string(menu_pending_.size());
    out += ",\"menuFeedback\":";
    if (menu_feedback_.present) {
        out += "{\"status\":" + json_string(menu_feedback_.status) + "}";
    } else {
        out += "null";
    }
    out += ",\"menuRootCount\":" + std::to_string(menu_menus_.size());

    // 托盘屏幕的持久配置（不是本次退化后的实际落点）。键不存在时 enabled 为空表，
    // configured=false 表示运行期按“仅主屏”的缺省处理；退化不修改它。
    TaskbarScreensConfig const screens = read_taskbar_screens_config(settings_.get());
    out += ",\"taskbarScreens\":{\"configured\":";
    out += screens.configured ? "true" : "false";
    out += ",\"enabled\":[";
    for (std::size_t index = 0; index < screens.ids.size(); ++index) {
        if (index > 0) {
            out += ",";
        }
        out += json_wstring(screens.ids[index]);
    }
    out += "]}";

    char const* kind = "waiting";
    if (view.kind == ViewKind::Content) {
        kind = "content";
    } else if (view.kind == ViewKind::Error) {
        kind = "error";
    }
    out += ",\"view\":{\"kind\":\"";
    out += kind;
    out += "\",\"alarm\":" + std::string(view.alarm ? "true" : "false");
    out += ",\"failure\":" + json_string(failure_kind_name(view.failure));
    out += ",\"reason\":" + json_string(view.reason);
    out += ",\"items\":[";
    for (std::size_t index = 0; index < view.items.size(); ++index) {
        ViewItem const& item = view.items[index];
        if (index > 0) {
            out += ",";
        }
        out += "{\"id\":" + json_string(item.id) + ",\"label\":" + json_string(item.label) +
               ",\"value\":" + json_string(item.value) +
               ",\"state\":" + json_string(item_state_name(item.state)) +
               ",\"detail\":" + json_string(item.detail) + "}";
    }
    out += "]}";

    out += ",\"hasSnapshot\":" + std::string(health_.has_snapshot() ? "true" : "false");
    out += ",\"expired\":" + std::string(health_.expired() ? "true" : "false");
    out += ",\"receivedAtMs\":";
    out += health_.has_snapshot() ? std::to_string(health_.received_at_ms()) : std::string("null");
    out += ",\"expiresAtMs\":";
    if (health_.has_snapshot() && health_.snapshot().has_expires_at) {
        out += std::to_string(health_.snapshot().expires_at_ms);
    } else {
        out += "null";
    }
    out += "}";
    return out;
}

std::wstring default_class_name(std::wstring const& scope) {
    return scoped_name(kControlWindowClassBase, scope);
}

std::wstring master_mutex_name(std::wstring const& scope) {
    return scoped_name(L"Local\\DeskFeed-master", scope);
}

// 带 `--wait-exit-ms` 的退出转发：**只有**真正拿到目标实例进程的 SYNCHRONIZE 句柄、并在确认
// 返回 `Accepted` 之后等到那个句柄真的触发，才返回 0。
//
// 这里刻意 fail closed：拿不到句柄、控制窗口不在、或者窗口属主在发送前发生变化，都返回 5
// （不确定）并且**不发送 IPC**。绝不退化成“只等确认”的旧语义——那会让调用方把一次 ACK 当成
// “实例已经退出”，从而在旧实例还活着（或正在收尾）时误判为可以另起一个。
//
// 句柄必须是**发送前**从控制窗口属主 PID 上拿到的那个：确认返回之后实例可能立刻销毁窗口，
// 那时再按 PID 重新打开就是在猜“还是同一个实例”。发送前会再核一次属主 PID 与句柄存活，
// 避免 HWND 被复用后把请求发给另一个实例。
int forward_quit_and_wait(std::vector<std::wstring> const& args, std::wstring const& class_name,
                          unsigned long wait_exit_ms, bool allow_test_failpoints) {
    ControlRequest request;
    request.op = ControlOp::Command;
    request.sender_pid = ::GetCurrentProcessId();
    request.args = args;

    HWND const window = control_find_window(class_name);
    if (window == nullptr) {
        // 调用方已经确认互斥体被占（有实例），但控制窗口不在：实例正在收尾，拿不到真实 PID。
        // 不能冒充“实例已退出”，也不去猜一个 PID。
        console_write_stderr(L"deskfeed: 找不到实例的控制窗口，无法确认它是否真的退出（不确定）\n");
        return 5;
    }
    DWORD owner_pid = 0;
    ::GetWindowThreadProcessId(window, &owner_pid);
    if (owner_pid == 0 || owner_pid == ::GetCurrentProcessId()) {
        console_write_stderr(L"deskfeed: 控制窗口的属主进程不合法，无法确认目标实例（不确定）\n");
        return 5;
    }
    // 测试注入点：模拟 OpenProcess 失败，用来确定性验证“拿不到句柄就不发 IPC、返回 5”这条
    // fail-closed 路径。只在隔离实例（scope 非空）里可能生效。
    bool const simulate_no_handle =
        allow_test_failpoints && read_test_environment(L"DESKFEED_TEST_FAIL_WAIT_HANDLE") == L"1";
    HANDLE const master_process =
        simulate_no_handle ? nullptr : ::OpenProcess(SYNCHRONIZE, FALSE, owner_pid);
    if (master_process == nullptr) {
        // 拿不到一个能等它退出的句柄 = 没有任何“实例是否真的退出”的证据。fail closed：不发 IPC。
        console_write_stderr(L"deskfeed: 拿不到实例进程的同步句柄，无法确认它是否真的退出（不确定）\n");
        return 5;
    }
    // 发送前的第二次身份核验：窗口还在、属主还是同一个 PID、句柄还没触发。
    DWORD recheck_pid = 0;
    if (::IsWindow(window)) {
        ::GetWindowThreadProcessId(window, &recheck_pid);
    }
    if (recheck_pid != owner_pid || ::WaitForSingleObject(master_process, 0) == WAIT_OBJECT_0) {
        ::CloseHandle(master_process);
        console_write_stderr(L"deskfeed: 控制窗口的属主在发送前发生变化，无法确认目标实例（不确定）\n");
        return 5;
    }

    ControlReply reply = ControlReply::BadRequest;
    std::string error;
    if (!control_send_window(window, request, kControlSendTimeoutMs, reply, error)) {
        ::CloseHandle(master_process);
        console_write_stderr(L"deskfeed: 没有收到实例确认（" + wide_from_utf8(error) +
                             L"）；这不代表命令没有执行\n");
        return 5;
    }
    int result = 0;
    switch (reply) {
        case ControlReply::Accepted: {
            // 只有这个**发送前**捕获的句柄真的触发，才算“实例已退出”。
            DWORD const waited = ::WaitForSingleObject(master_process, wait_exit_ms);
            if (waited != WAIT_OBJECT_0) {
                // 到点还没退：仍然属于“未确认退出”，不能当成没执行，更不许补杀或重开。
                console_write_stderr(L"deskfeed: 等待实例退出超时；命令已被接受，实例可能稍后退出\n");
                result = 5;
            }
            break;
        }
        case ControlReply::NotBound:
            result = 0;  // 条件不匹配：成功返回、什么都不做（安全 no-op），不等待
            break;
        case ControlReply::Rejected:
        case ControlReply::BadRequest:
            console_write_stderr(L"deskfeed: 运行中的实例拒绝了这条命令\n");
            result = 6;
            break;
    }
    ::CloseHandle(master_process);
    return result;
}

// 把一条命令转发给运行中的实例。
//
// `wait_exit_ms == 0`（缺省）= 旧语义：只等 IPC 确认，确认不等于实例已经退出。这条路径与
// 之前完全一致，私有调用方不写新开关时行为不变。
// `wait_exit_ms != 0` 走上面的 fail-closed 等待路径。
int forward_command(std::vector<std::wstring> const& args, std::wstring const& class_name,
                    unsigned long wait_exit_ms, bool allow_test_failpoints) {
    if (wait_exit_ms > 0) {
        return forward_quit_and_wait(args, class_name, wait_exit_ms, allow_test_failpoints);
    }

    ControlRequest request;
    request.op = ControlOp::Command;
    request.sender_pid = ::GetCurrentProcessId();
    request.args = args;

    ControlReply reply = ControlReply::BadRequest;
    std::string error;
    if (!control_send(class_name, request, kControlSendTimeoutMs, reply, error)) {
        console_write_stderr(L"deskfeed: 没有收到实例确认（" + wide_from_utf8(error) +
                             L"）；这不代表命令没有执行\n");
        return 5;
    }
    switch (reply) {
        case ControlReply::Accepted:
        case ControlReply::NotBound:
            return 0;
        case ControlReply::Rejected:
        case ControlReply::BadRequest:
            console_write_stderr(L"deskfeed: 运行中的实例拒绝了这条命令\n");
            return 6;
    }
    return 6;
}

int inspect_instance(std::wstring const& class_name, std::wstring const& scope) {
    unsigned long const self = ::GetCurrentProcessId();
    ControlRequest request;
    request.op = ControlOp::Inspect;
    request.sender_pid = self;

    ControlReply reply = ControlReply::BadRequest;
    std::string error;
    if (!control_send(class_name, request, kControlSendTimeoutMs, reply, error)) {
        console_write_stderr(L"deskfeed: 没有运行中的实例（" + wide_from_utf8(error) + L"）\n");
        return 5;
    }
    if (reply != ControlReply::Accepted) {
        console_write_stderr(L"deskfeed: 实例拒绝了查询\n");
        return 6;
    }

    std::wstring const path = deskfeed_inspect_path(scope, self);
    std::string bytes;
    bool exists = false;
    std::wstring read_error;
    if (!read_file_bytes(path, bytes, exists, read_error) || !exists) {
        console_write_stderr(L"deskfeed: 读不到查询结果 " + path + L"\n");
        return 7;
    }
    console_write_stdout(bytes);
    console_write_stdout("\n");
    delete_file(path);
    return 0;
}

}  // namespace

// 仅测试用：在隔离且无界面的实例上模拟一次菜单点击（经隐藏控制通道投递 ControlOp::MenuCommand）。
// 不是生产常规入口：必须同时给 --scope（非空）与 --headless/--mock；任一不满足按用法错误退出。
// 只转发（menu 根 id、item 叶子 id，command 传空串），主进程仍按当前菜单树独立校验。
// 退出码：0 已接受入队；2 用法错误；5 没有实例或 IPC 未确认；6 被拒绝（过期/置灰/分组/不存在/pending/断线）。
bool run_test_menu_click(std::vector<std::wstring> const& args, int& result) {
    bool present = false;
    std::wstring menu_id;
    std::wstring item_id;
    std::wstring scope;
    bool headless = false;
    for (std::size_t index = 0; index < args.size(); ++index) {
        std::wstring const& arg = args[index];
        if (arg == L"--menu-click") {
            if (index + 2 >= args.size()) {
                console_write_stderr(L"deskfeed: --menu-click 需要 <menu-id> <item-id>\n");
                result = 2;
                return true;
            }
            menu_id = args[++index];
            item_id = args[++index];
            present = true;
        } else if (arg == L"--scope" || arg == L"--test-instance") {
            if (index + 1 >= args.size()) {
                console_write_stderr(L"deskfeed: --scope 后面要跟实例名\n");
                result = 2;
                return true;
            }
            scope = args[++index];
        } else if (arg == L"--headless" || arg == L"--mock") {
            headless = true;
        } else if (arg == L"--state-dir") {
            if (index + 1 >= args.size()) {
                result = 2;
                return true;
            }
            ++index;
        } else {
            console_write_stderr(L"deskfeed: --menu-click 只接受 --scope/--headless/--state-dir：" + arg +
                                 L"\n");
            result = 2;
            return true;
        }
    }
    if (!present) {
        return false;
    }
    if (!headless || menu_id.empty() || item_id.empty()) {
        console_write_stderr(L"deskfeed: --menu-click 仅用于隔离无界面测试，必须带 --scope 与 --headless\n");
        result = 2;
        return true;
    }
    if (scope.empty()) {
        scope = instance_suffix();
    }
    std::wstring scope_error;
    if (!scope_validate(scope, scope_error)) {
        console_write_stderr(L"deskfeed: " + scope_error + L"\n");
        result = 2;
        return true;
    }
    std::wstring const class_name = scoped_name(kControlWindowClassBase, scope);
    ControlRequest request;
    request.op = ControlOp::MenuCommand;
    request.sender_pid = ::GetCurrentProcessId();
    request.args = {menu_id, item_id, L""};
    ControlReply reply = ControlReply::BadRequest;
    std::string error;
    if (!control_send(class_name, request, kControlSendTimeoutMs, reply, error)) {
        console_write_stderr(L"deskfeed: 没有运行中的实例或没有收到确认（" +
                             wide_from_utf8(error) + L"）\n");
        result = 5;
        return true;
    }
    if (reply == ControlReply::Accepted) {
        result = 0;
    } else {
        console_write_stderr(L"deskfeed: 菜单点击被拒绝\n");
        result = 6;
    }
    return true;
}

int master_main(std::vector<std::wstring> const& args) {
    int click_result = 0;
    if (run_test_menu_click(args, click_result)) {
        return click_result;
    }
    Command command;
    std::wstring parse_error;
    if (!command_parse(args, command, parse_error)) {
        console_write_stderr(L"deskfeed: " + parse_error + L"\n\n" +
                             wide_from_utf8(command_usage()));
        return 2;
    }
    if (command.kind == CommandKind::Help) {
        console_write_stdout(command_usage());
        return 0;
    }

    // 实例命名空间：显式 --scope 优先，其次环境变量；两者都要过白名单。
    std::wstring const scope = command.scope.empty() ? instance_suffix() : command.scope;
    std::wstring scope_error;
    if (!scope_validate(scope, scope_error)) {
        console_write_stderr(L"deskfeed: " + scope_error + L"\n");
        return 2;
    }

    std::wstring const class_name = default_class_name(scope);
    std::wstring const mutex_name = master_mutex_name(scope);

    // 任务栏负载运行在 explorer.exe（中完整性）里。主进程比它高时（例如宿主本身是管理员），
    // 负载发回的 WM_COPYDATA 会被 UIPI 拦成 ERROR_ACCESS_DENIED：刷新、开悬浮窗、屏幕配置与
    // 生产端菜单指令全部到不了这里。`--headless` / `--no-taskbar` 不碰任务栏，按原样运行；
    // **当前还没有实例在监听**时，才在拿互斥体**之前**用同一用户的中完整性令牌重启自己——先占住
    // 互斥体会让真正的子进程只看到"已有实例"并转发命令。已有实例时这条命令只是转发，完整性与
    // 谁在跑无关（高向中发消息本来就被允许）。
    //
    // 隔离实例（`--scope`）可以用 `DESKFEED_TEST_NO_DEELEVATE=1` 关掉重启：离线用例的宿主可能
    // 本身是管理员，而用例要拿子进程句柄等它退出；生产实例（scope 为空）不允许关。
    std::wstring startup_notice;
    if (command.kind == CommandKind::Start || command.kind == CommandKind::Apply) {
        bool const isolated_opt_out =
            !scope.empty() && read_test_environment(L"DESKFEED_TEST_NO_DEELEVATE") == L"1";
        unsigned integrity_rid = 0;
        if (!isolated_opt_out && !running_after_medium_relaunch() &&
            !control_window_exists(class_name) && current_integrity_rid(integrity_rid) &&
            command_needs_medium_integrity(command, integrity_rid)) {
            std::wstring relaunch_error;
            if (relaunch_at_medium_integrity(relaunch_error)) {
                return 0;
            }
            startup_notice = L"deskfeed: 以更高完整性运行，但没能降到中完整性（" +
                             relaunch_error + L"）；任务栏负载将无法回传菜单动作";
        }
    }

    UserSecurity security;
    if (!security.build()) {
        // 建不出只允许当前用户的安全描述符就退回系统默认；对象名仍带用户哈希。
        console_write_stderr(L"deskfeed: 警告：没能建立用户范围的安全描述符，改用系统默认\n");
    }

    InstanceMutex mutex;
    bool already_running = false;
    std::string mutex_error;
    if (!mutex.acquire(mutex_name, &security, already_running, mutex_error)) {
        console_write_stderr(L"deskfeed: " + wide_from_utf8(mutex_error) + L"\n");
        return 7;
    }

    switch (command.kind) {
        case CommandKind::QuitIfBound:
        case CommandKind::Quit:
            if (!already_running) {
                return 0;  // 条件退出没有实例：成功返回，不启动任何东西
            }
            {
                int const result = forward_command(args, class_name, command.wait_exit_ms,
                                                   !scope.empty());
                // 收尾窗口：主实例正在退出，控制窗口已经销毁、互斥体还没释放（收尾顺序就是
                // 先关窗口再退进程）。这时“没有可退的实例”与契约里的“没有实例”是同一件事，
                // 按成功返回，而不是把一个正在消失的实例报成失败。
                //
                // 判据必须**同时**满足：投递失败，且控制窗口确实已经不在了。窗口还在却超时，
                // 那是真的没应答——契约明确说这种情况是“不确定”，绝不能当成成功。
                //
                // 但调用方显式要求“等到实例真的退出”时不套用这条启发式：窗口不在不代表进程
                // 已经退出，等待超时就是“未确认退出”，必须如实返回 5，不能假报成功。
                if (command.wait_exit_ms == 0 && result != 0 && !control_window_exists(class_name)) {
                    log_line(L"quit: 控制窗口已经不在（实例正在收尾）；按没有实例处理");
                    return 0;
                }
                return result;
            }
        case CommandKind::Inspect:
            if (!already_running) {
                console_write_stderr(L"deskfeed: 没有运行中的实例\n");
                return 5;
            }
            return inspect_instance(class_name, scope);
        case CommandKind::Apply:
            if (already_running) {
                // 接管命令不带“等实例退出”的语义（命令行解析也不允许），永远走 ACK 语义。
                return forward_command(args, class_name, 0, !scope.empty());
            }
            break;
        case CommandKind::Start:
            if (already_running) {
                return 0;  // 无参数：不接管，也不改变地址与绑定
            }
            break;
        case CommandKind::Help:
            return 0;
    }

    Master master(command, scope, startup_notice);
    return master.run();
}

}  // namespace deskfeed
