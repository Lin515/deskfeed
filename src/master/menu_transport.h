#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/snapshot.h"
#include "net/http_client.h"

// 菜单源的传输层：SSE 连接线程、指令 POST 线程与它们到主进程的有界队列。
// 状态机、pending、菜单树与显示合成都在主进程线程上（见 master.cpp）。
namespace deskfeed {

// 主进程窗口消息：只叫醒，不带指针；事件与结果都在下面的队列里。
inline constexpr UINT kMsgMenuEvent = WM_APP + 6;
inline constexpr UINT kMsgMenuPostDone = WM_APP + 11;

struct MenuWorkerControl {
    std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
    bool resync = false;
    std::atomic<bool> abort{false};

    void request_resync();
    void request_stop();
    bool begin_attempt();
    bool stopped();
    bool end_attempt();
    bool wait_backoff_ms(long long ms, bool& wake_resync);
};

struct MenuIncoming {
    enum class Kind { Connecting, Snapshot, Result, Disconnected };
    Kind kind = Kind::Connecting;
    std::uint64_t generation = 0;
    MenuEvent event;
    std::string detail;
};

// 线程 → 主进程的有界队列：一条不带指针的唤醒消息 + 共享所有权的队列，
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
    // 连接状态（Connecting / Disconnected）不能因为队列满而丢失：队满时丢最旧的事件，
    // 保证断线/重建代次一定能送达主进程，避免残留旧连接身份与 pending。
    bool push_replacing_oldest(std::unique_ptr<T> item) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!accepting_) {
            return false;
        }
        if (items_.size() >= capacity_ && capacity_ > 0) {
            items_.erase(items_.begin());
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

// 阻塞单次连接；每条完整 data JSON 经 menu_event_validate 校验后入队。
// 首条事件必须是 menu.snapshot，否则立即断开并重连。
DWORD WINAPI menu_worker_entry(void* parameter);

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

DWORD WINAPI menu_post_thread_entry(void* parameter);

// 指令回传的请求体：
//   {"version":1,"streamId":"...","requestId":"...","menu":"...","item":"...","command":"..."}
std::string menu_command_body(std::string const& stream_id, std::string const& request_id,
                              std::string const& menu_id, std::string const& item_id,
                              std::string const& command);

}  // namespace deskfeed
