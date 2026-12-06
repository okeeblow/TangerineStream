#define _ML_HEADER_IMPMLEMENT
#include "host/host_library.hpp"
#include "core/model.hpp"
#include <Winamp/wa_dlg.h>

namespace tangerine {
void HostLibrary::attach(HWND library, HWND player, bool unicodePlaylist, HINSTANCE module, BranchClickHandler onBranchClick) {
    module_ = module;
    navigationImages_.clear();
    library_ = library;
    unicodePlaylist_ = unicodePlaylist;
    const auto navigation = reinterpret_cast<HWND>(send(ML_IPC_NAVCTRL_GETHWND));
    // WACUP implements the native navigation operations but does not expose
    // every optional query, including GETHWND. Retain its established API path.
    const auto version = SendMessageW(player, WM_WA_IPC, 0, IPC_GETVERSION);
    nativeNavigation_ = version >= 0x5050 || (IsWindow(navigation) && (navigation == library || IsChild(library, navigation)));
    onBranchClick_ = onBranchClick;
    auto parent = IsChild(library, navigation) ? GetParent(navigation) : library;
    if (SetWindowSubclass(parent, disclosureProc, reinterpret_cast<UINT_PTR>(this), reinterpret_cast<DWORD_PTR>(this))) {
        notificationWindow_ = parent;
        bindNavigationTree(IsChild(parent, navigation) ? navigation : FindWindowExW(parent, nullptr, WC_TREEVIEWW, nullptr));
    }
    legacy_.attach(library, player);
}

void HostLibrary::detach() {
    if (tree_) RemoveWindowSubclass(tree_, navigationInputProc, reinterpret_cast<UINT_PTR>(this));
    if (notificationWindow_) RemoveWindowSubclass(notificationWindow_, disclosureProc, reinterpret_cast<UINT_PTR>(this));
    tree_ = nullptr;
    notificationWindow_ = nullptr;
    pendingClick_ = {};
    onBranchClick_ = nullptr;
    highlightedRows_.clear();
    highlightParams_.clear();
    highlightGroup_ = 0;
    previousSelections_.clear();
}

LRESULT HostLibrary::send(UINT command, WPARAM value) const {
    return SendMessageW(library_, WM_ML_IPC, value, command);
}

int HostLibrary::navigationImage(int resource) {
    const auto found = navigationImages_.find(resource);
    if (found != navigationImages_.end()) return found->second;
    MLIMAGESOURCE source{};
    source.cbSize = sizeof(source);
    source.hInst = module_;
    source.lpszName = MAKEINTRESOURCEW(resource);
    source.type = SRC_TYPE_PNG;
    MLIMAGELISTITEM image{};
    image.cbSize = sizeof(image);
    image.hmlil = reinterpret_cast<HMLIMGLST>(MLNavCtrl_GetImageList(library_));
    if (!image.hmlil) return -1;
    image.filterUID = MLIF_FILTER1_UID;
    image.pmlImgSource = &source;
    const int index = MLImageList_Add(library_, &image);
    if (index >= 0) navigationImages_.emplace(resource, index);
    return index;
}

UINT_PTR HostLibrary::insert(std::wstring label, std::wstring invariant, UINT_PTR parent, bool branch, int iconResource) {
    if (nativeNavigation_) {
        NAVINSERTSTRUCT insert{};
        insert.hParent = parent ? MLNavCtrl_FindItemById(library_, parent) : nullptr;
        insert.hInsertAfter = NCI_LAST;
        auto& item = insert.item;
        item.cbSize = sizeof(item);
        item.mask = NIMF_TEXT | NIMF_TEXTINVARIANT | NIMF_STYLE;
        item.pszText = label.data();
        item.pszInvariant = invariant.data();
        item.styleMask = NIS_HASCHILDREN | NIS_DEFAULTIMAGE;
        item.style = NIS_DEFAULTIMAGE | (branch ? NIS_HASCHILDREN : 0);
        const int image = iconResource && !branch ? navigationImage(iconResource) : -1;
        if (image >= 0) {
            item.style &= ~NIS_DEFAULTIMAGE;
            item.mask |= NIMF_IMAGE | NIMF_IMAGESEL;
            item.iImage = item.iSelectedImage = image;
        }
        item.hItem = MLNavCtrl_InsertItem(library_, &insert);
        item.mask = NIMF_ITEMID;
        if (!item.hItem || !MLNavItem_GetInfo(library_, &item)) throw Error("The player could not add a library tree item.");
        return item.id;
    }
    return legacy_.insert(label, parent, branch);
}

COLORREF HostLibrary::buttonTextColor() const {
    const auto address = send(ML_IPC_SKIN_WADLG_GETFUNC, 1);
    if (static_cast<UINT_PTR>(address) > 1) return reinterpret_cast<int (__cdecl *)(int)>(address)(WADLG_BUTTONFG);
    return GetSysColor(COLOR_BTNTEXT);
}

COLORREF HostLibrary::listTextColor(HWND list, int row) const {
    if (!IsWindowEnabled(list)) return GetSysColor(COLOR_GRAYTEXT);
    const bool selected = ListView_GetItemState(list, row, LVIS_SELECTED) != 0;
    const bool active = GetFocus() == list;
    const auto address = send(ML_IPC_SKIN_WADLG_GETFUNC, 1);
    if (static_cast<UINT_PTR>(address) > 1) {
        const auto color = reinterpret_cast<int (__cdecl *)(int)>(address);
        if (!selected) return color(WADLG_ITEMFG);
        return color(active ? WADLG_SELBAR_FGCOLOR : WADLG_INACT_SELBAR_FGCOLOR);
    }
    if (!selected) return ListView_GetTextColor(list);
    return GetSysColor(active ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT);
}

UINT_PTR HostLibrary::selection() const {
    if (!nativeNavigation_) return legacy_.selection();
    MLTREEITEMINFOW info{};
    info.item.size = sizeof(info.item);
    info.handle = send(ML_IPC_TREEITEM_GETSELECTED);
    info.mask = MLTI_ID;
    if (info.handle) send(ML_IPC_TREEITEM_GETINFOW, reinterpret_cast<WPARAM>(&info));
    return info.item.id;
}

void HostLibrary::select(UINT_PTR id) const {
    if (!id) return;
    if (!nativeNavigation_) {
        legacy_.select(id);
    } else {
        const auto handle = send(ML_IPC_TREEITEM_GETHANDLE, id);
        if (handle && handle != send(ML_IPC_TREEITEM_GETSELECTED)) send(ML_IPC_TREEITEM_SELECT, handle);
    }
}

bool HostLibrary::remove(UINT_PTR id) {
    if (nativeNavigation_) {
        const auto handle = send(ML_IPC_TREEITEM_GETHANDLE, id);
        return handle && send(ML_IPC_TREEITEM_DELETE, handle);
    }
    return legacy_.remove(id);
}

void HostLibrary::clearChildren(UINT_PTR parent) {
    if (nativeNavigation_) {
        const auto handle = send(ML_IPC_TREEITEM_GETHANDLE, parent);
        while (const auto child = send(ML_IPC_TREEITEM_GETCHILD, handle)) {
            send(ML_IPC_TREEITEM_DELETE, child);
            if (send(ML_IPC_TREEITEM_GETCHILD, handle) == child) throw Error("The player could not refresh the library tree.");
        }
    } else legacy_.clearChildren(parent);
}

HostLibrary::SkinDialogMessage HostLibrary::dialogColors() const {
    const auto address = send(ML_IPC_SKIN_WADLG_GETFUNC, 2);
    return static_cast<UINT_PTR>(address) > 1 ? reinterpret_cast<SkinDialogMessage>(address) : nullptr;
}

bool HostLibrary::skin(HWND control, UINT type, UINT style) const {
    if (nativeNavigation_) {
        MLSKINWINDOW window{control, type, style | SWS_USESKINFONT | SWS_USESKINCOLORS | SWS_USESKINCURSORS};
        return send(ML_IPC_SKINWINDOW, reinterpret_cast<WPARAM>(&window)) != 0;
    }
    return legacy_.skin(control, type);
}

void HostLibrary::divider(HWND control, bool vertical, MLDIVIDERMOVED callback, LPARAM context) const {
    if (skin(control, SKINNEDWND_TYPE_DIVIDER, vertical ? SWDIV_VERT : 0)) {
        MLSkinnedDivider_SetCallback(control, callback, context);
    } else legacy_.divider(control, vertical, callback, context);
}

UINT HostLibrary::popup(MLSKINNEDPOPUP& popup) const {
    // Zero also means the user cancelled a supported menu. Never retry that
    // cancellation as an unskinned menu.
    if (nativeNavigation_) return static_cast<UINT>(send(ML_IPC_TRACKSKINNEDPOPUPEX, reinterpret_cast<WPARAM>(&popup)));
    return TrackPopupMenuEx(popup.hmenu, popup.fuFlags, popup.x, popup.y, popup.hwnd, nullptr);
}

void HostLibrary::sendTracks(itemRecordListW& tracks, bool enqueue, mlDropItemStruct* drop) const {
    if (!unicodePlaylist_) { legacy_.sendTracks(tracks, enqueue, drop); return; }
    auto sendList = [&](void* records) {
        if (drop) {
            drop->type = recordType();
            drop->flags = drop->result = 0;
            drop->data = records;
            send(ML_IPC_HANDLEDROP, reinterpret_cast<WPARAM>(drop));
        } else {
            mlSendToWinampStruct request{recordType(), records, enqueue ? 3 : 2};
            send(ML_IPC_SENDTOWINAMP, reinterpret_cast<WPARAM>(&request));
        }
    };
    sendList(&tracks);
}

} // namespace tangerine
