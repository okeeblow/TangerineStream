#include "source_selection.hpp"
#include "library_sources.hpp"
#include "studio/api.h"
#include "bfc/rootwnd.h"
#include "common/script/guiobject.h"

#include <algorithm>
#include <map>
#include <commctrl.h>
#include <windowsx.h>

namespace tangerine::winamp3 {
namespace {
class TreeItem;

// Both players export the SDK's x86 TreeWnd methods from common.dll. The
// query directory exposes the sources, but only TreeWnd owns their selection.
template<class Result, class... Args>
using TreeMethod = Result (__thiscall *)(Args...);

struct TreeMethods {
    HMODULE module = GetModuleHandleW(L"common.dll");
    template<class Method> Method get(const char* name) const {
        return module ? reinterpret_cast<Method>(GetProcAddress(module, name)) : nullptr;
    }
    TreeMethod<TreeItem*, RootWnd*, int> item = get<decltype(item)>("?enumAllItems@TreeWnd@@QAEPAVTreeItem@@H@Z");
    TreeMethod<const char*, TreeItem*> label = get<decltype(label)>("?getLabel@TreeItem@@UAEPBDXZ");
    TreeMethod<int, TreeItem*> selected = get<decltype(selected)>("?isSelected@TreeItem@@QAEHXZ");
    TreeMethod<void, TreeItem*, int, int, int> mark = get<decltype(mark)>("?setSelected@TreeItem@@AAEXHHH@Z");
    TreeMethod<void, RootWnd*, TreeItem*> select = get<decltype(select)>("?selectItem@TreeWnd@@QAEXPAVTreeItem@@@Z");
    TreeMethod<TreeItem*, RootWnd*, int, int> hit = get<decltype(hit)>("?hitTest@TreeWnd@@QAEPAVTreeItem@@HH@Z");
    TreeMethod<void, TreeItem*> reveal = get<decltype(reveal)>("?ensureVisible@TreeItem@@QAEXXZ");
    bool available() const { return item && label && selected && mark && select && hit && reveal; }
};

const TreeMethods& methods() { static const TreeMethods tree; return tree; }

struct SourcePane {
    RootWnd* tree = nullptr;
    GuiObject* filter = nullptr;

    static SourcePane fromTree(RootWnd* tree) {
        auto* gui = tree ? tree->getGuiObject() : nullptr;
        const char* dir = gui ? gui->guiobject_getXmlParam("dir") : nullptr;
        if (!dir || _stricmp(dir, "querydir")) return {};
        const char* target = gui->guiobject_getXmlParam("target");
        return {tree, target ? gui->guiobject_findObject(target) : nullptr};
    }
    static SourcePane findInGroup(RootWnd* group) {
        if (auto pane = fromTree(group); pane.filter) return pane;
        for (int i = 0; i < group->getNumRootWndChildren(); ++i) {
            if (auto* child = group->enumRootWndChildren(i))
                if (auto pane = findInGroup(child); pane.filter) return pane;
        }
        return {};
    }
    static SourcePane find(RootWnd* library) {
        if (!library) return {};
        if (auto pane = fromTree(library->findWindow("list1")); pane.filter) return pane;
        return findInGroup(library);
    }

    std::vector<TreeItem*> rows() const {
        std::vector<TreeItem*> all;
        for (int i = 0; auto* row = methods().item(tree, i); ++i) all.push_back(row);
        return all;
    }
    void setQuery(const std::string& query) const {
        filter->guiobject_setXmlParam("order", "-1");
        filter->guiobject_setXmlParam("auto", "0");
        filter->guiobject_setXmlParam("query", query.c_str());
    }
    void clear(const std::vector<TreeItem*>& rows) const {
        for (auto* row : rows)
            if (methods().selected(row)) methods().mark(row, FALSE, FALSE, FALSE);
    }
};

struct ServerRow {
    TreeItem* item;
    std::string query;
};

class SourceSelection {
public:
    bool selectAll(ComponentAPI* host, RootWnd* library, const std::vector<SourceQuery>& sources) {
        auto pane = SourcePane::find(library);
        if (!pane.filter || !methods().available() || sources.empty()) return false;
        const auto rows = pane.rows();
        std::map<std::string, int> counts;
        for (auto* row : rows) if (const char* label = methods().label(row)) ++counts[label];
        std::vector<ServerRow> found;
        for (auto* row : rows) {
            const char* label = methods().label(row);
            if (!label) continue;
            auto source = std::find_if(sources.begin(), sources.end(), [label](const auto& s) { return s.label == label; });
            if (source == sources.end()) continue;
            if (counts[label] > 1) {
                // A saved query or another server may have the same display name.
                pane.setQuery("");
                methods().mark(row, FALSE, FALSE, FALSE);
                methods().select(pane.tree, row);
                const char* query = pane.filter->guiobject_getXmlParam("query");
                source = std::find_if(sources.begin(), sources.end(), [query, label](const auto& s) {
                    return query && s.label == label && s.query == query;
                });
                if (source == sources.end()) continue;
            }
            found.push_back({row, source->query});
        }
        if (found.size() != sources.size()) return false;
        HWND owner = pane.tree->gethWnd();
        if (owner != owner_) {
            disconnect();
            if (!owner || !SetWindowSubclass(owner, receive, reinterpret_cast<UINT_PTR>(this), 0)) return false;
            owner_ = owner;
        }
        host_ = host;
        servers_ = std::move(found);
        apply(pane, rows, servers_);
        methods().reveal(servers_.front().item);
        return true;
    }

    void restoreSingleSelection() {
        if (!combined_ || !host_ || !host_->skinwnd_getNumByGuid(libraryWindowId)) return;
        const auto pane = SourcePane::find(host_->skinwnd_enumByGuid(libraryWindowId, 0));
        if (!pane.filter || pane.tree->gethWnd() != owner_) return;
        const auto rows = pane.rows();
        auto first = std::find_if(rows.begin(), rows.end(), [](auto* row) { return methods().selected(row) != 0; });
        pane.clear(rows);
        if (first != rows.end()) methods().select(pane.tree, *first);
    }
    void disconnect() {
        if (owner_) RemoveWindowSubclass(owner_, receive, reinterpret_cast<UINT_PTR>(this));
        owner_ = nullptr;
        host_ = nullptr;
        servers_.clear();
        combined_ = false;
        swallowRelease_ = false;
    }
private:
    void apply(const SourcePane& pane, const std::vector<TreeItem*>& rows, const std::vector<ServerRow>& chosen) {
        pane.clear(rows);
        std::string query;
        for (const auto& server : chosen) {
            if (query.empty()) methods().select(pane.tree, server.item);
            else { methods().mark(server.item, TRUE, FALSE, FALSE); query += '|'; }
            query += '(' + server.query + ')';
        }
        if (chosen.size() != 1) pane.setQuery(query.empty() ? "playstring = \"\"" : query);
        combined_ = chosen.size() != 1;
    }

    static LRESULT CALLBACK receive(HWND window, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
        auto& selection = *reinterpret_cast<SourceSelection*>(id);
        if (msg == WM_NCDESTROY) selection.disconnect();
        else if (msg == WM_LBUTTONUP && selection.swallowRelease_) {
            selection.swallowRelease_ = false;
            return 0;
        } else if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONUP || msg == WM_KEYDOWN) && selection.host_) {
            if (selection.input(msg, w, l)) return 0;
        }
        return DefSubclassProc(window, msg, w, l);
    }

    bool input(UINT msg, WPARAM w, LPARAM l) {
        if (!host_->skinwnd_getNumByGuid(libraryWindowId)) return false;
        const auto pane = SourcePane::find(host_->skinwnd_enumByGuid(libraryWindowId, 0));
        if (!pane.filter || pane.tree->gethWnd() != owner_) return false;
        TreeItem* hit = nullptr;
        if (msg == WM_KEYDOWN) {
            if (!pane.tree->gotFocus() || (w != VK_HOME && w != VK_END && w != VK_DOWN && w != VK_UP &&
                                           w != VK_PRIOR && w != VK_NEXT && w != VK_LEFT && w != VK_RIGHT)) return false;
        } else {
            POINT point{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ClientToScreen(owner_, &point);
            RECT bounds{};
            pane.tree->getWindowRect(&bounds);
            if (!PtInRect(&bounds, point)) return false;
            int x = point.x, y = point.y;
            pane.tree->screenToClient(&x, &y);
            hit = methods().hit(pane.tree, x, y);
            if (!hit) return false;
        }
        const auto rows = pane.rows();
        if (msg == WM_LBUTTONDOWN && (w & MK_CONTROL)) {
            std::vector<ServerRow> chosen;
            bool serverHit = false;
            for (const auto& server : servers_) {
                if (std::find(rows.begin(), rows.end(), server.item) == rows.end()) continue;
                const bool clicked = server.item == hit;
                serverHit |= clicked;
                if (bool(methods().selected(server.item)) != clicked) chosen.push_back(server);
            }
            if (serverHit) {
                pane.tree->setFocus();
                apply(pane, rows, chosen);
                swallowRelease_ = true;
                return true;
            }
        }
        if (combined_) {
            if (msg == WM_KEYDOWN) restoreSingleSelection();
            else pane.clear(rows);
            combined_ = false;
        }
        return false;
    }
    ComponentAPI* host_ = nullptr;
    HWND owner_ = nullptr;
    std::vector<ServerRow> servers_;
    bool combined_ = false, swallowRelease_ = false;
};
SourceSelection selection;
}

bool selectSourceRows(ComponentAPI* host, RootWnd* library, const std::vector<SourceQuery>& enabled) {
    return selection.selectAll(host, library, enabled);
}
void detachSourceSelection(bool restoreSingle) {
    if (restoreSingle) selection.restoreSingleSelection();
    selection.disconnect();
}
}
