#include "host/host_library.hpp"
#include <windowsx.h>
#include <utility>
#include <algorithm>

namespace tangerine {
namespace {
bool expandDescendants(HWND tree, HTREEITEM item) {
    auto child = TreeView_GetChild(tree, item);
    if (!child) return true;
    if (!(TreeView_GetItemState(tree, item, TVIS_EXPANDED) & TVIS_EXPANDED) && !TreeView_Expand(tree, item, TVE_EXPAND))
        return false;
    for (; child; child = TreeView_GetNextSibling(tree, child))
        if (!expandDescendants(tree, child)) return false;
    return true;
}
}

bool NavigationClick::revealSubtree() const {
    if (!IsWindow(tree) || !TreeView_GetChild(tree, item) || !expandDescendants(tree, item)) return false;
    TreeView_EnsureVisible(tree, item);
    return true;
}

void HostLibrary::bindNavigationTree(HWND tree) {
    if (!tree || tree_) return;
    wchar_t name[32]{};
    if (GetClassNameW(tree, name, 32) && lstrcmpiW(name, WC_TREEVIEWW) == 0 &&
        SetWindowSubclass(tree, navigationInputProc, reinterpret_cast<UINT_PTR>(this), reinterpret_cast<DWORD_PTR>(this)))
        tree_ = tree;
}

NavigationClick HostLibrary::branchAt(HWND tree, LPARAM position) const {
    TVHITTESTINFO hit{};
    hit.pt = {GET_X_LPARAM(position), GET_Y_LPARAM(position)};
    if (!TreeView_HitTest(tree, &hit)) return {};
    const UINT row = (GetWindowLongPtrW(tree, GWL_STYLE) & TVS_FULLROWSELECT) ? TVHT_ONITEMRIGHT : 0;
    if (!(hit.flags & (TVHT_ONITEMICON | TVHT_ONITEMBUTTON | TVHT_ONITEMLABEL | row)) || !TreeView_GetChild(tree, hit.hItem)) return {};

    TVITEMW item{};
    item.hItem = hit.hItem;
    item.mask = TVIF_PARAM | TVIF_STATE;
    item.stateMask = TVIS_EXPANDED;
    if (!SendMessageW(tree, TVM_GETITEMW, 0, reinterpret_cast<LPARAM>(&item))) return {};
    auto id = static_cast<UINT_PTR>(item.lParam);
    if (nativeNavigation_) {
        NAVITEM info{};
        info.cbSize = sizeof(info);
        info.mask = NIMF_ITEMID;
        info.hItem = reinterpret_cast<HNAVITEM>(item.lParam);
        if (!info.hItem || !MLNavItem_GetInfo(library_, &info)) return {};
        id = info.id;
    }
    return {id, tree, hit.hItem, (item.state & TVIS_EXPANDED) != 0, (hit.flags & (TVHT_ONITEMICON | TVHT_ONITEMBUTTON)) != 0};
}

LRESULT CALLBACK HostLibrary::navigationInputProc(HWND tree, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
    auto& host = *reinterpret_cast<HostLibrary*>(data);
    // NM_CLICK carries no position. Remember the hit before the host changes the selection or toggles the branch.
    if (msg == WM_LBUTTONDOWN) {
        host.pendingClick_ = host.branchAt(tree, l);
        auto click = host.pendingClick_;
        click.toggleSelection = (w & MK_CONTROL) && !click.disclosure;
        click.discloseOnly = click.disclosure && !host.highlightParams_.empty();
        if (click.item && host.onBranchClick_ && (click.toggleSelection || click.discloseOnly)) {
            if (host.onBranchClick_(click)) {
                host.pendingClick_ = {};
                SetFocus(tree);
                return 0;
            }
        }
    } else if (msg == WM_CANCELMODE) host.pendingClick_ = {};
    else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(tree, navigationInputProc, id);
        host.tree_ = nullptr;
        host.previousSelections_.clear();
        host.highlightedRows_.clear();
        host.highlightParams_.clear();
        host.highlightGroup_ = 0;
        host.pendingClick_ = {};
    }
    const auto result = DefSubclassProc(tree, msg, w, l);
    // Common controls can omit TVN_ITEMEXPANDED for a previously opened row.
    if (msg == TVM_EXPAND || (msg == WM_KEYDOWN && (w == VK_LEFT || w == VK_RIGHT || w == VK_ADD ||
        w == VK_SUBTRACT || w == VK_MULTIPLY))) host.updateVisibleHighlights();
    return result;
}

void HostLibrary::goBack() {
    if (!tree_ || previousSelections_.empty()) return;
    const auto row = previousSelections_.back();
    previousSelections_.pop_back();
    goingBack_ = true;
    TreeView_SelectItem(tree_, row);
    goingBack_ = false;
}

void HostLibrary::highlightRows(const std::set<UINT_PTR>& ids, UINT_PTR group) {
    // The native tree stores the Media Library's navigation handles in lParam.
    auto itemParam = [this](UINT_PTR id) {
        return nativeNavigation_ ? reinterpret_cast<LPARAM>(MLNavCtrl_FindItemById(library_, id)) : static_cast<LPARAM>(id);
    };
    highlightParams_.clear();
    for (auto id : ids) {
        const auto param = itemParam(id);
        if (param) highlightParams_.insert(param);
    }
    highlightGroup_ = group && !ids.empty() ? itemParam(group) : 0;
    updateVisibleHighlights();
}

void HostLibrary::updateVisibleHighlights() {
    if (!tree_ || (highlightParams_.empty() && highlightedRows_.empty())) return;
    std::set<HTREEITEM> rows;
    auto collect = [&](auto& self, HTREEITEM first) -> void {
        for (auto row = first; row; row = TreeView_GetNextSibling(tree_, row)) {
            TVITEMW item{};
            item.hItem = row;
            item.mask = TVIF_PARAM | TVIF_STATE;
            item.stateMask = TVIS_EXPANDED;
            if (!TreeView_GetItem(tree_, &item)) continue;
            if (highlightParams_.count(item.lParam)) rows.insert(row);
            else if (!highlightGroup_ || item.lParam != highlightGroup_) continue;
            if (item.state & TVIS_EXPANDED) self(self, TreeView_GetChild(tree_, row));
        }
    };
    if (!highlightParams_.empty()) collect(collect, TreeView_GetRoot(tree_));
    const auto caret = TreeView_GetSelection(tree_);
    for (auto row : highlightedRows_) {
        if (row != caret && !rows.count(row)) TreeView_SetItemState(tree_, row, 0, TVIS_SELECTED);
    }
    // TVIS_SELECTED gives additional rows the same skin colors and accessibility state as the caret.
    for (auto row : rows) {
        if (!(TreeView_GetItemState(tree_, row, TVIS_SELECTED) & TVIS_SELECTED))
            TreeView_SetItemState(tree_, row, TVIS_SELECTED, TVIS_SELECTED);
    }
    highlightedRows_.swap(rows);
}

LRESULT CALLBACK HostLibrary::disclosureProc(HWND window, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
    auto& host = *reinterpret_cast<HostLibrary*>(data);
    if (msg == WM_NCDESTROY) host.detach();
    else if (msg == WM_NOTIFY && l) {
        const auto* header = reinterpret_cast<const NMHDR*>(l);
        if (!host.tree_) host.bindNavigationTree(header->hwndFrom);
        if (header->hwndFrom == host.tree_) {
            const auto* notice = reinterpret_cast<const NMTREEVIEWW*>(l);
            if (header->code == NM_CLICK) {
                const auto click = std::exchange(host.pendingClick_, NavigationClick{});
                const auto result = DefSubclassProc(window, msg, w, l);
                if (click.item && click.tree == host.tree_ && host.onBranchClick_) {
                    host.onBranchClick_(click);
                }
                return result;
            }
            if (header->code == TVN_ITEMEXPANDEDW || header->code == TVN_ITEMEXPANDEDA) {
                const auto result = DefSubclassProc(window, msg, w, l);
                host.updateVisibleHighlights();
                return result;
            }
            if ((header->code == TVN_SELCHANGEDW || header->code == TVN_SELCHANGEDA) &&
                !host.goingBack_ && notice->itemOld.hItem && notice->itemOld.hItem != notice->itemNew.hItem) {
                if (host.previousSelections_.size() == 64) host.previousSelections_.pop_front();
                host.previousSelections_.push_back(notice->itemOld.hItem);
            }
            if (header->code == TVN_DELETEITEMW || header->code == TVN_DELETEITEMA) {
                if (host.pendingClick_.item == notice->itemOld.hItem) host.pendingClick_ = {};
                host.highlightedRows_.erase(notice->itemOld.hItem);
                auto& previous = host.previousSelections_;
                previous.erase(std::remove(previous.begin(), previous.end(), notice->itemOld.hItem), previous.end());
            }
        }
    }
    return DefSubclassProc(window, msg, w, l);
}
} // namespace tangerine
