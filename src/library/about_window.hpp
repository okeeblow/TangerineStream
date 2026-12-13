#pragma once

#include "ui/skinned_tool_frame.hpp"
#include "wasabi/textarea.hpp"
#include <memory>

namespace tangerine {

class AboutWindow {
public:
    AboutWindow();
    ~AboutWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library);

private:
    struct Animation;
    std::unique_ptr<Animation> animation_;
    SkinnedToolFrame window_;
    wasabi::TextArea history_;
    HWND player_ = nullptr;
    const HostLibrary* library_ = nullptr;
    HINSTANCE module_ = nullptr;

    static INT_PTR CALLBACK dialog(HWND form, UINT msg, WPARAM w, LPARAM l);
    void layout();
    void selectPage();
};

} // namespace tangerine
