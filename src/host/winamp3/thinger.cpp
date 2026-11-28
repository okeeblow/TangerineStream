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
        SetWindowSubclass(owner_, receive, reinterpret_cast<UINT_PTR>(this), 0);
    }
    ~ButtonInput() { if (owner_) RemoveWindowSubclass(owner_, receive, reinterpret_cast<UINT_PTR>(this)); }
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
            if (events) continue;
            auto* button = group->findWindow("tangerine.stream.button");
            if (button && button->gethWnd()) events = std::make_unique<ButtonInput>(button);
        }
    }
    void disconnect() { for (auto& item : items_) item.second.reset(); }
private:
    std::map<RootWnd*, std::unique_ptr<ButtonInput>> items_;
    std::set<RootWnd*> panels_;
};
class ThingerFactory final : public waServiceFactoryBase<svc_windowCreate, ThingerItem> {
public:
    ThingerItem item;
private:
    svc_windowCreate* newService() override { return &item; }
    int delService(svc_windowCreate* service) override { return service == &item; }
};
ThingerFactory factory;

std::string_view resource(HINSTANCE module, int id) {
    auto info = FindResourceW(module, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10));
    const auto bytes = info ? SizeofResource(module, info) : 0;
    auto data = info ? LockResource(LoadResource(module, info)) : nullptr;
    if (!data || !bytes) throw Error("Could not read the Wasabi skin resources.");
    return {static_cast<const char*>(data), bytes};
}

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
    api->service_register(&factory);
}

void loadThingerSkin(HINSTANCE module, const std::filesystem::path& profile) {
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

void attachThingerButtons() { if (receiver) factory.item.attach(); }
void disconnectThinger() {
    receiver = nullptr;
    factory.item.disconnect();
}

void unregisterThinger() {
    if (!api) return;
    api->service_deregister(&factory);
    if (skinPart >= 0) api->unloadSkinPart(skinPart);
    skinPart = -1;
    api = nullptr;
}
}
