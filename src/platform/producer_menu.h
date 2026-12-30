#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "core/snapshot.h"

namespace deskfeed {

// 悬浮窗、通知区域与任务栏共用的生产端菜单；HMENU 由调用方拥有，只能在菜单所属线程操作。
class ProducerMenu {
public:
    using Activate = void (*)(void*, std::wstring const&, std::wstring const&,
                              std::wstring const&);

    void append(HMENU parent, std::vector<Menu> const& menus, UINT first_command);
    void refresh(std::vector<Menu> const& menus);
    void activate(UINT command, Activate callback, void* context) const;
    UINT track(HMENU menu, UINT flags, POINT position, HWND owner, Activate callback, void* context);

    // 启用了保持打开的 TrackPopupMenu 才会用这条通知来记当前高亮的叶子。
    static void on_select(HWND owner, WPARAM selection, LPARAM menu);

private:
    struct Entry {
        std::string menu_id;
        std::string node_id;
        std::string label;
        std::string command;
        HMENU parent = nullptr;
        UINT position = 0;
        bool checked = false;
        bool enabled = false;
        bool keep_open = false;
    };

    struct Tracking;
    static thread_local Tracking* active_;
    static LRESULT CALLBACK filter(int code, WPARAM param, LPARAM message);
    Entry const* entry_for(UINT command) const;
    void append_nodes(HMENU parent, std::vector<MenuNode> const& nodes, std::string const& root,
                      bool parent_enabled);

    std::vector<Entry> entries_;
    UINT first_command_ = 0;
};

}  // namespace deskfeed
