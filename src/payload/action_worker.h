#pragma once

#include "payload/payload_flavor.h"

#include <string>
#include <vector>

// 任务栏那块上的交互（双击、右键菜单项）的**动作工作线程**。
//
// 为什么要有它：任务栏线程上不能阻塞。一次 `SendMessageTimeout` 最长等 1.5 秒，放在 UI 线程上
// 就是把任务栏冻住。所以交互处理器只做一件不阻塞的事——置一个合并标志、唤醒这个常驻工作线程，
// 真正的发送在它上面跑。
//
// 生命周期同样受 G2 的收尾门禁约束：**只有线程句柄真的触发（线程已终止）才允许报告"可以卸载"**。
// `running=false` 但仍在模块里返回的线程一律算"未退休"，模块必须保留。
namespace deskfeed::payload {

bool action_worker_start(std::wstring const& scope, std::wstring& error);

// 合并：已经有同类待发请求时不再排第二个（连点两次双击只发一次取数请求）。
void action_worker_post_refresh();
void action_worker_post_show_widget();
// 合并到“最新一份完整启用集合”：托盘菜单一次只切一块，随后到达的集合覆盖尚未发出的那一份。
void action_worker_post_screens(std::vector<std::wstring> screens);
// 生产端菜单的一次点击：进入按点击顺序发送的有界初始交接队列（容量 8；满了丢最旧并记日志），
// 每次独立点击都会被保留直到溢出。发送失败不重试、不放回队列。
// 负载只把三样东西转交主进程，不解释语义、不改写指令、不碰网络。
void action_worker_post_menu_command(std::wstring menu_id, std::wstring node_id,
                                     std::wstring command);

// 收尾。返回 true 表示工作线程已经终止（模块可以卸载）；false 表示有界时间内没退出，
// 调用方必须保留模块、不得报告可卸载。置位退出标志后工作线程在待发条目之间检查它，
// 只等当前已经在途的那一次发送，不会逐个等完队列里剩余的发送超时。
bool action_worker_stop(unsigned timeout_ms);

bool action_worker_running();

#ifdef DESKFEED_PAYLOAD_PROBE_BUILD
// **测试专用**（只在自测构建里编译：测试 DLL 与原生用例目标有它，生产 `deskfeed-payload.dll`
// 里没有这个符号）：让工作线程每一轮真正醒来之后先停住若干毫秒，用来确定性地制造"stop 在期限内
// 等不到线程句柄"。线程是真的没退出，重试路径随后必须能真的把它等回来。
void action_worker_probe_set_test_sleep_ms(unsigned ms);
#endif

}  // namespace deskfeed::payload
