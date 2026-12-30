#include "platform/producer_menu.h"

#include <cwchar>

#include "core/utf8.h"
#include "platform/log.h"

namespace deskfeed {
namespace {

std::wstring menu_text(std::string const& utf8) {
    // Win32 把 & 当助记符前缀，生产端文本没有助记符。
    std::wstring const text = wide_from_utf8(utf8);
    std::wstring escaped;
    escaped.reserve(text.size());
    for (wchar_t const character : text) {
        if (character == L'&') {
            escaped += L'&';
        }
        escaped += character;
    }
    return escaped;
}

MenuNode const* find_leaf(std::vector<MenuNode> const& nodes, std::string const& id,
                          bool& enabled, bool parent_enabled = true) {
    for (MenuNode const& node : nodes) {
        bool const reachable = parent_enabled && node.enabled;
        if (!node.children.empty()) {
            if (auto const* found = find_leaf(node.children, id, enabled, reachable)) {
                return found;
            }
        } else if (node.id == id) {
            enabled = reachable;
            return &node;
        }
    }
    return nullptr;
}

BOOL CALLBACK redraw_popup(HWND window, LPARAM) {
    wchar_t name[16]{};
    if (::IsWindowVisible(window) && ::GetClassNameW(window, name, 16) != 0 &&
        std::wcscmp(name, L"#32768") == 0) {
        ::InvalidateRect(window, nullptr, FALSE);
    }
    return TRUE;
}

}  // namespace

struct ProducerMenu::Tracking {
    ProducerMenu& menu;
    HWND owner;
    Activate callback;
    void* context;
    UINT selected = 0;
};

thread_local ProducerMenu::Tracking* ProducerMenu::active_ = nullptr;

void ProducerMenu::append(HMENU parent, std::vector<Menu> const& menus, UINT first_command) {
    entries_.clear();
    first_command_ = first_command;
    for (Menu const& menu : menus) {
        std::wstring const label = menu_text(menu.label);
        HMENU const popup = ::CreatePopupMenu();
        if (popup == nullptr) {
            continue;
        }
        if (::AppendMenuW(parent, MF_POPUP, reinterpret_cast<UINT_PTR>(popup), label.c_str())) {
            append_nodes(popup, menu.children, menu.id, true);
        } else {
            ::DestroyMenu(popup);
        }
    }
}

void ProducerMenu::append_nodes(HMENU parent, std::vector<MenuNode> const& nodes,
                                std::string const& root, bool parent_enabled) {
    for (MenuNode const& node : nodes) {
        std::wstring const label = menu_text(node.label);
        bool const enabled = parent_enabled && node.enabled;
        UINT const state = enabled ? 0u : MF_GRAYED;
        if (!node.children.empty()) {
            HMENU const popup = ::CreatePopupMenu();
            if (popup == nullptr) {
                continue;
            }
            if (::AppendMenuW(parent, MF_POPUP | state, reinterpret_cast<UINT_PTR>(popup),
                              label.c_str())) {
                append_nodes(popup, node.children, root, enabled);
            } else {
                ::DestroyMenu(popup);
            }
        } else {
            int const position = ::GetMenuItemCount(parent);
            UINT const id = first_command_ + static_cast<UINT>(entries_.size());
            UINT const flags = MF_STRING | state | (node.checked ? MF_CHECKED : 0u);
            if (position >= 0 && ::AppendMenuW(parent, flags, id, label.c_str())) {
                entries_.push_back({root, node.id, node.label, node.command, parent,
                                    static_cast<UINT>(position), node.checked, enabled,
                                    node.keep_open});
            }
        }
    }
}

void ProducerMenu::refresh(std::vector<Menu> const& menus) {
    // 不重建展开中的菜单：固定位置、标题和分支，只更新现有叶子的状态与命令。
    if (active_ == nullptr || &active_->menu != this) {
        return;
    }
    bool redraw = false;
    for (Entry& entry : entries_) {
        MenuNode const* leaf = nullptr;
        bool reachable = false;
        for (Menu const& menu : menus) {
            if (menu.id == entry.menu_id) {
                leaf = find_leaf(menu.children, entry.node_id, reachable);
                break;
            }
        }
        // 标签变了就等重新弹出再用新标签与命令，不能让用户对着旧标题点到新的含义。
        bool const current = leaf != nullptr && leaf->label == entry.label;
        bool const enabled = current && reachable;
        bool const checked = current && leaf->checked;
        if (current && entry.command != leaf->command) {
            entry.command = leaf->command;
        }
        entry.keep_open = current && leaf->keep_open;
        if (entry.checked != checked) {
            ::CheckMenuItem(entry.parent, entry.position,
                            MF_BYPOSITION | (checked ? MF_CHECKED : MF_UNCHECKED));
            entry.checked = checked;
            redraw = true;
        }
        if (entry.enabled != enabled) {
            ::EnableMenuItem(entry.parent, entry.position,
                             MF_BYPOSITION | (enabled ? MF_ENABLED : MF_GRAYED));
            entry.enabled = enabled;
            redraw = true;
        }
    }
    if (redraw) {
        // 只使本菜单线程的弹出窗重画，不找/碰其他线程的窗口。
        ::EnumThreadWindows(::GetCurrentThreadId(), &redraw_popup, 0);
    }
}

ProducerMenu::Entry const* ProducerMenu::entry_for(UINT command) const {
    if (command < first_command_ || command - first_command_ >= entries_.size()) {
        return nullptr;
    }
    return &entries_[command - first_command_];
}

void ProducerMenu::activate(UINT command, Activate callback, void* context) const {
    if (Entry const* entry = entry_for(command); entry != nullptr && entry->enabled) {
        callback(context, wide_from_utf8(entry->menu_id), wide_from_utf8(entry->node_id),
                 wide_from_utf8(entry->command));
    }
}

void ProducerMenu::on_select(HWND owner, WPARAM selection, LPARAM menu) {
    if (active_ == nullptr || active_->owner != owner) {
        return;
    }
    UINT const id = LOWORD(selection);
    auto const* entry = active_->menu.entry_for(id);
    bool const leaf = (HIWORD(selection) & (MF_POPUP | MF_SEPARATOR)) == 0 && entry != nullptr &&
                      entry->parent == reinterpret_cast<HMENU>(menu);
    active_->selected = leaf ? id : 0;
}

LRESULT CALLBACK ProducerMenu::filter(int code, WPARAM param, LPARAM message) {
    if (code == MSGF_MENU && active_ != nullptr && active_->selected != 0) {
        Tracking& tracking = *active_;
        auto const& msg = *reinterpret_cast<MSG const*>(message);
        Entry const* entry = tracking.menu.entry_for(tracking.selected);
        if (entry != nullptr && entry->enabled && entry->keep_open) {
            bool const enter = msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN;
            bool const release = msg.message == WM_LBUTTONUP || msg.message == WM_RBUTTONUP;
            RECT rect{};
            // 鼠标松开必须还在同一项上；拖出菜单和系统的其它关闭手势照常处理。
            bool const clicked = release &&
                ::GetMenuItemRect(nullptr, entry->parent, entry->position, &rect) &&
                ::PtInRect(&rect, msg.pt);
            if (enter || clicked) {
                try {
                    // 长按 Enter 也只提交一次。菜单只消费命中的激活动作，不替生产端改勾。
                    if (!enter || (msg.lParam & (1L << 30)) == 0) {
                        tracking.menu.activate(tracking.selected, tracking.callback, tracking.context);
                    }
                } catch (...) {
                    // 不让 C++ 异常越过系统回调；也不让系统再发一遍这次点击。
                }
                return 1;
            }
        }
    }
    return ::CallNextHookEx(nullptr, code, param, message);
}

UINT ProducerMenu::track(HMENU menu, UINT flags, POINT position, HWND owner, Activate callback,
                         void* context) {
    HHOOK hook = nullptr;
    Tracking tracking{*this, owner, callback, context};
    if (active_ == nullptr) {
        for (Entry const& entry : entries_) {
            if (entry.keep_open) {
                hook = ::SetWindowsHookExW(WH_MSGFILTER, &filter, nullptr, ::GetCurrentThreadId());
                if (hook != nullptr) {
                    active_ = &tracking;
                    flags &= ~TPM_NONOTIFY;
                } else {
                    log_format(L"menu: cannot install keep-open filter (error %lu)", ::GetLastError());
                }
                break;
            }
        }
    }
    UINT const result = ::TrackPopupMenu(menu, flags, position.x, position.y, 0, owner, nullptr);
    if (hook != nullptr) {
        active_ = nullptr;
        ::UnhookWindowsHookEx(hook);
    }
    return result;
}

}  // namespace deskfeed
