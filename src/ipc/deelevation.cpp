#include "ipc/deelevation.h"

#include "platform/win32_util.h"

#include <windows.h>

#include <vector>

namespace deskfeed {
namespace {

constexpr wchar_t kMediumRelaunchMarker[] = L"DESKFEED_MEDIUM_RELAUNCH";

// 只读令牌的完整性 RID；取不到时返回 false。
bool token_integrity_rid(HANDLE token, unsigned& rid) {
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &needed);
    if (needed == 0) {
        return false;
    }
    std::vector<unsigned char> buffer(needed);
    if (!::GetTokenInformation(token, TokenIntegrityLevel, buffer.data(), needed, &needed)) {
        return false;
    }
    auto const* label = reinterpret_cast<TOKEN_MANDATORY_LABEL const*>(buffer.data());
    if (label->Label.Sid == nullptr) {
        return false;
    }
    DWORD const sub_authority_count = *::GetSidSubAuthorityCount(label->Label.Sid);
    if (sub_authority_count == 0) {
        return false;
    }
    rid = *::GetSidSubAuthority(label->Label.Sid, sub_authority_count - 1);
    return true;
}

}  // namespace

bool command_interacts_with_taskbar(Command const& command) {
    if (command.kind != CommandKind::Start && command.kind != CommandKind::Apply) {
        return false;
    }
    // --headless 既不开悬浮窗也不碰任务栏；--no-taskbar（含 --no-inject）不注入 explorer。
    return !command.headless && !command.no_taskbar;
}

bool command_needs_medium_integrity(Command const& command, unsigned integrity_rid) {
    return command_interacts_with_taskbar(command) && integrity_rid > kMediumIntegrityRid;
}

bool current_integrity_rid(unsigned& rid) {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    bool const ok = token_integrity_rid(token, rid);
    ::CloseHandle(token);
    return ok;
}

bool running_after_medium_relaunch() {
    return ::GetEnvironmentVariableW(kMediumRelaunchMarker, nullptr, 0) != 0;
}

bool relaunch_at_medium_integrity(std::wstring& error) {
    HANDLE process_token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_ALL_ACCESS, &process_token)) {
        error = L"OpenProcessToken 失败：" + last_error_text();
        return false;
    }

    HANDLE primary = nullptr;
    if (!::DuplicateTokenEx(process_token, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation,
                            TokenPrimary, &primary)) {
        error = L"DuplicateTokenEx 失败：" + last_error_text();
        ::CloseHandle(process_token);
        return false;
    }
    ::CloseHandle(process_token);

    SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
    PSID medium_sid = nullptr;
    if (!::AllocateAndInitializeSid(&authority, 1, SECURITY_MANDATORY_MEDIUM_RID, 0, 0, 0, 0, 0, 0,
                                    0, &medium_sid)) {
        error = L"AllocateAndInitializeSid 失败：" + last_error_text();
        ::CloseHandle(primary);
        return false;
    }
    TOKEN_MANDATORY_LABEL label{};
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    label.Label.Sid = medium_sid;
    bool const lowered =
        ::SetTokenInformation(primary, TokenIntegrityLevel, &label, sizeof(label)) != FALSE;
    DWORD const lower_error = ::GetLastError();
    ::FreeSid(medium_sid);
    if (!lowered) {
        error = L"SetTokenInformation(TokenIntegrityLevel) 失败：" + last_error_text(lower_error);
        ::CloseHandle(primary);
        return false;
    }

    // 防重启环：只信"改完之后令牌确实是中完整性"这一条。查不到或不是中完整性都不再拉起。
    unsigned rid = 0;
    bool const readable = token_integrity_rid(primary, rid);
    if (!readable || rid != kMediumIntegrityRid) {
        error = L"令牌没有降到中完整性（完整性 RID " +
                std::to_wstring(readable ? rid : 0u) + L"）";
        ::CloseHandle(primary);
        return false;
    }

    // 子进程继承这个标记：即使令牌权限没有按预期生效，它也不会再发起一次重启。
    if (!::SetEnvironmentVariableW(kMediumRelaunchMarker, L"1")) {
        error = L"设置降权标记失败：" + last_error_text();
        ::CloseHandle(primary);
        return false;
    }
    // 启动器自己还在用这个环境：后续任何一步失败都要把标记撤掉，否则"以中完整性运行"的日志会
    // 在一条根本没降权的进程上说谎，也会让本进程的后续判断误以为已经降过。
    auto const fail_after_marker = [&primary, &error](std::wstring const& message) {
        ::SetEnvironmentVariableW(kMediumRelaunchMarker, nullptr);
        error = message;
        ::CloseHandle(primary);
        return false;
    };

    std::wstring const exe = module_file_path(nullptr);
    if (exe.empty()) {
        return fail_after_marker(L"取不到当前可执行文件路径");
    }
    // 原样转发命令行（含程序名与所有开关）；CreateProcessWithTokenW 会就地改写这块缓冲区。
    std::wstring const original = ::GetCommandLineW();
    std::vector<wchar_t> command_line(original.begin(), original.end());
    command_line.push_back(L'\0');

    STARTUPINFO startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    // 必须显式传环境块：`CreateProcessWithTokenW` 在 lpEnvironment 为空时按**配置文件**重建
    // 环境，调用方进程里的 `DESKFEED_SCOPE`、代理变量之类会丢；这里把当前进程的环境原样交过去
    // （降权标记也已经在里面）。
    LPWCH environment = ::GetEnvironmentStringsW();
    if (environment == nullptr) {
        return fail_after_marker(L"读取当前环境块失败：" + last_error_text());
    }
    bool const created =
        ::CreateProcessWithTokenW(primary, 0, exe.c_str(), command_line.data(),
                                  CREATE_UNICODE_ENVIRONMENT, environment, nullptr, &startup,
                                  &child) != FALSE;
    DWORD const create_error = ::GetLastError();
    ::FreeEnvironmentStringsW(environment);
    if (!created) {
        return fail_after_marker(L"CreateProcessWithTokenW 失败：" +
                                 last_error_text(create_error));
    }
    // 子进程自己跑；启动器只负责把命令交出去，随后以 0 退出（与"已有实例时转发"的退出码一致）。
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
    ::CloseHandle(primary);
    return true;
}

}  // namespace deskfeed
