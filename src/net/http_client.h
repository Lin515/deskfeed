#pragma once

#include "core/snapshot.h"  // kMaxBodyBytes：正文上限只有一处定义

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

// 唯一的外部网络入口：快照取数只发 GET、只接纳 200；菜单流只发 GET、只接纳 200 的 SSE；
// 指令回传只发 POST，不跟重定向；HTTP 层报告 2xx，主进程仅按 202 认定已受理。
//
// 规则（见 docs/protocol.md 的“HTTP 规则与调度”与“指令回传”，以及 docs/http.md 的实现说明）：
//   * 一个墙钟预算管住整次快照取数，含重定向与正文读取；SSE 则按 45 秒无任何字节计空闲；
//     慢速滴流不会无限拖住线程；这一层用异步 WinHTTP + 自己的截止等待实现真正的取消（见 .cpp 顶部说明）；
//   * 200 之外都不算快照：204 / 304 不能代替一次清空；清空必须以 200 + items: [] 表达；
//   * 重定向自己跟（最多 5 跳），禁止 HTTPS 降级到 HTTP，且不改写保存的配置地址；
//   * 正文上限 1 MiB，边读边判，不等读完再拒绝；
//   * 不使用系统代理（回环地址走代理没有意义，且无网络时自动代理探测会白等）。
namespace deskfeed {

inline constexpr int kMaxRedirects = 5;

enum class HttpFailure {
    None,
    InvalidUrl,  // 地址本身不合法或协议不对
    Connect,     // 连不上、名字解析不了、连接中断、TLS 握手失败
    Timeout,     // 超过墙钟预算，或 SSE 空闲超时
    Send,        // 请求发不出去
    Receive,     // 收响应出错
    Redirect,    // 重定向超次数或试图降级
    Status,      // 快照/SSE 非 200，或 POST 非 2xx
    TooLarge,    // 正文或 SSE 单事件 data 超过 1 MiB
    Empty,       // 正文是空的
    Aborted,     // 主进程要求停手（收尾中）
    Internal,    // 这一层自身出了异常（只用于线程回调入口的兜底）
};

char const* http_failure_name(HttpFailure failure);

struct HttpLimits {
    std::size_t max_body_bytes = kMaxBodyBytes;
    int max_redirects = kMaxRedirects;
    long long timeout_ms = 8000;  // 整次取数的墙钟预算
};

struct HttpResult {
    bool ok = false;
    long status = 0;  // 最终响应的状态码；没到响应阶段时为 0
    std::string body;
    HttpFailure failure = HttpFailure::None;
    std::string error;  // 面向排障的一句话（UTF-8）
};

// 同步取数（内部是异步 WinHTTP 状态机）。调用方负责把它放在独立的工作线程上。
// 返回时保证已经在墙钟预算附近结束：到点或被 abort 取消时，函数关掉在途的请求句柄
// （异步操作未完成时关闭相关句柄是文档化的取消方式），不会把线程留在网络等待里。
// abort 非空时大约每 50 ms 检查一次，换源/退出的取消足够及时。
HttpResult http_get(std::wstring const& url, HttpLimits const& limits,
                    std::atomic<bool> const* abort = nullptr);

// 指令回传（docs/protocol.md 的“指令回传”）：把菜单指令原样 POST 到**菜单地址**（不是快照地址），
// `Content-Type: application/json`。与取数共用同一套异步状态机与墙钟预算，但语义有意不同：
//   * 2xx 表示 HTTP 请求成功；主进程还要检查 status == 202，执行结果只认 SSE 回执；
//   * **不跟随任何 3xx**：307/308 会把指令原样转发到别的主机，指令只能回到保存的菜单地址；
//   * 响应正文读掉丢弃并封顶 4 KiB，只为了让连接正常收尾；
//   * 失败不重试、不排队——是否重发由调用方决定，这一层只报告一次结果。
HttpResult http_post(std::wstring const& url, std::string const& body, HttpLimits const& limits,
                     std::atomic<bool> const* abort = nullptr);

// 菜单 SSE 流（阻塞单次连接）：对原样的菜单地址发 GET（带标准 Accept: text/event-stream），
// 不跟随任何 3xx，只接受 HTTP 200 且 Content-Type 为 text/event-stream（若带 charset 必须是
// UTF-8）。每个完整的 data 事件调用一次 on_data；事件之间以空行分隔，支持 CRLF/LF/CR，
// `:` 注释心跳与 event/id/retry 字段被忽略，多行 data 按 SSE 标准用 '\n' 拼接。on_data 收到
// 的正文已经过 UTF-8 校验，是完整事件的数据（可能为空），只在回调期间有效；返回 false 表示
// 立即停止读取。
//
// 语义：
//   * 空闲超过 45 秒（期间没有收到任何字节，包括注释心跳）返回 Timeout；没有 8 秒全局预算；
//   * 单个事件的 data 累计上限 1 MiB，超限返回 TooLarge；非法 UTF-8、非 text/event-stream
//     或流在事件/行中途断开返回 Receive；其他非 200 返回 Status；
//   * on_data 返回 false 时正常停止并返回 ok=true / failure=None / status=200；
//   * 服务端正常关闭且没有未完成的事件时返回 ok=true / failure=None / status=200；
//   * abort 约每 50 ms 检查一次，取消返回 Aborted；取消/停止都会关闭在途请求句柄。
HttpResult http_sse(std::wstring const& url,
                    std::function<bool(std::string_view)> const& on_data,
                    std::atomic<bool> const* abort = nullptr);

}  // namespace deskfeed
