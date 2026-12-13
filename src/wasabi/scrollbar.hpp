#pragma once

#include <windows.h>
#include <array>
#include <memory>

namespace tangerine::wasabi {

struct Bitmap {
    struct Delete { void operator()(HBITMAP image) const { DeleteObject(image); } };
    std::unique_ptr<std::remove_pointer_t<HBITMAP>, Delete> image;
    int width = 0, height = 0;
    bool alpha = false;
};

// Vertical Wasabi scrollbar. Position, extent and page are all in the
// owner's units (wrapped lines for a text area), not fractions of 65535.
class ScrollBar {
public:
    struct Skin {
        using States = std::array<Bitmap, 3>; // normal, pressed, hover
        States up, down, thumb;
        Bitmap top, middle, bottom;
        COLORREF track = GetSysColor(COLOR_3DFACE), ink = GetSysColor(COLOR_BTNTEXT);
    } skin;

    int width(UINT dpi) const;
    void layout(RECT bounds, int extent, int page);
    void setPosition(int position);
    int getPosition() const { return position_; }
    bool visible() const { return maximum_ > 0; }
    bool dragging() const { return pressed_ == Part::thumb; }
    void paint(HDC dc) const;
    bool press(POINT pt);
    void move(POINT pt);
    void repeat();
    void release();

private:
    enum class Part { none, up, before, thumb, after, down };
    Part hit(POINT pt) const;
    RECT bounds_{}, thumb_{};
    int arrow_ = 0, travel_ = 0, page_ = 0, maximum_ = 0, position_ = 0, grab_ = 0;
    POINT pointer_{};
    Part hover_ = Part::none, pressed_ = Part::none;
};

} // namespace tangerine::wasabi
