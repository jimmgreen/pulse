#include "preview_host_client.h"
#include <bit>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
using Bytes = std::vector<uint8_t>;
namespace fs = std::filesystem;
int checks = 0, failures = 0;
int grants = 0;
void Check(bool ok, const char* message) {
    ++checks;
    if (!ok) ++failures;
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << message << '\n';
}
Bytes Text(std::string_view s) { return {s.begin(), s.end()}; }
void Append(Bytes& b, std::initializer_list<uint8_t> values) { b.insert(b.end(), values); }
void Set(Bytes& b, size_t at, unsigned n, uint32_t v, bool be) {
    for (unsigned i = 0; i < n; ++i) b[at + i] = uint8_t(v >> (8 * (be ? n - 1 - i : i)));
}
void Push(Bytes& b, unsigned n, uint32_t v, bool be) {
    const auto pos = b.size(); b.resize(pos + n); Set(b, pos, n, v, be);
}
void Float(Bytes& b, float v, bool be) { Push(b, 4, std::bit_cast<uint32_t>(v), be); }
Bytes Gray(std::initializer_list<uint8_t> values) {
    Bytes out;
    for (const auto v : values) Append(out, {v, v, v, 255});
    return out;
}
const Bytes rb = {0, 0, 255, 255, 255, 0, 0, 255};
Bytes Dpx(bool be, unsigned bits, unsigned packing, unsigned orient) {
    Bytes b(1664);
    std::memcpy(b.data(), be ? "SDPX" : "XPDS", 4);
    Set(b, 4, 4, 1664, be); Set(b, 768, 2, orient, be); Set(b, 770, 2, 1, be);
    Set(b, 772, 4, 1, be); Set(b, 776, 4, 2, be);
    b[800] = 50; b[801] = 2; b[803] = uint8_t(bits);
    Set(b, 804, 2, packing, be); Set(b, 808, 4, 1664, be); Set(b, 812, 4, 1, be);
    for (int row = 0; row < 2; ++row) {
        const bool red = row == ((orient & 2) ? 1 : 0);
        if (bits == 10) Push(b, 4, (red ? 0x3ff00000u : 1023u) << (packing == 1 ? 2 : 0), be);
        else for (int c = 0; c < 3; ++c) Push(b, bits / 8, c == (red ? 0 : 2) ? (1u << bits) - 1 : 0, be);
        b.push_back(0xaa);
    }
    return b;
}
struct Suite {
    fs::path dir;
    pulse_test::Host& host;
    pulse_test::Result r;
    bool Read(const char* name, const Bytes& bytes, unsigned cap) {
        const auto path = dir / name;
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        f.close();
        r = {};
        return bool(f) && host.Request(path.wstring(), r, MAXDWORD, cap);
    }
    void Good(const char* name, const Bytes& bytes, UINT w, UINT h, const Bytes& expected, unsigned cap = 512) {
        const bool received = Read(name, bytes, cap);
        const bool ok = received && r.response.kind == pulse::ipc::PreviewContentKind::Bitmap &&
            r.response.width == w && r.response.height == h && r.response.stride == w * 4 &&
            r.error.empty() && r.pixels == expected;
        if (!ok) std::cout << " received=" << received << " kind=" << int(r.response.kind) << " width=" << r.response.width
            << " height=" << r.response.height << " sample=" << (r.pixels.empty() ? -1 : int(r.pixels[0])) << '\n';
        Check(ok, name);
    }
    void Bad(const char* name, const Bytes& bytes) {
        Check(Read(name, bytes, 512) && r.response.kind != pulse::ipc::PreviewContentKind::Bitmap && r.pixels.empty(), name);
    }
};
void CheckPam(Suite& s) {
    auto gray = Text("P7\r\n# gray\r\nHEIGHT 1\r\nWIDTH 3\r\nMAXVAL 255\r\nDEPTH 1\r\nTUPLTYPE GRAYSCALE\r\nENDHDR\r\n");
    Append(gray, {35, 10, 32});
    s.Good("gray-payload.pam", gray, 3, 1, Gray({35, 10, 32}));
    auto mono = Text("P7\nWIDTH 2\nHEIGHT 1\nDEPTH 1\nMAXVAL 1\nTUPLTYPE BLACKANDWHITE\nENDHDR\n");
    Append(mono, {0, 1});
    s.Good("mono-polarity.pam", mono, 2, 1, Gray({0, 255}));
    auto ga = Text("P7\nWIDTH 2\nHEIGHT 1\nDEPTH 2\nMAXVAL 15\nTUPLTYPE GRAYSCALE_ALPHA\nENDHDR\n");
    Append(ga, {9, 5, 15, 0});
    s.Good("gray-alpha.pam", ga, 2, 1, {51, 51, 51, 85, 0, 0, 0, 0});
    auto rgb = Text("P7\nWIDTH 2\nHEIGHT 1\nDEPTH 3\nMAXVAL 255\nTUPLTYPE RGB\nENDHDR\n");
    Append(rgb, {255, 0, 0, 0, 0, 255});
    s.Good("rgb.pam", rgb, 2, 1, rb);
    auto rgba = Text("P7\nWIDTH 2\nHEIGHT 1\nDEPTH 4\nMAXVAL 65535\nTUPLTYPE RGB_ALPHA\nENDHDR\n");
    Append(rgba, {255, 255, 128, 0, 0, 0, 128, 0, 255, 255, 255, 255, 255, 255, 0, 0});
    s.Good("be16-alpha.pam", rgba, 2, 1, {0, 64, 128, 128, 0, 0, 0, 0});
    rgba.pop_back();
    s.Bad("truncated-alpha.pam", rgba);
    auto untyped = Text("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 4\nMAXVAL 255\nENDHDR\n");
    Append(untyped, {255, 128, 0, 128});
    s.Good("optional-tuple.pam", untyped, 1, 1, {0, 64, 128, 128});
    s.Bad("missing-end.pam", Text("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 1\nMAXVAL 255\nA"));
    s.Bad("wrong-depth.pam", Text("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB\nENDHDR\nabcd"));
    s.Bad("wrong-tuple.pam", Text("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 4\nMAXVAL 255\nTUPLTYPE CMYK\nENDHDR\nabcd"));
    s.Bad("duplicate.pam", Text("P7\nWIDTH 1\nHEIGHT 1\nWIDTH 1\nDEPTH 1\nMAXVAL 255\nENDHDR\nA"));
    s.Bad("invalid-alpha.pam", Text("P7\nWIDTH 1\nHEIGHT 1\nDEPTH 2\nMAXVAL 100\nENDHDR\nAf"));
}
void CheckScaledRows(Suite& s, bool pam) {
    // Leave unselected pixels black so even a one-pixel shift changes the expected output.
    const UINT width = pam ? 1024 : 4096, height = pam ? 512 : 3072;
    const UINT step = pam ? 2 : 32, channels = pam ? 4 : 3;
    auto input = Text(pam ? "P7\nWIDTH 1024\nHEIGHT 512\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n" :
        "P6\n4096 3072\n255\n");
    const size_t start = input.size();
    input.resize(start + size_t(width) * height * channels);
    Bytes expected;
    for (UINT y = step / 2; y < height; y += step) {
        for (UINT x = step / 2; x < width; x += step) {
            auto* pixel = input.data() + start + (size_t(y) * width + x) * channels;
            pixel[0] = 255;
            pixel[1] = static_cast<uint8_t>(x / step);
            pixel[2] = static_cast<uint8_t>(y / step);
            if (pam) pixel[3] = 85;
            const auto color = [pam](uint8_t v) { return pam ? static_cast<uint8_t>((v + 1) / 3) : v; };
            Append(expected, {color(pixel[2]), color(pixel[1]), color(255), static_cast<uint8_t>(pam ? 85 : 255)});
        }
    }
    s.Good(pam ? "dense-alpha.pam" : "sparse-budget.ppm", input, width / step, height / step, expected, width / step);
    Check(s.r.response.source_width == width && s.r.response.source_height == height, "preserved full raster dimensions");
    if (pam) {
        input.pop_back();
        s.Bad("short-last-row.pam", input);
    }
}
}
int main(int argc, char** argv) {
    const auto dir = fs::absolute(fs::path("bench_data") / ("portable-raster-" + std::to_string(GetCurrentProcessId())));
    if (!fs::create_directories(dir)) return 2;
    // No installed optional packs or user configuration should be used by the child.
    SetEnvironmentVariableW(L"LOCALAPPDATA", dir.c_str());
    pulse_test::Host host;
    if (!host.Start()) { std::cerr << "host failed to start\n"; return 2; }
    Suite s{dir, host, {}};
    s.Good("plain.pbm", Text("P1\n# reversed PBM polarity\n3 1\n0 1 0"), 3, 1, Gray({255, 0, 255}));
    s.Good("compact.pbm", Text("P1\n3 1\n010"), 3, 1, Gray({255, 0, 255}));
    s.Good("gray.pgm", Text("P2\n3 1\n7\n0 4 7"), 3, 1, Gray({0, 146, 255}));
    s.Good("plain.pnm", Text("P3\n2 1\n15\n15 0 0 # red\n0 0 15"), 2, 1, rb);
    auto p4 = Text("P4\r\n9 2\r\n"); Append(p4, {0x80,0x80,0x7f,0});
    s.Good("packed.pbm", p4, 9, 2, Gray({0,255,255,255,255,255,255,255,0,255,0,0,0,0,0,0,0,255}));
    auto p5 = Text("P5\n3 1\n65535\n"); Append(p5, {0,0,128,0,255,255});
    s.Good("be16.pgm", p5, 3, 1, Gray({0,128,255}));
    auto p6 = Text("P6\n2 1\n255\n"); Append(p6, {0x23,10,32,0,0,255});
    s.Good("binary-delimiter.ppm", p6, 2, 1, {32,10,35,255,255,0,0,255});
    auto split = Text("P6\n#");
    split.resize((1u << 20) - 9, 'x');
    Append(split, {'\n', '1', ' ', '1', '\n', '2', '5', '5', '\r', '\n', 35, 10, 32});
    s.Good("split-crlf.ppm", split, 1, 1, {32, 10, 35, 255});
    CheckPam(s);
    CheckScaledRows(s, true);
    for (bool be : {false,true}) {
        auto pf = Text(be ? "PF\n1 2\n+2\n" : "PF\n1 2\n-2\n");
        for (float v : {0.f,0.f,.5f,.5f,0.f,0.f}) Float(pf, v, be);
        s.Good(be ? "big.pfm" : "little.pfm", pf, 1, 2, rb);
    }
    auto pf = Text("Pf\n2 1\n-1\n"); Float(pf, .5f, false); Float(pf, 0, false);
    s.Good("linear-gray.pfm", pf, 2, 1, Gray({188,0}));
    s.Good("row-padding-le8.dpx", Dpx(false,8,0,0), 1, 2, rb);
    s.Good("endian-be16.dpx", Dpx(true,16,0,0), 1, 2, rb);
    auto half_dpx = Dpx(true,16,0,0);
    Set(half_dpx, 1664, 2, 0x8000, true);
    s.Good("linear-half-be16.dpx", half_dpx, 1, 2, {0,0,188,255,255,0,0,255});
    auto log_dpx = Dpx(false,10,1,0);
    log_dpx[801] = 1;
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned v = i ? 685 : 95;
        Set(log_dpx,1664 + i * 5,4,((v << 20) | (v << 10) | v) << 2,false);
    }
    s.Good("cineon-reference.dpx", log_dpx, 1, 2, Gray({0,255}));
    s.Good("method-a-be.dpx", Dpx(true,10,1,0), 1, 2, rb);
    s.Good("bottom-up-method-b-le.dpx", Dpx(false,10,2,2), 1, 2, rb);
    if (argc == 2) {
        std::ifstream f(argv[1], std::ios::binary);
        const Bytes encoded{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        s.Good("external-ffmpeg.dpx", encoded, 2, 1, rb);
    }
    Bytes qoi = {'q','o','i','f',0,0,0,2,0,0,0,1,4,0,0xff,255,0,0,128,0xff,0,0,255,255,0,0,0,0,0,0,0,1};
    s.Good("alpha.qoi", qoi, 2, 1, {0,0,128,128,255,0,0,255});
    Bytes tga(18); tga[2]=2;tga[12]=1;tga[14]=2;tga[16]=24;
    Append(tga,{255,0,0,0,0,255});
    s.Good("bottom-up.tga", tga, 1, 2, rb);
    auto rle = tga; rle.resize(18); rle[2] = 10; rle[17] = 0x20;
    Append(rle,{1,0,0,255,255,0,0});
    s.Good("top-down-rle.tga", rle, 1, 2, rb);
    auto stripes = tga; stripes.resize(18); stripes[12] = 64; stripes[14] = 1;
    Bytes purple;
    for (int i = 0; i < 32; ++i) { Append(stripes,{0,0,255,255,0,0}); Append(purple,{128,0,128,255}); }
    s.Good("downsample-stripes.tga", stripes, 32, 1, purple, 32);
    s.Good("mono.wbmp", {0,0,3,1,0xa0}, 3, 1, Gray({255,0,255}));
    s.Bad("truncated.ppm", Text("P6\n10 2\n255\nabc"));
    s.Bad("too-many.pgm", Text("P5\n65535 65535\n255\n"));
    s.Bad("invalid-value.pnm", Text("P3\n1 1\n7\n8 0 0"));
    s.Bad("invalid-scale.pfm", Text("Pf\n1 1\n-1junk\n1234"));
    s.Bad("double-sign.pfm", Text("Pf\n1 1\n+-1\n1234"));
    s.Bad("short.wbmp", {0,0,3,2,0xff});
    auto bad_dpx = Dpx(true,16,0,0); bad_dpx.pop_back(); s.Bad("truncated.dpx", bad_dpx);
    bad_dpx = Dpx(true,16,0,0); Set(bad_dpx,806,2,1,true); s.Bad("compressed.dpx", bad_dpx);
    bad_dpx = Dpx(false,8,0,0); bad_dpx[800]=51; s.Bad("rgba-not-implemented.dpx", bad_dpx);
    qoi.pop_back(); s.Bad("truncated.qoi", qoi);
    host.SetBudgeted(true);
    host.SetBudgetGrantHook([](HANDLE) { ++grants; });
    auto long_p = Text("P5\n1024 1\n255\n"); long_p.resize(long_p.size() + 1024, 0x5a);
    Bytes scaled(128 * 4, 0x5a); for (size_t i=3;i<scaled.size();i+=4) scaled[i]=255;
    s.Good("scaled-budget.pgm", long_p, 128, 1, scaled, 128);
    Check(grants > 0 && s.r.response.source_width == 1024 && s.r.response.source_height == 1,
        "host negotiated grid memory and retained original dimensions");
    // Keep enough for the ordinary grid grant but not a 3000x3000 full Wuffs bitmap.
    auto& budget = pulse::preview::SharedDecodeMemoryBudget();
    pulse::preview::DecodeMemoryBudget::Lease held;
    const bool held_room = budget.Limit() >= (36ull << 20) && budget.Reserve(held, budget.Limit() - (36ull << 20), false);
    CheckScaledRows(s, false);
    Bytes big = {0,0,0x97,0x38,0x97,0x38};
    big.resize(big.size() + 375u * 3000u, 0xff);
    const int before = grants;
    Check(held_room && s.Read("limited.wbmp", big, 128) && grants > before && s.r.error == L"decode-memory-budget" &&
        s.r.pixels.empty(), "host refuses full Wuffs decode when the second memory grant is denied");
    held.Reset();
    Bytes white(128 * 128 * 4, 255);
    s.Good("recovered.wbmp", big, 128, 128, white, 128);
    host.Stop();
    std::error_code ec;
    fs::remove_all(dir, ec);
    Check(!ec, "clean fixtures");
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
