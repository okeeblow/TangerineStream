#include "library/about_window.hpp"
#include "host/flight_meter.hpp"
#include "media/credits/flight.hpp"
#include "media/credits/title.hpp"
#include "resources/resources.h"
#include "tangerine_product.h"

#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace tangerine {
namespace {
using namespace credits;
using Microsoft::WRL::ComPtr;
enum class Page { about, credits, history };
constexpr const wchar_t* pages[] = {L"About", L"Credits", L"Version history"};

std::string_view resource(HINSTANCE module, int id) {
    auto info = FindResourceW(module, MAKEINTRESOURCEW(id), RT_RCDATA);
    auto data = info ? LockResource(LoadResource(module, info)) : nullptr;
    return data ? std::string_view(static_cast<const char*>(data), SizeofResource(module, info)) : std::string_view{};
}

Pixels artwork(HINSTANCE module) {
    auto data = resource(module, IDB_ABOUT);
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> source;
    UINT width = 0, height = 0;
    Pixels pixels(Title::width*Title::height);
    if (data.empty() ||
        FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(data.data())), DWORD(data.size()))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height)) ||
        width != Title::width || height != Title::height ||
        FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGR, frame.Get(), &source)) ||
        FAILED(source->CopyPixels(nullptr, width*4, width*height*4, reinterpret_cast<BYTE*>(pixels.data()))))
        throw Error("Could not load the Tangerine Stream logo.");
    return pixels;
}

std::wstring history(HINSTANCE module) {
    std::string lines;
    for (char c : resource(module, IDR_VERSION_HISTORY)) {
        if (c == '\r') continue;
        if (c == '\n') lines += '\r';
        lines += c;
    }
    return wide(lines);
}

// The multiline EDIT repaints its own Windows scrollbar when the text
// scrolls. Give Wasabi the scrollable window and keep the borderless edit
// inside it for wrapping, selection, copying and keyboard navigation.
void syncHistory(HWND pane, HWND text, UINT pageLines = 0) {
    SCROLLINFO info{};
    info.cbSize = sizeof(info);
    info.fMask = SIF_POS;
    info.nPos = int(SendMessageW(text, EM_GETFIRSTVISIBLELINE, 0, 0));
    if (pageLines) {
        info.fMask |= SIF_PAGE | SIF_RANGE;
        info.nPage = pageLines;
        info.nMax = int(SendMessageW(text, EM_GETLINECOUNT, 0, 0))-1;
    }
    bool skinned = MLSkinnedWnd_GetType(pane) == SKINNEDWND_TYPE_SCROLLWND;
    SetScrollInfo(pane, SB_VERT, &info, !skinned);
    if (skinned) MLSkinnedScrollWnd_UpdateBars(pane, TRUE);
}

void layoutHistory(HWND pane, HWND text) {
    RECT area{};
    GetClientRect(pane, &area);
    if (!area.right || !area.bottom) return;
    MoveWindow(text, 0, 0, area.right, area.bottom, FALSE);
    HDC dc = GetDC(text);
    auto font = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(text, WM_GETFONT, 0, 0)));
    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);
    SelectObject(dc, font);
    ReleaseDC(text, dc);
    int inset = MulDiv(4, windowDpi(text), 96);
    int line = std::max(1L, metrics.tmHeight);
    int lines = std::max(1, (int(area.bottom)-2*inset)/line);
    RECT format{inset, inset, std::max<LONG>(inset+1, area.right-inset), inset+lines*line};
    SendMessageW(text, EM_SETRECT, 0, reinterpret_cast<LPARAM>(&format));
    syncHistory(pane, text, lines);
}

LRESULT CALLBACK historyProc(HWND pane, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
    auto text = reinterpret_cast<HWND>(data);
    switch (msg) {
    case WM_GETTEXT: case WM_GETTEXTLENGTH:
        return SendMessageW(text, msg, w, l);
    case WM_CTLCOLORSTATIC:
        return SendMessageW(GetParent(pane), msg, w, l);
    case WM_ML_IPC:
        if (l != ML_IPC_SKINNEDWND_SKINUPDATED) break;
        [[fallthrough]];
    case WM_SIZE:
        layoutHistory(pane, text);
        break;
    case WM_COMMAND:
        if (HIWORD(w) == EN_VSCROLL) syncHistory(pane, text);
        break;
    case WM_VSCROLL:
        if (LOWORD(w) == SB_THUMBTRACK || LOWORD(w) == SB_THUMBPOSITION) {
            auto first = SendMessageW(text, EM_GETFIRSTVISIBLELINE, 0, 0);
            SendMessageW(text, EM_LINESCROLL, 0, HIWORD(w)-first);
        } else {
            SendMessageW(text, msg, w, l);
        }
        syncHistory(pane, text);
        return 0;
    }
    return DefSubclassProc(pane, msg, w, l);
}

void initHistory(HWND pane, const HostLibrary& library, HINSTANCE module) {
    library.skin(pane, SKINNEDWND_TYPE_SCROLLWND, 0);
    auto text = CreateWindowExW(0, WC_EDITW, history(module).c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
        0, 0, 0, 0, pane, nullptr, module, nullptr);
    if (!text || !SetWindowSubclass(pane, historyProc, 1, reinterpret_cast<DWORD_PTR>(text)))
        throw Error("Could not open Version history.");
    SendMessageW(text, WM_SETFONT, SendMessageW(pane, WM_GETFONT, 0, 0), FALSE);
    library.skin(text, SKINNEDWND_TYPE_EDIT, 0);
    MLSkinnedScrollWnd_ShowHorzBar(pane, FALSE);
    layoutHistory(pane, text);
}

int refreshRate(HWND scene) {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (GetMonitorInfoW(MonitorFromWindow(scene, MONITOR_DEFAULTTONEAREST), &monitor) &&
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        return std::max(60, int(mode.dmDisplayFrequency));
    return 60;
}

void paintTabs(HWND tabs, HDC dc) {
    RECT area{};
    GetClientRect(tabs, &area);
    auto brush = reinterpret_cast<HBRUSH>(SendMessageW(GetParent(tabs), WM_CTLCOLORSTATIC,
        reinterpret_cast<WPARAM>(dc), reinterpret_cast<LPARAM>(tabs)));
    FillRect(dc, &area, brush ? brush : GetSysColorBrush(COLOR_BTNFACE));
    auto font = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(tabs, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    int selected = TabCtrl_GetCurSel(tabs);
    const UINT dpi = windowDpi(tabs);
    const COLORREF ink = GetTextColor(dc);
    LOGBRUSH fill{};
    if (!brush || !GetObjectW(brush, sizeof(fill), &fill)) fill.lbColor = GetSysColor(COLOR_BTNFACE);
    auto shade = [&](int weight) {
        auto mix = [&](int a, int b) { return a + (b-a)*weight/100; };
        return CreateSolidBrush(RGB(mix(GetRValue(fill.lbColor), GetRValue(ink)),
                                    mix(GetGValue(fill.lbColor), GetGValue(ink)),
                                    mix(GetBValue(fill.lbColor), GetBValue(ink))));
    };
    auto line = shade(42), inactive = shade(11);
    int thickness = std::max(1, MulDiv(1, dpi, 96));
    RECT rule{0, area.bottom-thickness, area.right, area.bottom};
    FillRect(dc, &rule, line);
    for (int i = 0; i < TabCtrl_GetItemCount(tabs); ++i) {
        RECT tab{};
        TabCtrl_GetItemRect(tabs, i, &tab);
        if (i == 0) tab.left = area.left;
        tab.top = area.top;
        tab.bottom = area.bottom;
        FillRect(dc, &tab, line);
        InflateRect(&tab, -thickness, -thickness);
        if (i == selected) tab.bottom += thickness;
        FillRect(dc, &tab, i == selected && brush ? brush : inactive);
        DrawTextW(dc, pages[i], -1, &tab, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (i == selected && GetFocus() == tabs && !(SendMessageW(tabs, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) {
            int inset = MulDiv(2, dpi, 96);
            InflateRect(&tab, -inset, -inset);
            DrawFocusRect(dc, &tab);
        }
    }
    DeleteObject(line);
    DeleteObject(inactive);
    SelectObject(dc, font);
}

// SysTabControl32 handles selection, arrow keys and accessibility. The Media
// Library SDK has no tab skin, so draw just the strip in the dialog colors.
LRESULT CALLBACK tabProc(HWND tabs, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (msg == WM_ERASEBKGND) return TRUE;
    if (msg == WM_PAINT || msg == WM_PRINTCLIENT || msg == WM_PRINT) {
        PAINTSTRUCT ps{};
        HDC dc = w ? reinterpret_cast<HDC>(w) : BeginPaint(tabs, &ps);
        int saved = SaveDC(dc);
        paintTabs(tabs, dc);
        RestoreDC(dc, saved);
        if (!w) EndPaint(tabs, &ps);
        return 0;
    }
    return DefSubclassProc(tabs, msg, w, l);
}
}

struct AboutWindow::Animation {
    using Clock = std::chrono::steady_clock;
    HWND scene;
    FlightMeter meter;
    Music music;
    std::atomic<Page> page{Page::about};
    std::atomic<Effect> effect{Effect::flare};
    std::atomic<bool> showCredits{true};
    std::atomic<bool> cockpit{true};
    std::atomic<int> rate{60};
    std::mutex mutex;
    Pixels ready, displayed;
    bool pending = false, failed = false;
    HANDLE stop = nullptr;
    std::thread worker;

    Animation(HWND button, HWND player, HINSTANCE module) : scene(button), meter(player) {
        stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop) throw Error("Could not start the About animation.");
        try {
            worker = std::thread([this, module] {
                const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                try { run(module); }
                catch (...) {
                    std::lock_guard lock(mutex);
                    failed = true;
                    InvalidateRect(scene, nullptr, FALSE);
                }
                if (SUCCEEDED(apartment)) CoUninitialize();
            });
        } catch (...) {
            CloseHandle(stop);
            throw;
        }
    }

    ~Animation() {
        SetEvent(stop);
        worker.join();
        CloseHandle(stop);
    }

    void run(HINSTANCE module) {
        Title title(artwork(module));
        ExhaustAudio halo;
        std::unique_ptr<Flight> flight;
        Pixels back;
        // High-resolution timers are optional on older Windows versions.
        constexpr DWORD highResolution = 2;
        std::unique_ptr<void, decltype(&CloseHandle)> timer(
            CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_ALL_ACCESS), CloseHandle);
        double elapsed = 0, cost = 0;
        auto last = Clock::now();
        Page previous = Page::about;
        for (;;) {
            auto start = Clock::now();
            Page current = page;
            if (current == Page::history || !IsWindowVisible(scene) || IsIconic(GetAncestor(scene, GA_ROOT))) {
                if (WaitForSingleObject(stop, 111) != WAIT_TIMEOUT) return;
                last = Clock::now();
                continue;
            }
            double dt = previous == current ? std::chrono::duration<double>(start-last).count() : 0;
            elapsed = previous == current ? elapsed + dt : 0;
            previous = current;
            last = start;
            Music sample;
            {
                std::lock_guard lock(mutex);
                sample = music;
            }
            if (current == Page::about) {
                flight.reset();
                if (sample.playing) halo.advance(sample.bass, sample.treble, dt);
                else halo = {};
                title.draw(back, effect, elapsed, float(halo.thrust()), float(halo.rimHeat()));
            } else {
                halo = {};
                if (!flight) flight = std::make_unique<Flight>();
                flight->draw(back, dt, sample, showCredits, cockpit);
            }
            {
                std::lock_guard lock(mutex);
                ready.swap(back);
                pending = true;
            }
            InvalidateRect(scene, nullptr, FALSE);

            // Spend at most a quarter of a core on frames above the 60 Hz baseline.
            double work = std::chrono::duration<double>(Clock::now()-start).count();
            cost += (work-cost)*.08;
            double period = std::min(1./60, std::max(1./rate.load(), 4*cost));
            double delay = std::max(.0001, period-work);
            LARGE_INTEGER due{};
            due.QuadPart = -LONGLONG(delay*1e7);
            HANDLE events[] = {stop, timer.get()};
            if (timer && SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE)) {
                if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0+1) return;
            } else if (WaitForSingleObject(stop, DWORD(delay*1000+.5)) != WAIT_TIMEOUT) return;
        }
    }

    void paint(const DRAWITEMSTRUCT& item) {
        auto dc = item.hDC;
        RECT rect = item.rcItem;
        // Never send synchronous player messages from the rendering thread:
        // the UI thread joins it when the listener closes the window.
        Music sample = page == Page::history ? Music{} : meter.sample();
        bool error;
        {
            std::lock_guard lock(mutex);
            music = sample;
            if (pending) displayed.swap(ready);
            pending = false;
            error = failed;
        }
        bool main = page == Page::about;
        int width = main ? Title::width : Flight::width, height = main ? Title::height : Flight::height;
        if (!error && displayed.size() == size_t(width*height)) {
            BITMAPINFO bitmap{};
            bitmap.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchDIBits(dc, 0, 0, rect.right, rect.bottom, 0, 0, width, height,
                          displayed.data(), &bitmap, DIB_RGB_COLORS, SRCCOPY);
        } else {
            FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            if (error) {
                SetTextColor(dc, RGB(255,255,255));
                SetBkMode(dc, TRANSPARENT);
                DrawTextW(dc, TS_PRODUCT_NAME_W, -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
            }
        }
        if ((item.itemState & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS) {
            InflateRect(&rect, -2, -2);
            DrawFocusRect(dc, &rect);
        }
    }
};

AboutWindow::AboutWindow() = default;

AboutWindow::~AboutWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void AboutWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library) {
    module_ = module;
    library_ = &library;
    window_.show(player, owner, module, IDD_ABOUT, dialog, reinterpret_cast<LPARAM>(this),
                 L"About " TS_PRODUCT_NAME_W, 576, 370);
    if (!animation_) {
        animation_ = std::make_unique<Animation>(GetDlgItem(window_.form, IDC_ABOUT_SCENE), player, module);
        TabCtrl_SetCurSel(GetDlgItem(window_.form, IDC_ABOUT_TABS), 0);
        selectPage();
    }
    SetTimer(window_.form, 1, 1111, nullptr);
    animation_->rate = refreshRate(window_.form);
}

void AboutWindow::layout() {
    HWND form = window_.form, tabs = GetDlgItem(form, IDC_ABOUT_TABS);
    RECT area{};
    GetClientRect(form, &area);
    auto px = [dpi=windowDpi(form)](int n) { return MulDiv(n, dpi, 96); };
    // The player already frames the client. Use its full width for the strip
    // and give the selected page everything below the tab rule.
    int w = std::max(1, int(area.right));
    int tabHeight = px(28), top = tabHeight+px(2), h = std::max(1, int(area.bottom)-top);
    int tabWidth = std::min(px(111), (w-px(8))/3);
    TabCtrl_SetItemSize(tabs, std::max(1, tabWidth), tabHeight);
    MoveWindow(tabs, 0, 0, w, top, TRUE);
    MoveWindow(GetDlgItem(form, IDC_ABOUT_HISTORY), 0, top, w, h, TRUE);
    bool main = TabCtrl_GetCurSel(tabs) == 0;
    int footer = main ? px(36) : 0, gap = main ? px(8) : 0;
    int available = std::max(1, h-footer-gap);
    int width = main ? Title::width : Flight::width, height = main ? Title::height : Flight::height;
    int cx = std::min(w, MulDiv(available,width,height)), cy = MulDiv(cx,height,width);
    int y = top + (available-cy)/2;
    MoveWindow(GetDlgItem(form, IDC_ABOUT_SCENE), (w-cx)/2, y, cx, cy, TRUE);
    MoveWindow(GetDlgItem(form, IDC_ABOUT_VERSION), 0, y+cy+gap, w, footer, TRUE);
}

void AboutWindow::selectPage() {
    HWND form = window_.form, tabs = GetDlgItem(form, IDC_ABOUT_TABS);
    auto page = static_cast<Page>(TabCtrl_GetCurSel(tabs));
    animation_->page = page;
    if (page == Page::history) animation_->meter.stop();
    auto scene = GetDlgItem(form, IDC_ABOUT_SCENE);
    SetWindowTextW(scene, page == Page::about ? L"Next logo effect" : L"Show or hide credits");
    layout();
    ShowWindow(scene, page == Page::history ? SW_HIDE : SW_SHOW);
    ShowWindow(GetDlgItem(form, IDC_ABOUT_VERSION), page == Page::about ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(form, IDC_ABOUT_HISTORY), page == Page::history ? SW_SHOW : SW_HIDE);
    InvalidateRect(tabs, nullptr, FALSE);
}

INT_PTR CALLBACK AboutWindow::dialog(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<AboutWindow*>(GetWindowLongPtrW(form, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<AboutWindow*>(l);
            self->window_.form = form;
            SetWindowLongPtrW(form, DWLP_USER, l);
            self->library_->skin(form, SKINNEDWND_TYPE_DIALOG, 0);
            self->library_->skin(GetDlgItem(form, IDC_ABOUT_VERSION), SKINNEDWND_TYPE_STATIC, 0);
            initHistory(GetDlgItem(form, IDC_ABOUT_HISTORY), *self->library_, self->module_);
            auto tabs = GetDlgItem(form, IDC_ABOUT_TABS);
            SetWindowSubclass(tabs, tabProc, 1, 0);
            for (auto name : pages) {
                TCITEMW tab{};
                tab.mask = TCIF_TEXT;
                tab.pszText = const_cast<wchar_t*>(name);
                TabCtrl_InsertItem(tabs, TabCtrl_GetItemCount(tabs), &tab);
            }
            SetDlgItemTextW(form, IDC_ABOUT_VERSION, TS_PRODUCT_NAME_W L" " TS_VERSION_STRING
#ifdef _WIN64
                L" (x64)"
#else
                L" (x86)"
#endif
                L"\r\nCopyright \u00a9 2026 COOLTRAINER");
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg == WM_DESTROY) {
            self->animation_.reset();
            KillTimer(form, 1);
        }
        if (msg == WM_NCDESTROY) self->window_.form = self->window_.frame = nullptr;
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            self->window_.hide();
            KillTimer(form, 1);
            self->animation_.reset();
            return TRUE;
        }
        if (!self->animation_) return FALSE;
        auto& animation = *self->animation_;
        if (msg == WM_SIZE || msg == 0x02e3) self->layout();
        if (msg == WM_TIMER && w == 1) {
            if (!IsWindowVisible(form) || IsIconic(GetAncestor(form, GA_ROOT))) animation.meter.stop();
            else animation.rate = refreshRate(form);
        }
        if (msg == WM_SETCURSOR && reinterpret_cast<HWND>(w) == GetDlgItem(form, IDC_ABOUT_SCENE)) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        if (msg == WM_NOTIFY && w == IDC_ABOUT_TABS && reinterpret_cast<NMHDR*>(l)->code == TCN_SELCHANGE)
            self->selectPage();
        if (msg == WM_DRAWITEM && w == IDC_ABOUT_SCENE) {
            animation.paint(*reinterpret_cast<DRAWITEMSTRUCT*>(l));
            return TRUE;
        }
        if (msg == WM_COMMAND && LOWORD(w) == IDC_ABOUT_SCENE &&
            (HIWORD(w) == BN_CLICKED || HIWORD(w) == BN_DOUBLECLICKED)) {
            if (animation.page == Page::about) animation.effect = next(animation.effect);
            else {
                // A double click includes the first BN_CLICKED. Undo its caption toggle.
                animation.showCredits = !animation.showCredits;
                if (HIWORD(w) == BN_DOUBLECLICKED) animation.cockpit = !animation.cockpit;
            }
            return TRUE;
        }
    } catch (const std::exception& error) {
        SetDlgItemTextW(form, IDC_ABOUT_VERSION, wide(error.what()).c_str());
    }
    return FALSE;
}
} // namespace tangerine
