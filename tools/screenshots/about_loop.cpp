#include "capture_host.hpp"
#include "../../src/media/credits/title.hpp"
#include <algorithm>
#include <iostream>

namespace capture {
using namespace tangerine::credits;
namespace {
constexpr int width=720, height=464, frames=666;
constexpr int left=15, top=86, sceneWidth=690, sceneHeight=302;

void readPixels(const Path& path, void* pixels, size_t count) {
    std::ifstream input(path,std::ios::binary);
    if (!input.read(static_cast<char*>(pixels),count*4) || input.peek()!=EOF)
        throw std::runtime_error("Wrong pixel count in "+pathText(path));
}

double step(const Pixels& previous,const Pixels& current) {
    double sum=0;
    for (size_t i=0;i<current.size();++i)
        for (int shift:{0,8,16})
            sum+=std::abs(int(previous[i]>>shift&255)-int(current[i]>>shift&255));
    return sum/(3*sceneWidth*sceneHeight);
}
} // namespace

void renderAboutLoop(const Path& run) {
    Pixels art(Title::width*Title::height), scene;
    readPixels(run/L"title.bgr",art.data(),art.size());
    Title title(std::move(art));
    BITMAPINFO src{}, dst{};
    src.bmiHeader={sizeof(BITMAPINFOHEADER),Title::width,-Title::height,1,32,BI_RGB};
    dst.bmiHeader={sizeof(BITMAPINFOHEADER),width,-height,1,32,BI_RGB};
    void* data=nullptr;
    auto dc=CreateCompatibleDC(nullptr);
    auto bitmap=CreateDIBSection(dc,&dst,DIB_RGB_COLORS,&data,nullptr,0);
    if (!dc || !bitmap || !SelectObject(dc,bitmap) || !SetStretchBltMode(dc,HALFTONE) ||
        !SetBrushOrgEx(dc,0,0,nullptr)) winError("Set up About frame");
    auto pixels=static_cast<uint32_t*>(data);
    readPixels(run/L"window.bgr",pixels,width*(height-1));
    std::fill_n(pixels+width*(height-1),width,0);
    std::ofstream out(run/L"frames.bgr",std::ios::binary);
    out.exceptions(std::ios::badbit|std::ios::failbit);
    Pixels first, previous, current;
    double total=0, maximum=0;
    for (int index=0;index<frames;++index) {
        title.drawLoop(scene,double(index)/frames,sceneWidth);
        if (StretchDIBits(dc,left,top,sceneWidth,sceneHeight,0,0,Title::width,Title::height,
                          scene.data(),&src,DIB_RGB_COLORS,SRCCOPY)<=0 || !GdiFlush())
            winError("Draw About scene");
        current.assign(pixels,pixels+width*height);
        if (!index) first=current;
        else {
            double change=step(previous,current);
            total+=change;
            maximum=std::max(maximum,change);
        }
        out.write(static_cast<char*>(data),width*height*4);
        previous.swap(current);
    }
    out.close();
    DeleteDC(dc);
    DeleteObject(bitmap);
    // Compare the actual last-to-first step, not a duplicate sample at phase 1.
    double seam=step(previous,first);
    std::cout<<"About RGB step: seam "<<seam<<", mean "<<total/(frames-1)<<", max "<<maximum<<'\n';
    if (!seam || seam>maximum) throw std::runtime_error("Discontinuous About loop.");
}
} // namespace capture
