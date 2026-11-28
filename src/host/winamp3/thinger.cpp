#include "thinger.hpp"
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

// The build 488 SDK service factory locks issued interfaces through this pointer.
ComponentAPI* api = nullptr;

namespace tangerine::winamp3 {
namespace {
int skinPart = -1;
HWND receiver = nullptr;
UINT attachMessage, libraryMessage, setupMessage;

class ButtonInput {
public:
    explicit ButtonInput(RootWnd* button) : button_(button), owner_(button->gethWnd()) {
        if (!SetWindowSubclass(owner_, receive, reinterpret_cast<UINT_PTR>(this), 0)) owner_ = nullptr;
    }
    ~ButtonInput() { if (owner_) RemoveWindowSubclass(owner_, receive, reinterpret_cast<UINT_PTR>(this)); }
    bool attachedTo(RootWnd* button) const { return button_ == button && owner_ == button->gethWnd(); }
private:
    static LRESULT CALLBACK receive(HWND window, UINT message, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
        auto& input = *reinterpret_cast<ButtonInput*>(id);
        switch (message) {
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK:
        case WM_LBUTTONUP: case WM_RBUTTONUP: {
            POINT position{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ClientToScreen(window, &position);
            const bool inside = input.contains(position);
            if (message != WM_LBUTTONUP && message != WM_RBUTTONUP) {
                if (!inside) { input.release(); break; }
                input.pressed_ = (message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK) ? WM_LBUTTONDOWN : WM_RBUTTONDOWN;
                input.button_->setAlpha(185);
            } else {
                if (!input.pressed_) break;
                const bool left = message == WM_LBUTTONUP;
                const bool match = input.pressed_ == (left ? WM_LBUTTONDOWN : WM_RBUTTONDOWN);
                input.release();
                if (inside && match) PostMessageW(receiver, left ? libraryMessage : setupMessage, 0, 0);
            }
            return 0;
        }
        case WM_CONTEXTMENU:
            if (input.contains({GET_X_LPARAM(l), GET_Y_LPARAM(l)})) return 0;
            break;
        case WM_MOUSEMOVE:
            if (!(w & (MK_LBUTTON | MK_RBUTTON))) input.release();
            break;
        case WM_CANCELMODE: input.release(); break;
        case WM_NCDESTROY: input.owner_ = nullptr; break;
        }
        return DefSubclassProc(window, message, w, l);
    }
    bool contains(POINT point) const {
        RECT bounds{};
        button_->getWindowRect(&bounds);
        return PtInRect(&bounds, point) != 0;
    }
    void release() {
        if (pressed_) { pressed_ = 0; button_->setAlpha(255); }
    }
    RootWnd* button_;
    HWND owner_;
    UINT pressed_ = 0;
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
                events = std::make_unique<ButtonInput>(button);
        }
    }
    void disconnect() { for (auto& item : items_) item.second.reset(); }
private:
    std::map<RootWnd*, std::unique_ptr<ButtonInput>> items_;
    std::set<RootWnd*> panels_;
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
