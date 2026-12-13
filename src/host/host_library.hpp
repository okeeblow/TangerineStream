#pragma once

#include "host/ml_sdk.hpp"
#include "host/compat/winamp-2.9x/library.hpp"
#include <string>
#include <deque>
#include <map>
#include <set>

namespace tangerine {
namespace wasabi { class TextArea; }

struct NavigationClick {
    UINT_PTR id = 0;
    HWND tree = nullptr;
    HTREEITEM item = nullptr;
    bool wasExpanded = false;
    bool disclosure = false;
    bool toggleSelection = false;
    bool discloseOnly = false;
    bool revealSubtree() const;
};

// All navigation IDs belong to the host. Legacy IDs never masquerade as the
// handles returned by the newer navigation API.
class HostLibrary {
public:
    using BranchClickHandler = bool (*)(const NavigationClick&);
    void attach(HWND library, HWND player, bool unicodePlaylist, HINSTANCE module, BranchClickHandler onBranchClick);
    void detach();
    bool nativeControls() const { return nativeNavigation_; }
    UINT_PTR insert(std::wstring label, std::wstring invariant, UINT_PTR parent, bool branch, int iconResource);
    void highlightRows(const std::set<UINT_PTR>& ids, UINT_PTR group = 0);
    COLORREF listTextColor(HWND list, int row) const;
    COLORREF buttonTextColor() const;
    UINT_PTR selection() const;
    void select(UINT_PTR id) const;
    bool canGoBack() const { return !previousSelections_.empty(); }
    void goBack();
    bool remove(UINT_PTR id);
    void clearChildren(UINT_PTR parent);
    using SkinDialogMessage = INT_PTR (__cdecl *)(HWND, UINT, WPARAM, LPARAM);
    SkinDialogMessage dialogColors() const;
    bool skin(HWND control, UINT type, UINT style) const;
    void skinTextArea(HWND player, wasabi::TextArea& area) const;
    void divider(HWND control, bool vertical, MLDIVIDERMOVED callback, LPARAM context) const;
    UINT popup(MLSKINNEDPOPUP& popup) const;
    int recordType() const { return unicodePlaylist_ ? ML_TYPE_ITEMRECORDLISTW : ML_TYPE_ITEMRECORDLIST; }
    void sendTracks(itemRecordListW& tracks, bool enqueue, mlDropItemStruct* drop = nullptr) const;

private:
    LRESULT send(UINT command, WPARAM value = 0) const;
    int navigationImage(int resource);
    void bindNavigationTree(HWND tree);
    void updateVisibleHighlights();
    NavigationClick branchAt(HWND tree, LPARAM position) const;
    static LRESULT CALLBACK navigationInputProc(HWND tree, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data);
    static LRESULT CALLBACK disclosureProc(HWND window, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data);
    std::map<int, int> navigationImages_;
    std::set<LPARAM> highlightParams_;
    LPARAM highlightGroup_ = 0;
    std::set<HTREEITEM> highlightedRows_;
    std::deque<HTREEITEM> previousSelections_;
    bool goingBack_ = false;
    HWND notificationWindow_ = nullptr;
    HWND tree_ = nullptr;
    BranchClickHandler onBranchClick_ = nullptr;
    NavigationClick pendingClick_;
    HINSTANCE module_ = nullptr;
    HWND library_ = nullptr;
    bool nativeNavigation_ = true, unicodePlaylist_ = true;
    LegacyLibrary legacy_;
};

} // namespace tangerine
