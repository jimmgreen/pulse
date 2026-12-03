#include "match_kernel.h"
#ifdef PROBE_V2
#include "guard_v2.h"
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <cwctype>
#include <random>
#include <string>
#include <vector>

using namespace pulse::match_experiment;
using View = std::wstring_view;
struct Pattern {
    std::wstring p;
    bool exact;
    std::vector<wint_t> lower;
    std::array<Fold, 128> ascii{};
    Pattern(View s, bool e) : p(s), exact(e) {
        for (auto c : p) lower.push_back(towlower(c));
        for (size_t i = 0; i < ascii.size(); ++i) ascii[i] = towlower(static_cast<wint_t>(i));
    }
};
size_t Baseline(View h, const Pattern& t) {
    auto it = h.end();
    if (t.exact) it = std::search(h.begin(), h.end(), t.p.begin(), t.p.end());
    else it = std::search(h.begin(), h.end(), t.lower.begin(), t.lower.end(), [&](wchar_t a, wint_t b) {
        return (a < t.ascii.size() ? t.ascii[a] : towlower(a)) == b;
    });
    return it == h.end() && !t.p.empty() ? miss : static_cast<size_t>(it - h.begin());
}
using Find = size_t (*)(const Code*, size_t, const Code*, size_t, const Fold*);
size_t Native(Find f, View h, const Pattern& t) {
#ifdef PROBE_V2
    return GuardedFind(f, h.data(), h.size(), t.p.data(), t.p.size(), t.exact ? nullptr : t.ascii.data());
#else
    return f(h.data(), h.size(), t.p.data(), t.p.size(), t.exact ? nullptr : t.ascii.data());
#endif
}
size_t Search(unsigned v, View h, const Pattern& t) {
    if (!v) return Baseline(h, t);
    auto r = Native(v == 1 ? CppFind : pulse_rs_find, h, t);
    return r == fallback ? Baseline(h, t) : r;
}
int Correctness() {
    std::mt19937 rng(8137);
    static constexpr Code alphabet[]{L'a', L'A', L'k', L'K', L'I', L'i', L'z', 0, 0x0131, 0x0130,
                                     0x212a, 0x0161, 0x61, 0x4eba, 0xd83d, 0xde00, 0xffff};
    for (auto locale : {"C", ".UTF8", "tr-TR"}) {
        if (!std::setlocale(LC_CTYPE, locale)) {
            std::printf("FAIL locale %s unavailable\n", locale);
            return 1;
        }
        size_t count = 0, retries = 0;
        auto check = [&](View h, View p) {
            for (bool exact : {true, false}) {
                Pattern t(p, exact);
                size_t a = Baseline(h, t), b = Native(CppFind, h, t), c = Native(pulse_rs_find, h, t);
                if (b != c || (b != fallback && a != b)) {
                    std::printf("FAIL locale=%s case=%zu exact=%d baseline=%zu cpp=%zu rust=%zu\n",
                                locale, count, exact, a,b,c);
                    return false;
                }
                ++count;
                retries += b == fallback;
            }
            return true;
        };
        if (!check(L"\u212aKent", L"k") || !check(L"X\u0130zzI", L"i") || !check(L"\u0131X",L"Ix")) return 1;
#ifdef PROBE_V2
        for (size_t n : {511,512,514,65536}) for (size_t m : {7,8,16,128,129}) {
            std::wstring p(m,L'A');
            p.back()=L'K';
            for (size_t pos : {size_t(0),size_t(1),size_t(7),size_t(8),size_t(9),n-m}) {
                std::wstring h(n,L'X');
                h.replace(pos,m,p);
                if (!check(h,p)) return 1;
                h[pos+m-1] = 0x212a;
                if (!check(h,p)) return 1;
                h[pos+m-1] = L'k';
                p[m/2] = 0x131;
                if (!check(h,p)) return 1;
                p[m/2] = L'A';
            }
        }
        for (int i=0;i<7000;++i) {
            std::wstring h(512+rng()%600,L'x'),p(8+rng()%20,L'A');
            size_t cap = i%4 == 0 ? std::size(alphabet) : 8;
            for (auto& c:h) c=alphabet[rng()%cap];
            for (auto& c:p) c=alphabet[rng()%8];
            if (i%3) h.replace(rng()%(h.size()-p.size()+1),p.size(),p);
            if (!check(h,p)) return 1;
        }
#endif
        for (int i=0;i<18000;++i) {
            std::wstring h(rng()%90, 0), p(rng()%15, 0);
            const auto cap = i%3 ? std::size(alphabet) : 8;
            for (auto& c:h) c = alphabet[rng()%cap];
            for (auto& c:p) c = alphabet[rng()%cap];
            if (i%4 == 0 && p.size() <= h.size()) p = h.substr(rng()%(h.size()-p.size()+1),p.size());
            if (!check(h,p)) return 1;
        }
        std::printf("PASS locale=%s pairs=%zu raw_fallbacks=%zu Kelvin_to_k=%d capital_dotted_I_to_i=%d\n",
            locale, count,retries,towlower(0x212a)==L'k',towlower(0x130)==L'i');
    }
    return 0;
}
volatile size_t sink;
bool Bench(const char* label, std::wstring h, View p, bool exact) {
    Pattern t(p,exact);
    size_t wanted = Baseline(h,t);
    constexpr size_t calls = 480;
    std::array<std::vector<double>,3> samples;
    for (size_t round=0; round<8; ++round) {
        for (unsigned slot=0;slot<3;++slot) {
            const unsigned v = (slot + static_cast<unsigned>(round))%3;
            const auto start = std::chrono::steady_clock::now();
            size_t sum=0;
            for (size_t r=0;r<calls;++r) sum += Search(v,h,t) ^ r;
            sink = sum;
            const double ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            size_t expected = 0;
            for (size_t r=0;r<calls;++r) expected += wanted ^ r;
            if (sum != expected) return false;
            if (round) {
                samples[v].push_back(ms);
                std::printf("RAW %s round=%zu variant=%c total_ms=%.4f\n",label,round,'A'+v,ms);
            }
        }
    }
    for (auto& x:samples) std::sort(x.begin(),x.end());
    std::printf("MEDIAN %s units=%zu calls=%zu result=%zu A_ms=%.4f B_ms=%.4f C_ms=%.4f\n",
        label,h.size(),calls,wanted,samples[0][3],samples[1][3],samples[2][3]);
    return true;
}
int main(int argc, char** argv) {
    if (argc!=2) return 2;
    if (std::string_view(argv[1])=="--check") return Correctness();
    if (std::string_view(argv[1])!="--bench") return 2;
    std::wstring h;
    while (h.size()<65536) h += L"the common words fill a line of UTF text\n";
    h.resize(65536);
    if (!Bench("ascii-absent-ci",h,L"Project-name-729",false)) return 1;
    h.replace(h.size()-16,16,L"project-name-729");
    if (!Bench("ascii-end-ci",h,L"Project-name-729",false)) return 1;
    if (!Bench("ascii-start-ci",h,L"The",false)) return 1;
#ifdef PROBE_V2
    if (!Bench("ascii-long-start-ci",h,L"The COMMON WORDS",false)) return 1;
#endif
    if (!Bench("ascii-one-absent",h,L"!",true)) return 1;
    std::fill(h.begin(),h.end(),static_cast<Code>(0x4eba));
    if (!Bench("cjk-absent-cs",h,L"\u5341\u5e74\u6811\u6728",true)) return 1;
    if (!Bench("cjk-ci-fallback",h,L"\u5341\u5e74",false)) return 1;
    return 0;
}
