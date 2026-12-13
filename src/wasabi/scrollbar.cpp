#include "scrollbar.hpp"

#include <algorithm>

namespace tangerine::wasabi {
namespace {
void fill(HDC dc, RECT rect, COLORREF color) {
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

// Stretch the shaft of a proportional thumb, leaving the caps and grip
// at the skin's scale. All source coordinates are local to the element.
void draw(HDC dc, const Bitmap& bitmap, RECT rect, bool thumb = false) {
    const int w = rect.right-rect.left, h = rect.bottom-rect.top;
    if (w <= 0 || h <= 0 || !bitmap.image) return;
    HDC source = CreateCompatibleDC(dc);
    auto previous = SelectObject(source, bitmap.image.get());
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, BYTE(bitmap.alpha ? AC_SRC_ALPHA : 0)};
    auto band = [&](int y, int end, int top, int bottom) {
        if (end > y && bottom > top)
            GdiAlphaBlend(dc, rect.left, rect.top+y, w, end-y, source, 0, top, bitmap.width, bottom-top, blend);
    };
    int length = bitmap.height;
    if (thumb && length >= 7 && h > MulDiv(length, w, bitmap.width)) {
        int cap = std::min(3, length/5), grip = std::min(bitmap.width, (length-2*cap)/2);
        int edge = MulDiv(cap, w, bitmap.width), center = MulDiv(grip, w, bitmap.width);
        int mid = (length-grip)/2, offset = (h-center)/2;
        band(0, edge, 0, cap);
        band(edge, offset, cap, mid);
        band(offset, offset+center, mid, mid+grip);
        band(offset+center, h-edge, mid+grip, length-cap);
        band(h-edge, h, length-cap, length);
    } else band(0, h, 0, length);
    SelectObject(source, previous);
    DeleteDC(source);
}
}

int ScrollBar::width(UINT dpi) const {
    return MulDiv(skin.up[0].width ? skin.up[0].width : 16, dpi, 96);
}

void ScrollBar::layout(RECT bounds, int extent, int page) {
    bounds_ = bounds;
    page_ = page;
    maximum_ = std::max(0, extent-page);
    int height = bounds.bottom-bounds.top, width = bounds.right-bounds.left;
    const auto& button = skin.up[0];
    arrow_ = std::min(height/3, button.width ? MulDiv(button.height,width,button.width) : width);
    int track = height-2*arrow_;
    int minimum = skin.thumb[0].width ? MulDiv(skin.thumb[0].height,width,skin.thumb[0].width) : width;
    int thumb = maximum_ ? std::min(track, std::max(minimum, MulDiv(track,page,extent))) : track;
    travel_ = track-thumb;
    setPosition(position_);
}

void ScrollBar::setPosition(int position) {
    position_ = std::clamp(position, 0, maximum_);
    int top = bounds_.top+arrow_+(maximum_ ? MulDiv(travel_, position_, maximum_) : 0);
    thumb_ = {bounds_.left, top, bounds_.right, top+bounds_.bottom-bounds_.top-2*arrow_-travel_};
}

ScrollBar::Part ScrollBar::hit(POINT pt) const {
    if (!visible() || !PtInRect(&bounds_, pt)) return Part::none;
    if (pt.y < bounds_.top+arrow_) return Part::up;
    if (pt.y < thumb_.top) return Part::before;
    if (pt.y < thumb_.bottom) return Part::thumb;
    if (pt.y < bounds_.bottom-arrow_) return Part::after;
    return Part::down;
}

bool ScrollBar::press(POINT pt) {
    pointer_ = pt;
    pressed_ = hover_ = hit(pt);
    grab_ = pt.y-thumb_.top;
    repeat();
    return pressed_ != Part::none;
}

void ScrollBar::move(POINT pt) {
    pointer_ = pt;
    if (dragging() && travel_) {
        int offset = std::clamp(int(pt.y-bounds_.top)-arrow_-grab_, 0, travel_);
        setPosition(MulDiv(offset, maximum_, travel_));
    }
    hover_ = hit(pt);
}

void ScrollBar::repeat() {
    if (hit(pointer_) != pressed_) return;
    switch (pressed_) {
    case Part::up: setPosition(position_-1); break;
    case Part::down: setPosition(position_+1); break;
    case Part::before: setPosition(position_-page_); break;
    case Part::after: setPosition(position_+page_); break;
    default: break;
    }
}

void ScrollBar::release() {
    pressed_ = Part::none;
    hover_ = hit(pointer_);
}

void ScrollBar::paint(HDC dc) const {
    if (!visible()) return;
    auto l = bounds_.left, r = bounds_.right, t = bounds_.top, b = bounds_.bottom;
    auto cap = [&](const Bitmap& bitmap) {
        return bitmap.width ? std::min<int>((b-t)/2, MulDiv(bitmap.height,r-l,bitmap.width)) : 0;
    };
    fill(dc, bounds_, skin.track);
    draw(dc, skin.top, {l,t,r,t+cap(skin.top)});
    draw(dc, skin.middle, {l,t+cap(skin.top),r,b-cap(skin.bottom)});
    draw(dc, skin.bottom, {l,b-cap(skin.bottom),r,b});
    auto button = [&](Part part, const Skin::States& states, RECT rect) {
        bool down = pressed_ == part && (dragging() || hover_ == part);
        unsigned state = down ? 1 : hover_ == part ? 2 : 0;
        const auto& bitmap = states[state].image ? states[state] : states[0];
        if (bitmap.image) {
            draw(dc, bitmap, rect, part == Part::thumb);
        } else {
            // Classic skins have a palette rather than Wasabi bitmaps.
            InflateRect(&rect, -1, -1);
            if (part == Part::thumb) fill(dc, rect, skin.ink);
            else {
                int x = (l+r)/2, y = (rect.top+rect.bottom)/2+down, size = (r-l)/4;
                for (int i = 0; i <= size; ++i) {
                    int row = y+(part == Part::up ? 1 : -1)*(i-size/2);
                    fill(dc, {x-i,row,x+i+1,row+1}, skin.ink);
                }
            }
        }
    };
    button(Part::up, skin.up, {l,t,r,t+arrow_});
    button(Part::down, skin.down, {l,b-arrow_,r,b});
    button(Part::thumb, skin.thumb, thumb_);
}

} // namespace tangerine::wasabi
