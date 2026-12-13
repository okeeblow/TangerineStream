#include "host/host_library.hpp"
#include "wasabi/textarea.hpp"
#include <api/service/waservicefactory.h>
#include <Winamp/wa_dlg.h>
#include <algorithm>

namespace tangerine {
namespace {
// api_skin isn't in the plug-in SDK. Use its Wasabi dispatch interface,
// copying just the requested rectangle out of the shared, colorized atlas.
wasabi::Bitmap loadBitmap(Dispatchable* skin, const wchar_t* name) {
    constexpr int requestSkinBitmap = 80, releaseSkinBitmap = 90;
    int alpha = 0, x = 0, y = 0, w = 0, h = 0, width = 0, height = 0, cached = 1;
    int *a = &alpha, *px = &x, *py = &y, *pw = &w, *ph = &h, *stride = &width, *rows = &height;
    void* args[] = {&name, &a, &px, &py, &pw, &ph, &stride, &rows, &cached};
    std::uint32_t* pixels = nullptr;
    if (!skin->_dispatch(requestSkinBitmap, &pixels, args, 9) || !pixels) return {};
    if (w <= 0) w = width;
    if (h <= 0) h = height;
    wasabi::Bitmap result;
    if (x >= 0 && y >= 0 && w > 0 && h > 0 && x <= width-w && y <= height-h) {
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        void* bits = nullptr;
        result.image.reset(CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
        if (result.image) {
            result.width = w;
            result.height = h;
            result.alpha = alpha != 0;
            for (int row = 0; row < h; ++row)
                std::copy_n(pixels+(y+row)*width+x, w, static_cast<std::uint32_t*>(bits)+row*w);
        }
    }
    void* release[] = {&pixels};
    skin->_dispatch(releaseSkinBitmap, nullptr, release, 1);
    return result;
}
}

void HostLibrary::skinTextArea(HWND player, wasabi::TextArea& area) const {
    wasabi::TextArea::Skin skin;
    auto address = send(ML_IPC_SKIN_WADLG_GETFUNC, 1);
    if (static_cast<UINT_PTR>(address) > 1) {
        auto color = reinterpret_cast<int (__cdecl *)(int)>(address);
        skin.background = color(WADLG_ITEMBG);
        skin.text = color(WADLG_ITEMFG);
        skin.shadow = color(WADLG_SCROLLBAR_DEADAREA_COLOR);
        skin.highlight = color(WADLG_HILITE);
        skin.scroll.track = color(WADLG_SCROLLBAR_BGCOLOR);
        skin.scroll.ink = color(WADLG_SCROLLBAR_FGCOLOR);
    }
    constexpr GUID skinApi = {0xf2398f09,0x63b0,0x4442,{0x86,0xc9,0xf8,0xbc,0x47,0x3f,0x6d,0xa7}};
    auto* services = hostApiServices(player);
    auto* factory = services ? services->service_getServiceByGuid(skinApi) : nullptr;
    auto* api = factory ? static_cast<Dispatchable*>(factory->getInterface(FALSE)) : nullptr;
    if (api) {
        auto load = [&](const wchar_t* part, const wchar_t* state = L"") {
            wchar_t name[96];
            swprintf(name, 96, L"wasabi.scrollbar.vertical.%ls%ls", part, state);
            return loadBitmap(api, name);
        };
        auto states = [&](const wchar_t* part) {
            return wasabi::ScrollBar::Skin::States{load(part), load(part,L".pressed"), load(part,L".hover")};
        };
        skin.scroll.up = states(L"left");
        skin.scroll.down = states(L"right");
        skin.scroll.thumb = states(L"button");
        skin.scroll.top = load(L"background.top");
        skin.scroll.middle = load(L"background.middle");
        skin.scroll.bottom = load(L"background.bottom");
        factory->releaseInterface(api);
    }
    area.setSkin(std::move(skin));
}

} // namespace tangerine
