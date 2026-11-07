#pragma once

#include <string>

#include "ipc/command.h"

// 启动完整性：任务栏负载运行在 explorer.exe 里（中完整性），主进程要与它同在中完整性，
// 负载发回的 `WM_COPYDATA` 才不会被 UIPI 拦成 `ERROR_ACCESS_DENIED`。
//
// 主进程可能被更高完整性的父进程拉起（例如从管理员终端启动的宿主）。这种情况下 `master_main`
// 在拿单实例互斥体之前用同一用户的中完整性令牌重启自己，然后以 0 退出；真正跑起来的是中完整性
// 子进程。这不是权限绕过：令牌仍是同一个用户、同一会话，只是把完整性降到与交互桌面一致。
namespace deskfeed {

// S-1-16-<rid>：中完整性。低完整性 0x1000、高完整性 0x3000、系统 0x4000。
inline constexpr unsigned kMediumIntegrityRid = 0x2000;

// 这次启动是否真的会碰任务栏（只有 `Start` / `Apply` 且没有 `--headless` / `--no-taskbar`
// 才会）。不碰任务栏的运行不需要为中完整性重启：负载根本不会被注入。
bool command_interacts_with_taskbar(Command const& command);

// 结合当前完整性判定是否需要重启到中完整性。高于中完整性（高 / 系统）才需要；中、低都不动。
// 只看命令行语义与完整性值，不碰进程与令牌，便于离线核对。
bool command_needs_medium_integrity(Command const& command, unsigned integrity_rid);

// 当前进程的完整性 RID。取不到令牌信息时返回 false（调用方按"未知"处理，不重启）。
bool current_integrity_rid(unsigned& rid);

// 以同一用户的中完整性令牌重新执行**当前命令行**（原样参数），成功后调用方应立即以 0 退出。
// 失败时 error 说明原因，调用方继续以当前完整性运行（任务栏动作会不可用）。
//
// 子进程继承一个环境标记（见下），避免"令牌没有真的降下来时反复重启"。
bool relaunch_at_medium_integrity(std::wstring& error);

// 本次运行是否由 `relaunch_at_medium_integrity` 产生（环境标记）。只用于日志与防重启环。
bool running_after_medium_relaunch();

}  // namespace deskfeed
