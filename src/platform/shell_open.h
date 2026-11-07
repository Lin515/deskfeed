#pragma once

#include <windows.h>

#include <string>

// 用系统默认程序打开一个文件或目录，供「打开日志」使用。
//
// 直接调一次 ShellExecuteW 是不够的：文件的关联程序可能已经不存在（例如 `.log` 的
// UserChoice 指向一个被删掉的编辑器），此时 ShellExecute 返回 <= 32 的错误码，界面上
// 表现为“点了菜单没有反应”。日志是排障入口，所以这里逐级退让，最后至少把日志文件
// 所在的目录打开。
namespace deskfeed {

// ShellExecute 的替身点：返回值语义与 ShellExecute 相同（> 32 成功，<= 32 是 SE_ERR_*）。
// 离线用例用它记录调用顺序与参数，不去真的起程序。
using ShellExecuteOpen = INT_PTR (*)(std::wstring const& file, std::wstring const& parameters);

// 默认实现：ShellExecuteW(nullptr, L"open", file, parameters, nullptr, SW_SHOWNORMAL)。
INT_PTR shell_execute_open(std::wstring const& file, std::wstring const& parameters);

struct ShellOpenOutcome {
    enum class Step {
        none,        // 文件与所在目录都没打开
        default_app, // 系统默认程序
        notepad,     // 默认程序的关联不可用，退回系统记事本
        directory,   // 日志文件还不存在，或前两步都失败，退回打开所在目录
    };

    struct Attempt {
        bool attempted = false;
        INT_PTR result = 0;
    };

    Step step = Step::none;
    bool file_existed = false;
    Attempt default_attempt;
    Attempt notepad_attempt;
    Attempt directory_attempt;
};

// 依次尝试：系统默认程序（文件存在时）→ 系统记事本（文件存在时）→ 所在目录。
// 每一步的原始返回值都留在 outcome 里，由调用方决定怎么记日志；这里不写日志。
ShellOpenOutcome open_log_with_fallback(std::wstring const& log_path,
                                        ShellExecuteOpen execute = shell_execute_open);

}  // namespace deskfeed
