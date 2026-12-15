#include <fstream>
#include "../preview_host/folder_thumbnail.h"
#include <objidl.h>
#include <gdiplus.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <chrono>

namespace fs = std::filesystem;
namespace {
int failures = 0;
void Check(bool condition, const char* label) {
    std::cout << (condition ? "[PASS] " : "[FAIL] ") << label << '\n'; if (!condition) ++failures;
}
void Fixture(const fs::path& file, int variant, int width = 160, int height = 160, bool stripes = false) {
    BITMAPFILEHEADER header{}; header.bfType=0x4d42; header.bfOffBits=sizeof(header)+sizeof(BITMAPINFOHEADER);
    header.bfSize=header.bfOffBits+width*height*4;
    BITMAPINFOHEADER info{}; info.biSize=sizeof(info); info.biWidth=width; info.biHeight=-height;
    info.biPlanes=1; info.biBitCount=32; info.biCompression=BI_RGB;
    std::vector<uint8_t> bytes(width*height*4);
    for (int y=0; y<height; ++y) for (int x=0; x<width; ++x) {
        const size_t i=size_t(y*width+x)*4;
        if (stripes) {
            bytes[i] = 24;
            bytes[i+1] = y >= height * 3 / 4 ? 208 : 38;
            bytes[i+2] = y < height / 4 ? 235 : 38;
            bytes[i+3] = 255;
            continue;
        }
        const bool disk=(x-110)*(x-110)+(y-38)*(y-38)<225;
        bytes[i]=disk?60:static_cast<uint8_t>(variant==0?180-y/2:60+x/2);
        bytes[i+1]=disk?220:static_cast<uint8_t>(variant==1?170:80+y/2);
        bytes[i+2]=disk?250:static_cast<uint8_t>(variant==2?210:40+x/3);
        bytes[i+3]=255;
    }
    std::ofstream stream(file,std::ios::binary|std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(&header),sizeof(header));
    stream.write(reinterpret_cast<const char*>(&info),sizeof(info));
    stream.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
}
bool SavePng(const fs::path& file,std::vector<uint8_t>& pixels,UINT size) {
    UINT count=0, bytes=0; Gdiplus::GetImageEncodersSize(&count,&bytes);
    std::vector<uint8_t> buffer(bytes); auto* codecs=reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    Gdiplus::GetImageEncoders(count,bytes,codecs);
    Gdiplus::Bitmap image(static_cast<INT>(size),static_cast<INT>(size),static_cast<INT>(size*4),PixelFormat32bppPARGB,pixels.data());
    for (UINT i=0; i<count; ++i) if (wcscmp(codecs[i].MimeType,L"image/png")==0) return image.Save(file.c_str(),&codecs[i].Clsid)==Gdiplus::Ok;
    return false;
}
}
int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    if (argc == 3 && (std::wstring(argv[1]) == L"--trace-once" || std::wstring(argv[1]) == L"--trace-force-once")) {
        const fs::path cache = fs::absolute(L"bench_data/folder_thumbnail_direct") /
            (L"trace_cache_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()));
        SetEnvironmentVariableW(L"LOCALAPPDATA", cache.c_str());
        const bool force = std::wstring(argv[1]) == L"--trace-force-once";
        for (int run = 0; run < 2; ++run) {
            UINT w = 0, h = 0, stride = 0; std::vector<uint8_t> pixels;
            const auto begin = std::chrono::steady_clock::now();
            const bool ok = pulse::preview::DecodeFolderThumbnail(argv[2], 256, pixels, w, h, stride, false, force);
            const DWORD error = GetLastError();
            std::cout << "[TRACE] run=" << run << " ok=" << ok << " error=" << error << " ms="
                << std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count() << '\n';
            if (!ok) ++failures;
        }
        CoUninitialize(); return failures ? 1 : 0;
    }
    if (argc == 3 && std::wstring(argv[1]) == L"--bench") {
        const fs::path root = fs::absolute(L"bench_data/folder_thumbnail_direct/benchmark_cache");
        SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str());
        for (int mode = 0; mode < 3; ++mode) {
            if (mode == 2) SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
            for (int run = 0; run < 10; ++run) {
                UINT w = 0, h = 0, stride = 0; std::vector<uint8_t> pixels;
                const auto begin = std::chrono::steady_clock::now();
                const bool ok = pulse::preview::DecodeFolderThumbnail(argv[2], 256, pixels, w, h, stride, false, mode != 1);
                std::cout << "[BENCH] " << (mode == 0 ? "force-cache" : mode == 1 ? "warm-cache" : "force-no-cache")
                    << " " << run << " " << std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count()
                    << " ms ok=" << ok << '\n';
                if (!ok) ++failures;
            }
        }
        CoUninitialize(); return failures ? 1 : 0;
    }
    Gdiplus::GdiplusStartupInput input; ULONG_PTR token=0; Gdiplus::GdiplusStartup(&token,&input,nullptr);
    const fs::path root=fs::absolute(L"bench_data/folder_thumbnail_direct");
    fs::create_directories(root/L"input"); fs::create_directories(root/L"empty");
    // Cache writes are confined to the generated fixture, never user preferences.
    wchar_t previous[32768]{}; GetEnvironmentVariableW(L"LOCALAPPDATA",previous,32768);
    SetEnvironmentVariableW(L"LOCALAPPDATA",(root/L"cache").c_str());
    for (int i=0; i<3; ++i) { std::error_code ec; fs::remove(root/L"input"/(std::to_wstring(i)+L".bmp"),ec); }
    UINT w=0,h=0,stride=0; std::vector<uint8_t> pixels, prior;
    const auto decode=[&](bool single=false,bool force=false) {return pulse::preview::DecodeFolderThumbnail((root/L"input").wstring(),256,pixels,w,h,stride,single,force);};
    Check(!pulse::preview::DecodeFolderThumbnail((root/L"empty").wstring(),256,pixels,w,h,stride),"empty uses ordinary folder icon");
    Check(!pulse::preview::DecodeFolderThumbnail(L"\\\\invalid\\share",256,pixels,w,h,stride),"UNC rejected before probing");
    for (int i=0; i<3; ++i) {
        Fixture(root/L"input"/(std::to_wstring(i)+L".bmp"),i);
        const auto begin=std::chrono::steady_clock::now();
        Check(decode(),"real WIC content renders");
        std::cout<<"[TIME] "<<i+1<<" cards "<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count()<<" ms\n";
        Check(w==256&&h==256&&stride==1024&&pixels.size()==256*256*4,"complete square PBGRA output");
        Check(pixels.size()==256*256*4&&pixels[3]==0&&pixels[(255*256+255)*4+3]==0,"transparent canvas corners");
        Check(prior.empty()||pixels!=prior,"adding an image changes the fan");
        Check(SavePng(root/(L"fan_"+std::to_wstring(i+1)+L".png"),pixels,256),"render fixture saved");
        prior=pixels;
    }
    auto begin=std::chrono::steady_clock::now(); Check(decode()&&pixels==prior,"warm cache exactly preserves pixels");
    std::cout<<"[TIME] warm "<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count()<<" ms\n";
    Check(decode(true)&&pixels!=prior,"single flag applies at high DPI");
    Check(SavePng(root/L"single.png",pixels,256),"single fixture saved");
    {
        const auto card=[&](const fs::path& folder){return pulse::preview::DecodeFolderThumbnail(folder.wstring(),256,pixels,w,h,stride,false,false,true);};
        Check(card(root/L"input")&&w==256&&h==256&&pixels.size()==256*256*4&&pixels!=prior,"card style renders a cover card");
        Check(pixels.size()==256*256*4&&pixels[(20*256+128)*4+3]==255&&pixels[(200*256+128)*4+3]==255&&
              pixels[(206*256+128)*4+3]==255&&pixels[(230*256+20)*4+3]==255&&pixels[(230*256+200)*4+3]==0,
              "card packs the cover above and its blurred flap below");
        Check(SavePng(root/L"card.png",pixels,256),"card fixture saved");
        fs::create_directories(root/L"texts"); { std::ofstream(root/L"texts"/L"notes.txt")<<"text"; }
        Check(!card(root/L"texts"),"card style without a picture leaves the tinted card to the UI");
        // 封面图片: the chosen picture instead of the first one, wherever it lives.
        const std::vector<uint8_t> first_cover=[&]{card(root/L"input");return pixels;}();
        const auto covered=[&](const fs::path& folder,const fs::path& picture){
            return pulse::preview::DecodeFolderThumbnail(folder.wstring(),256,pixels,w,h,stride,false,false,true,picture.wstring());};
        Check(covered(root/L"input",root/L"input"/L"2.bmp")&&pixels.size()==256*256*4&&pixels!=first_cover,
              "a chosen cover replaces the folder's first picture");
        const std::vector<uint8_t> chosen=pixels;
        Check(covered(root/L"texts",root/L"input"/L"2.bmp")&&pixels==chosen,
              "a chosen cover may live outside the folder");
        Check(card(root/L"input")&&pixels==first_cover,"the plain card keeps its own cache entry");
        Check(!covered(root/L"input",root/L"input"/L"missing.bmp"),"a missing cover falls back to the UI's card");
        Check(!covered(root/L"texts",root/L"texts"/L"notes.txt"),"a non-picture cover falls back to the UI's card");
        Check(decode(true)&&!pixels.empty(),"card requests keep the classic composites apart");
    }
    {
        const auto album = root/L"portrait-album";
        fs::create_directories(album);
        const auto decode_cover = [&](UINT cap, bool accept_portrait, bool force) {
            return pulse::preview::DecodeFolderThumbnail(album.wstring(), cap, pixels, w, h, stride,
                false, force, true, {}, accept_portrait);
        };
        for (const auto [width, height] : {std::pair{90,160}, std::pair{120,160}, std::pair{45,160}}) {
            Fixture(album/L"cover.bmp", 0, width, height, true);
            for (const UINT cap : {32u, 97u, 256u, 512u}) {
                const bool okay = decode_cover(cap, true, true);
                Check(okay && w == cap && h == cap-1 && stride == cap*4 && pixels.size() == size_t(stride) * h,
                      "portrait atlas fits the bitmap transport at every tested size");
                if (!okay || w != cap || h != cap-1) continue;
                const UINT rows = (cap*4+2)/5, x = cap/2;
                const auto px = [&](UINT x, UINT y, int channel) { return pixels[size_t(y)*stride+4*x+channel]; };
                Check(px(x, rows/5, 2) > 200 && px(x, rows*82/100, 1) > 175 &&
                      px(0, rows/2, 3) == 0 && px(cap-1, rows/2, 3) == 0,
                      "both ends of the image survive; the foreground has transparent sides");
                const auto staged = pixels;
                Check(decode_cover(cap, true, false) && h == cap-1 && pixels == staged,
                      "warm disk cache returns identical portrait pixels and dimensions");
                Check(decode_cover(cap, false, true) && h == cap && pixels.size() == size_t(stride)*h,
                      "legacy consumer still receives its existing square atlas");
            }
        }
        Fixture(album/L"cover.bmp", 0, 160, 90, true);
        Check(decode_cover(256, false, true), "legacy landscape renders");
        const auto legacy = pixels;
        Check(decode_cover(256, true, true) && h == 256 && pixels == legacy,
              "landscape card output stays pixel-identical");
        Fixture(album/L"cover.bmp", 0, 160, 160, true);
        Check(decode_cover(256, true, true) && h == 256, "square sources stay on the old cover route");
    }
    Fixture(root/L"input"/L"0.bmp",2);
    Check(decode()&&pixels!=prior,"child write invalidates persisted composite");
    prior=pixels; Check(decode(false,true)&&pixels==prior,"explicit refresh preserves deterministic rendering");
#ifdef PULSE_FOLDER_THUMBNAIL_TESTING
    fs::create_directories(root/L"budget");
    for (int i=0; i<3; ++i) Fixture(root/L"budget"/(std::to_wstring(i)+L".bmp"),i);
    const auto budget_decode=[&](bool force=false) {
        return pulse::preview::DecodeFolderThumbnail((root/L"budget").wstring(),256,pixels,w,h,stride,false,force);
    };
    pulse::preview::SetFolderThumbnailBudgetForTest(0);
    Check(!budget_decode(true) && GetLastError()==ERROR_TIMEOUT && pixels.empty() && !w,
        "enumeration budget exhaustion is transient and emits no bitmap");
    pulse::preview::SetFolderThumbnailBudgetForTest(450);
    Check(budget_decode(),"budget exhaustion did not persist a negative cache entry");
    prior=pixels;
    pulse::preview::SetFolderThumbnailBudgetForTest(450,1);
    Check(!budget_decode(true) && GetLastError()==ERROR_TIMEOUT && pixels.empty() && !w,
        "budget exhaustion after first card never emits partial success");
    pulse::preview::SetFolderThumbnailBudgetForTest(450);
    Check(budget_decode() && pixels==prior,"partial attempt preserves previously complete cache entry");
    SetLastError(ERROR_TIMEOUT);
    Check(!pulse::preview::DecodeFolderThumbnail((root/L"empty").wstring(),256,pixels,w,h,stride) &&
        GetLastError()!=ERROR_TIMEOUT,"ordinary empty result clears a previous timeout status");
#endif
    SetEnvironmentVariableW(L"LOCALAPPDATA",previous[0]?previous:nullptr);
    Gdiplus::GdiplusShutdown(token); CoUninitialize();
    std::cout<<"Failures: "<<failures<<'\n'; return failures?1:0;
}

