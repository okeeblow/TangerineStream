#include "thinger.hpp"
#include "library_sources.hpp"
#include "resources.h"
#include "setup.hpp"
#include "network/server.hpp"
#include <fstream>
#include <map>
#include <commctrl.h>
#include <windowsx.h>

#include "studio/api.h"
#include "studio/services/svc_wndcreate.h"
#include "studio/services/svc_xmlprov.h"
#include "bfc/rootwnd.h"
#include "bfc/notifmsg.h"
#include "common/script/guiobject.h"
#include "common/wndcb.h"

// The build 488 SDK service factory locks issued interfaces through this pointer.
ComponentAPI* api = nullptr;

namespace tangerine::winamp3 {
namespace {
int skinPart = -1;
HWND receiver = nullptr;
UINT attachMessage, libraryMessage, setupMessage;

class ButtonInput {
public:
    ButtonInput(RootWnd* item, RootWnd* button) : item_(item), button_(button), owner_(button->gethWnd()) {
        if (!SetWindowSubclass(owner_, receive, reinterpret_cast<UINT_PTR>(this), 0)) owner_ = nullptr;
    }
    ~ButtonInput() {
        if (owner_) {
            RemoveWindowSubclass(owner_, receive, reinterpret_cast<UINT_PTR>(this));
            if (hover_) caption(nullptr);
            if (pressed_ && GetCapture() == owner_) ReleaseCapture();
        }
    }
    bool attachedTo(RootWnd* button) const { return button_ == button && owner_ == button->gethWnd(); }
    void setActive(bool active) {
        active_ = active;
        if (owner_) paint();
    }
private:
    void caption(const char* text) {
        // Wasabi wraps service-created items in a window holder inside the bucket.
        auto* child = item_;
        for (auto* parent = child->getParent(); parent; parent = child->getParent()) {
            if (parent->childNotify(child, ChildNotify::COMPONENTBUCKET_SETTEXT, reinterpret_cast<int>(text), 0)) break;
            child = parent;
        }
    }
    void paint() {
        static constexpr char normal[] = "tangerine.stream.orange";
        static constexpr char hover[] = "tangerine.stream.orange.hover";
        static constexpr char active[] = "tangerine.stream.orange.active";
        static constexpr char activeHover[] = "tangerine.stream.orange.active.hover";
        static constexpr char pressed[] = "tangerine.stream.orange.pressed";
        const char* image;
        if (hover_ && pressed_) image = pressed;
        else if (hover_) image = active_ ? activeHover : hover;
        else image = active_ ? active : normal;
        auto* gui = button_->getGuiObject();
        if (!gui || image == image_) return;
        gui->guiobject_setXmlParam("image", image);
        image_ = image;
        // Build 488 does not invalidate a ButtonWnd when its bitmap changes.
        button_->invalidate();
    }
    void hover(bool inside) {
        if (hover_ == inside) return;
        hover_ = inside;
        if (inside) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, owner_, 0};
            TrackMouseEvent(&track);
        }
        caption(inside ? "Tangerine Stream" : nullptr);
        paint();
    }
    bool contains(HWND owner, LPARAM coords) const {
        POINT point{GET_X_LPARAM(coords), GET_Y_LPARAM(coords)};
        ClientToScreen(owner, &point);
        RECT bounds{};
        button_->getWindowRect(&bounds);
        return PtInRect(&bounds, point) != FALSE;
    }
    void release() {
        pressed_ = 0;
        if (GetCapture() == owner_) ReleaseCapture();
        paint();
    }
    static LRESULT CALLBACK receive(HWND window, UINT message, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
        auto& input = *reinterpret_cast<ButtonInput*>(id);
        switch (message) {
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK:
        case WM_LBUTTONUP: case WM_RBUTTONUP: {
            const bool inside = input.contains(window, l);
            if (message != WM_LBUTTONUP && message != WM_RBUTTONUP) {
                if (!inside) break;
                if (GetCapture() != window) SetCapture(window);
                input.pressed_ = (message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK) ? WM_LBUTTONDOWN : WM_RBUTTONDOWN;
                input.hover(true);
                input.paint();
            } else {
                if (!input.pressed_) break;
                const bool left = message == WM_LBUTTONUP;
                const bool match = input.pressed_ == (left ? WM_LBUTTONDOWN : WM_RBUTTONDOWN);
                input.hover(inside);
                input.release();
                if (inside && match) PostMessageW(receiver, left ? libraryMessage : setupMessage, 0, 0);
            }
            return 0;
        }
        case WM_CONTEXTMENU:
            if (HWND(w) == window) {
                POINT point{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ScreenToClient(window, &point);
                if (input.contains(window, MAKELPARAM(point.x, point.y))) return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            const bool inside = input.contains(window, l);
            if (!inside) input.hover(false);
            const auto result = DefSubclassProc(window, message, w, l);
            if (inside) input.hover(true);
            return result;
        }
        case WM_MOUSELEAVE: input.hover(false); break;
        case WM_CAPTURECHANGED:
            if (reinterpret_cast<HWND>(l) != window) {
                input.pressed_ = 0;
                input.paint();
            }
            break;
        case WM_CANCELMODE: if (input.pressed_) input.release(); break;
        case WM_NCDESTROY: input.owner_ = nullptr; break;
        }
        return DefSubclassProc(window, message, w, l);
    }
    RootWnd* item_;
    RootWnd* button_;
    HWND owner_;
    UINT pressed_ = 0;
    bool hover_ = false, active_ = false;
    const char* image_ = nullptr;
};

class ThingerItem final : public svc_windowCreateI {
public:
    static const char* getServiceName() { return "Tangerine Stream Thinger item"; }
    int testType(const char* type) override { return type && !_stricmp(type, BUCKETITEM); }
    int testGuid(GUID guid) override { return IsEqualGUID(guid, setupWindowId); }
    RootWnd* createWindowByGuid(GUID guid, RootWnd*) override {
        if (!testGuid(guid)) return nullptr;
        auto* panel = api->group_create("tangerine.stream.setup");
        if (panel) panels_.insert(panel);
        return panel;
    }
    RootWnd* createWindowOfType(const char* type, RootWnd*, int index) override {
        if (index || !testType(type)) return nullptr;
        auto* item = api->group_create("tangerine.stream.thinger");
        if (item) {
            items_.try_emplace(item);
            if (receiver) PostMessageW(receiver, attachMessage, 0, 0);
        }
        return item;
    }
    int destroyWindow(RootWnd* item) override {
        if (!items_.erase(item) && !panels_.erase(item)) return 0;
        api->group_destroy(item);
        return 1;
    }
    int refcount() override { return static_cast<int>(items_.size() + panels_.size()); }
    void attach() {
        for (auto& [group, events] : items_) {
            auto* button = group->findWindow("tangerine.stream.button");
            if (button && button->gethWnd() && (!events || !events->attachedTo(button)))
                events = std::make_unique<ButtonInput>(group, button);
            if (events) events->setActive(libraryVisible_ || setupVisible_);
        }
    }
    void windowVisibility(GUID guid, const char* group, bool visible) {
        if (IsEqualGUID(guid, libraryWindowId)) libraryVisible_ = visible;
        else if (IsEqualGUID(guid, setupWindowId) || (group && !_stricmp(group, "tangerine.stream.setup"))) setupVisible_ = visible;
        else return;
        for (auto& item : items_)
            if (item.second) item.second->setActive(libraryVisible_ || setupVisible_);
    }
    void disconnect() { for (auto& item : items_) item.second.reset(); }
private:
    std::map<RootWnd*, std::unique_ptr<ButtonInput>> items_;
    std::set<RootWnd*> panels_;
    bool libraryVisible_ = false, setupVisible_ = false;
};
template<class Interface, class Service>
class SharedServiceFactory final : public waServiceFactoryBase<Interface, Service> {
public:
    Service service;
private:
    Interface* newService() override { return &service; }
    int delService(Interface* released) override { return released == &service; }
};
SharedServiceFactory<svc_windowCreate, ThingerItem> itemFactory;
class ThingerWindows final : public WndCallbackI {
    int onShowWindow(GUID id, const char* group) override { itemFactory.service.windowVisibility(id, group, true); return 1; }
    int onHideWindow(GUID id, const char* group) override { itemFactory.service.windowVisibility(id, group, false); return 1; }
} windowEvents;

std::string_view resource(HINSTANCE module, int id) {
    auto info = FindResourceW(module, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10));
    const auto bytes = info ? SizeofResource(module, info) : 0;
    auto data = info ? LockResource(LoadResource(module, info)) : nullptr;
    if (!data || !bytes) throw Error("Could not read the Wasabi skin resources.");
    return {static_cast<const char*>(data), bytes};
}

// Wasabi consults XML providers only after it fails to open the skin's own include.
class ThingerLayouts final : public svc_xmlProviderI {
public:
    static const char* getServiceName() { return "WasabiPlayer Thinger layouts"; }

    void load(HINSTANCE module) {
        for (auto& layout : layouts_) layout.xml = resource(module, layout.resourceId);
    }
    int testDesc(const char* filename) override { return findLayout(filename) != nullptr; }
    const char* getXmlData(const char* filename, const char*, XmlReaderParams*) override {
        return findLayout(filename);
    }
private:
    struct Layout {
        const char* filename;
        int resourceId;
        std::string xml; // The XML reader expects a NUL-terminated buffer.
    };
    Layout layouts_[2]{{"thinger-normal.xml", IDR_THINGER_NORMAL, {}},
                       {"thinger-fullsize.xml", IDR_THINGER_FULLSIZE, {}}};
    const char* findLayout(const char* filename) const {
        for (const auto& layout : layouts_) {
            if (filename && !_stricmp(filename, layout.filename)) return layout.xml.c_str();
        }
        return nullptr;
    }
};
SharedServiceFactory<svc_xmlProvider, ThingerLayouts> layoutFactory;
bool layoutsRegistered = false;

void writeAsset(const std::filesystem::path& path, std::string_view bytes) {
    std::ifstream existing(path, std::ios::binary);
    if (existing && std::string(std::istreambuf_iterator<char>(existing), {}) == bytes) return;
    existing.close();
    auto temp = path;
    temp += L"." + wide(randomHex()) + L".tmp";
    try {
        std::ofstream out(temp, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.write(bytes.data(), bytes.size());
        out.close();
        if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
            throw Error("Could not install the Wasabi skin resources.");
    } catch (...) {
        DeleteFileW(temp.c_str());
        throw;
    }
}
}

void registerThinger(ComponentAPI* host) {
    api = host;
    api->service_register(&itemFactory);
    api->syscb_registerCallback(&windowEvents);
}

void loadThingerSkin(HINSTANCE module, const std::filesystem::path& profile) {
    if (!layoutsRegistered && api->main_getBuildNumber() == 499) {
        layoutFactory.service.load(module);
        api->service_register(&layoutFactory);
        layoutsRegistered = true;
    }
    const auto dir = profile / L"Skin";
    std::filesystem::create_directories(dir);
    writeAsset(dir / L"thinger.png", resource(module, IDR_THINGER_ICON));
    const auto xml = dir / L"skin.xml";
    writeAsset(xml, resource(module, IDR_SKIN));
    skinPart = api->loadSkinFile(utf8(xml.wstring()).c_str());
}

void connectThinger(HWND window, UINT attach, UINT library, UINT setup) {
    receiver = window;
    attachMessage = attach;
    libraryMessage = library;
    setupMessage = setup;
    attachThingerButtons();
}

void attachThingerButtons() { if (receiver) itemFactory.service.attach(); }
void disconnectThinger() {
    receiver = nullptr;
    itemFactory.service.disconnect();
}

void unregisterThinger() {
    if (!api) return;
    api->syscb_deregisterCallback(&windowEvents);
    if (layoutsRegistered) {
        api->service_deregister(&layoutFactory);
        layoutsRegistered = false;
    }
    api->service_deregister(&itemFactory);
    if (skinPart >= 0) api->unloadSkinPart(skinPart);
    skinPart = -1;
    api = nullptr;
}
}
