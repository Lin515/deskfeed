#include "platform/shell_open.h"

#include <shellapi.h>

namespace deskfeed {
namespace {

bool path_exists(std::wstring const& path) {
    return ::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring parent_directory(std::wstring const& path) {
    std::wstring::size_type const slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return std::wstring();
    }
    if (slash == 0) {
        return path.substr(0, 1);  // 盘符根（"C:\x"）
    }
    return path.substr(0, slash);
}

// 系统目录下的 notepad.exe：不依赖文件关联，也不受 PATH 影响。
std::wstring notepad_path() {
    wchar_t buffer[MAX_PATH]{};
    UINT const length = ::GetSystemDirectoryW(buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return std::wstring();
    }
    return std::wstring(buffer, length) + L"\\notepad.exe";
}

}  // namespace

INT_PTR shell_execute_open(std::wstring const& file, std::wstring const& parameters) {
    HINSTANCE const opened =
        ::ShellExecuteW(nullptr, L"open", file.c_str(),
                        parameters.empty() ? nullptr : parameters.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(opened);
}

ShellOpenOutcome open_log_with_fallback(std::wstring const& log_path, ShellExecuteOpen execute) {
    ShellOpenOutcome outcome;
    if (execute == nullptr) {
        execute = shell_execute_open;
    }
    outcome.file_existed = path_exists(log_path);

    if (outcome.file_existed) {
        outcome.default_attempt.attempted = true;
        outcome.default_attempt.result = execute(log_path, std::wstring());
        if (outcome.default_attempt.result > 32) {
            outcome.step = ShellOpenOutcome::Step::default_app;
            return outcome;
        }

        std::wstring const notepad = notepad_path();
        if (!notepad.empty()) {
            outcome.notepad_attempt.attempted = true;
            outcome.notepad_attempt.result = execute(notepad, L"\"" + log_path + L"\"");
            if (outcome.notepad_attempt.result > 32) {
                outcome.step = ShellOpenOutcome::Step::notepad;
                return outcome;
            }
        }
    }

    std::wstring const directory = parent_directory(log_path);
    if (!directory.empty()) {
        outcome.directory_attempt.attempted = true;
        outcome.directory_attempt.result = execute(directory, std::wstring());
        if (outcome.directory_attempt.result > 32) {
            outcome.step = ShellOpenOutcome::Step::directory;
        }
    }
    return outcome;
}

}  // namespace deskfeed
