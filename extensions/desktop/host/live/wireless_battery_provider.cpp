// wireless_battery_provider.cpp - Native Win32 HID & XInput wireless peripheral battery provider.
#include "host/live/wireless_battery_provider.h"

#include <setupapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <thread>

namespace pulse::desktop::live {
namespace wireless {
namespace {

constexpr uint16_t kVidRazer = 0x1532;
constexpr uint16_t kVidFlydigi = 0x37D7;
constexpr uint16_t kPidBarracudaYsTech = 0x0550;
constexpr uint16_t kPidBarracudaMacronix = 0x0552;

std::wstring ToLowerCopy(std::wstring_view s) {
    std::wstring out(s);
    for (auto& ch : out) ch = static_cast<wchar_t>(std::towlower(ch));
    return out;
}

bool ContainsInsensitive(std::wstring_view haystack, std::wstring_view needle) {
    if (needle.empty()) return true;
    const std::wstring h = ToLowerCopy(haystack);
    const std::wstring n = ToLowerCopy(needle);
    return h.find(n) != std::wstring::npos;
}

void TrimSpaces(std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && std::iswspace(s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::iswspace(s[b - 1])) --b;
    if (a > 0 || b < s.size()) s = s.substr(a, b - a);
}

void CollapseSpaces(std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    bool prev_space = false;
    for (const wchar_t ch : s) {
        if (std::iswspace(ch)) {
            if (!prev_space && !out.empty()) out.push_back(L' ');
            prev_space = true;
        } else {
            out.push_back(ch);
            prev_space = false;
        }
    }
    TrimSpaces(out);
    s = std::move(out);
}

void ReplaceInsensitive(std::wstring& s, std::wstring_view token) {
    const std::wstring lo_tok = ToLowerCopy(token);
    while (!lo_tok.empty()) {
        const std::wstring lo_s = ToLowerCopy(s);
        const size_t pos = lo_s.find(lo_tok);
        if (pos == std::wstring::npos) break;
        s.erase(pos, lo_tok.size());
    }
}

uint8_t ClassifyProductKind(std::wstring_view name, uint16_t vid, uint16_t pid,
                            uint16_t usage_page, uint16_t usage) noexcept {
    if (vid == kVidRazer) {
        if (pid == kPidBarracudaYsTech || pid == kPidBarracudaMacronix ||
            pid == 0x0532 || pid == 0x0549) {
            return 1; // Headset
        }
    }
    if (vid == kVidFlydigi) return 4; // Gamepad

    const std::wstring lo = ToLowerCopy(name);
    if (lo.find(L"barracuda") != std::wstring::npos || lo.find(L"blackshark") != std::wstring::npos ||
        lo.find(L"kraken") != std::wstring::npos || lo.find(L"nari") != std::wstring::npos ||
        lo.find(L"headset") != std::wstring::npos || lo.find(L"headphone") != std::wstring::npos ||
        lo.find(L"ear") != std::wstring::npos || lo.find(L"audio") != std::wstring::npos ||
        lo.find(L"耳机") != std::wstring::npos) {
        return 1;
    }
    if (lo.find(L"vader") != std::wstring::npos || lo.find(L"apex") != std::wstring::npos ||
        lo.find(L"controller") != std::wstring::npos || lo.find(L"gamepad") != std::wstring::npos ||
        lo.find(L"手柄") != std::wstring::npos ||
        (usage_page == 0x0001 && (usage == 0x0004 || usage == 0x0005))) {
        return 4;
    }
    if (lo.find(L"keyboard") != std::wstring::npos || lo.find(L"blackwidow") != std::wstring::npos ||
        lo.find(L"huntsman") != std::wstring::npos || lo.find(L"deathstalker") != std::wstring::npos ||
        lo.find(L"键盘") != std::wstring::npos ||
        (usage_page == 0x0001 && usage == 0x0006)) {
        return 3;
    }
    if (lo.find(L"basilisk") != std::wstring::npos || lo.find(L"viper") != std::wstring::npos ||
        lo.find(L"deathadder") != std::wstring::npos || lo.find(L"orochi") != std::wstring::npos ||
        lo.find(L"naga") != std::wstring::npos || lo.find(L"cobra") != std::wstring::npos ||
        lo.find(L"mouse") != std::wstring::npos || lo.find(L"鼠标") != std::wstring::npos ||
        (usage_page == 0x0001 && usage == 0x0002)) {
        return 2;
    }
    return 0;
}

const wchar_t* LookupKnownShortName(uint16_t vid, uint16_t pid) noexcept {
    if (vid == kVidRazer) {
        switch (pid) {
        case 0x00B9: return L"Basilisk V3 X";
        case 0x0083: return L"Basilisk X";
        case 0x00AA:
        case 0x00AB: return L"Basilisk V3 Pro";
        case 0x00CB:
        case 0x00CC: return L"Basilisk V3 Pro 35K";
        case 0x0086:
        case 0x0088: return L"Basilisk Ultimate";
        case 0x00A5:
        case 0x00A6: return L"Viper V2 Pro";
        case 0x00C0:
        case 0x00C1: return L"Viper V3 Pro";
        case 0x00B8: return L"Viper V3 HS";
        case 0x00B6:
        case 0x00B7: return L"DeathAdder V3 Pro";
        case 0x00C2:
        case 0x00C3: return L"DeathAdder V3 HS";
        case 0x0094: return L"Orochi V2";
        case 0x008F:
        case 0x0090: return L"Naga Pro";
        case 0x00A7:
        case 0x00A8: return L"Naga V2 Pro";
        case 0x00B4: return L"Naga V2 HS";
        case 0x0550:
        case 0x0552:
        case 0x0532:
        case 0x0549: return L"Barracuda X";
        default: break;
        }
    }
    if (vid == kVidFlydigi) {
        switch (pid) {
        case 0x2401: return L"Vader 5 Pro";
        default: break;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Dynamic Win32 HID / SetupAPI / XInput loader
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct HidAttributes {
    ULONG Size;
    USHORT VendorID;
    USHORT ProductID;
    USHORT VersionNumber;
};

struct HidpCaps {
    USHORT Usage;
    USHORT UsagePage;
    USHORT InputReportByteLength;
    USHORT OutputReportByteLength;
    USHORT FeatureReportByteLength;
    USHORT Reserved[17];
    USHORT NumberLinkCollectionNodes;
    USHORT NumberInputButtonCaps;
    USHORT NumberInputValueCaps;
    USHORT NumberInputDataIndices;
    USHORT NumberOutputButtonCaps;
    USHORT NumberOutputValueCaps;
    USHORT NumberOutputDataIndices;
    USHORT NumberFeatureButtonCaps;
    USHORT NumberFeatureValueCaps;
    USHORT NumberFeatureDataIndices;
};

struct HidpValueCaps {
    USHORT UsagePage;
    UCHAR ReportID;
    BOOLEAN IsAlias;
    USHORT BitField;
    USHORT LinkCollection;
    USHORT LinkUsage;
    USHORT LinkUsagePage;
    BOOLEAN IsRange;
    BOOLEAN IsStringRange;
    BOOLEAN IsDesignatorRange;
    BOOLEAN IsAbsolute;
    BOOLEAN HasNull;
    UCHAR Reserved;
    USHORT BitSize;
    USHORT ReportCount;
    USHORT Reserved2[5];
    ULONG UnitsExp;
    ULONG Units;
    LONG LogicalMin;
    LONG LogicalMax;
    LONG PhysicalMin;
    LONG PhysicalMax;
    union {
        struct {
            USHORT UsageMin;
            USHORT UsageMax;
            USHORT StringMin;
            USHORT StringMax;
            USHORT DesignatorMin;
            USHORT DesignatorMax;
            USHORT DataIndexMin;
            USHORT DataIndexMax;
        } Range;
        struct {
            USHORT Usage;
            USHORT Reserved1;
            USHORT StringIndex;
            USHORT Reserved2;
            USHORT DesignatorIndex;
            USHORT Reserved3;
            USHORT DataIndex;
            USHORT Reserved4;
        } NotRange;
    };
};
#pragma pack(pop)

constexpr LONG kHidpStatusSuccess = 0x00110000L;
constexpr int kHidpFeature = 2;

struct WinApis {
    HMODULE hid = nullptr;
    HMODULE setupapi = nullptr;
    HMODULE xinput = nullptr;

    void(WINAPI* HidD_GetHidGuid)(GUID*) = nullptr;
    BOOLEAN(WINAPI* HidD_GetAttributes)(HANDLE, HidAttributes*) = nullptr;
    BOOLEAN(WINAPI* HidD_GetPreparsedData)(HANDLE, void**) = nullptr;
    BOOLEAN(WINAPI* HidD_FreePreparsedData)(void*) = nullptr;
    LONG(WINAPI* HidP_GetCaps)(void*, HidpCaps*) = nullptr;
    LONG(WINAPI* HidP_GetValueCaps)(int, HidpValueCaps*, USHORT*, void*) = nullptr;
    LONG(WINAPI* HidP_GetUsageValue)(int, USHORT, USHORT, USHORT, ULONG*, void*, PCHAR, ULONG) = nullptr;
    BOOLEAN(WINAPI* HidD_GetProductString)(HANDLE, PVOID, ULONG) = nullptr;
    BOOLEAN(WINAPI* HidD_SetFeature)(HANDLE, PVOID, ULONG) = nullptr;
    BOOLEAN(WINAPI* HidD_GetFeature)(HANDLE, PVOID, ULONG) = nullptr;
    BOOLEAN(WINAPI* HidD_GetInputReport)(HANDLE, PVOID, ULONG) = nullptr;

    HDEVINFO(WINAPI* SetupDiGetClassDevsW)(const GUID*, PCWSTR, HWND, DWORD) = nullptr;
    BOOL(WINAPI* SetupDiEnumDeviceInterfaces)(HDEVINFO, PSP_DEVINFO_DATA, const GUID*, DWORD, PSP_DEVICE_INTERFACE_DATA) = nullptr;
    BOOL(WINAPI* SetupDiGetDeviceInterfaceDetailW)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, PDWORD, PSP_DEVINFO_DATA) = nullptr;
    BOOL(WINAPI* SetupDiDestroyDeviceInfoList)(HDEVINFO) = nullptr;

    struct XInputBatteryInfo {
        BYTE BatteryType;
        BYTE BatteryLevel;
    };
    DWORD(WINAPI* XInputGetBatteryInformation)(DWORD, BYTE, XInputBatteryInfo*) = nullptr;

    bool Init() noexcept {
        if (!hid) hid = LoadLibraryW(L"hid.dll");
        if (!setupapi) setupapi = LoadLibraryW(L"setupapi.dll");
        if (!xinput) {
            xinput = LoadLibraryW(L"xinput1_4.dll");
            if (!xinput) xinput = LoadLibraryW(L"xinput9_1_0.dll");
        }
        if (!hid || !setupapi) return false;

        auto load = [](HMODULE m, const char* name, auto& fn) {
            if (!fn) fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(m, name));
        };
        load(hid, "HidD_GetHidGuid", HidD_GetHidGuid);
        load(hid, "HidD_GetAttributes", HidD_GetAttributes);
        load(hid, "HidD_GetPreparsedData", HidD_GetPreparsedData);
        load(hid, "HidD_FreePreparsedData", HidD_FreePreparsedData);
        load(hid, "HidP_GetCaps", HidP_GetCaps);
        load(hid, "HidP_GetValueCaps", HidP_GetValueCaps);
        load(hid, "HidP_GetUsageValue", HidP_GetUsageValue);
        load(hid, "HidD_GetProductString", HidD_GetProductString);
        load(hid, "HidD_SetFeature", HidD_SetFeature);
        load(hid, "HidD_GetFeature", HidD_GetFeature);
        load(hid, "HidD_GetInputReport", HidD_GetInputReport);

        load(setupapi, "SetupDiGetClassDevsW", SetupDiGetClassDevsW);
        load(setupapi, "SetupDiEnumDeviceInterfaces", SetupDiEnumDeviceInterfaces);
        load(setupapi, "SetupDiGetDeviceInterfaceDetailW", SetupDiGetDeviceInterfaceDetailW);
        load(setupapi, "SetupDiDestroyDeviceInfoList", SetupDiDestroyDeviceInfoList);

        if (xinput) {
            load(xinput, "XInputGetBatteryInformation", XInputGetBatteryInformation);
        }
        return HidD_GetHidGuid && HidD_GetAttributes && HidD_GetPreparsedData &&
               HidD_FreePreparsedData && HidP_GetCaps &&
               SetupDiGetClassDevsW && SetupDiEnumDeviceInterfaces &&
               SetupDiGetDeviceInterfaceDetailW && SetupDiDestroyDeviceInfoList;
    }
};

WinApis& Apis() noexcept {
    static WinApis apis;
    return apis;
}

struct ScopedHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : h(handle) {}
    ~ScopedHandle() { Reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& o) noexcept : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
    ScopedHandle& operator=(ScopedHandle&& o) noexcept {
        if (this != &o) {
            Reset();
            h = o.h;
            o.h = INVALID_HANDLE_VALUE;
        }
        return *this;
    }
    void Reset() noexcept {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    bool Valid() const noexcept { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

struct HidInterfaceNode {
    std::wstring path;
    uint16_t vid = 0;
    uint16_t pid = 0;
    HidpCaps caps{};
    std::wstring product;
    bool is_ble_gatt = false;
};

uint32_t VidPidKey(uint16_t vid, uint16_t pid) noexcept {
    return (static_cast<uint32_t>(vid) << 16) | static_cast<uint32_t>(pid);
}

std::wstring MakeDeviceId(std::wstring_view prefix, uint16_t vid, uint16_t pid) {
    wchar_t buf[48]{};
    std::swprintf(buf, ARRAYSIZE(buf), L"%.*ls:%04X:%04X",
                  static_cast<int>(prefix.size()), prefix.data(), vid, pid);
    return buf;
}

std::vector<HidInterfaceNode> EnumerateHidInterfaces(WinApis& api) {
    std::vector<HidInterfaceNode> out;
    GUID hid_guid{};
    api.HidD_GetHidGuid(&hid_guid);

    HDEVINFO hdev = api.SetupDiGetClassDevsW(&hid_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdev == INVALID_HANDLE_VALUE) return out;

    SP_DEVICE_INTERFACE_DATA did{};
    did.cbSize = sizeof(did);
    for (DWORD idx = 0; api.SetupDiEnumDeviceInterfaces(hdev, nullptr, &hid_guid, idx, &did); ++idx) {
        DWORD req_bytes = 0;
        api.SetupDiGetDeviceInterfaceDetailW(hdev, &did, nullptr, 0, &req_bytes, nullptr);
        if (req_bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;

        std::vector<uint8_t> detail_buf(req_bytes);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!api.SetupDiGetDeviceInterfaceDetailW(hdev, &did, detail, req_bytes, nullptr, nullptr)) continue;

        std::wstring path(detail->DevicePath);
        if (path.empty()) continue;

        // Open with dwDesiredAccess=0 for metadata inspection so mouse/kbd exclusive collections still succeed.
        ScopedHandle h(CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr));
        if (!h.Valid()) continue;

        HidAttributes attr{};
        attr.Size = sizeof(attr);
        if (!api.HidD_GetAttributes(h.h, &attr)) continue;

        HidpCaps caps{};
        void* pp = nullptr;
        if (api.HidD_GetPreparsedData(h.h, &pp) && pp) {
            api.HidP_GetCaps(pp, &caps);
            api.HidD_FreePreparsedData(pp);
        }

        wchar_t prod_buf[128]{};
        if (api.HidD_GetProductString) {
            api.HidD_GetProductString(h.h, prod_buf, sizeof(prod_buf));
        }

        HidInterfaceNode node;
        node.is_ble_gatt = ContainsInsensitive(path, L"{00001812-");
        node.path = std::move(path);
        node.vid = attr.VendorID;
        node.pid = attr.ProductID;
        node.caps = caps;
        node.product = prod_buf;
        out.push_back(std::move(node));
    }

    api.SetupDiDestroyDeviceInfoList(hdev);
    return out;
}

bool WriteOverlapped(HANDLE h, HANDLE ev, const uint8_t* data, size_t len, DWORD timeout_ms) noexcept {
    ResetEvent(ev);
    OVERLAPPED ov{};
    ov.hEvent = ev;
    DWORD written = 0;
    if (WriteFile(h, data, static_cast<DWORD>(len), &written, &ov)) {
        return written == len;
    }
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) return false;
    if (WaitForSingleObject(ev, timeout_ms) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        return false;
    }
    if (!GetOverlappedResult(h, &ov, &written, FALSE)) return false;
    return written == len;
}

bool ReadOverlappedOnce(HANDLE h, HANDLE ev, uint8_t* out_buf, size_t cap,
                        DWORD timeout_ms, DWORD& out_read) noexcept {
    out_read = 0;
    ResetEvent(ev);
    OVERLAPPED ov{};
    ov.hEvent = ev;
    if (ReadFile(h, out_buf, static_cast<DWORD>(cap), &out_read, &ov)) {
        return out_read > 0;
    }
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) return false;
    if (WaitForSingleObject(ev, timeout_ms) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        return false;
    }
    return GetOverlappedResult(h, &ov, &out_read, FALSE) && out_read > 0;
}

// ---------------------------------------------------------------------------
// 1. Razer Mouse Feature Report (1532:00B9 Basilisk V3 X, etc.)
// ---------------------------------------------------------------------------
bool ProbeRazerMouse(WinApis& api, const std::vector<const HidInterfaceNode*>& nodes,
                     BatteryDeviceInfo& out_info) {
    if (!api.HidD_SetFeature || !api.HidD_GetFeature || nodes.empty()) return false;

    for (const HidInterfaceNode* node : nodes) {
        // Open with dwDesiredAccess = 0 because Windows blocks R/W access on top-level mouse collections.
        ScopedHandle h(CreateFileW(node->path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr));
        if (!h.Valid()) continue;

        static constexpr uint8_t kTxIds[] = {0x1F, 0x3F, 0xFF};
        for (const uint8_t tx : kTxIds) {
            uint8_t req[91]{};
            BuildRazerFeatureRequest(tx, 0x07, 0x80, 0x02, req);
            if (!api.HidD_SetFeature(h.h, req, sizeof(req))) continue;

            std::this_thread::sleep_for(std::chrono::milliseconds(35));
            uint8_t resp[91]{};
            if (!api.HidD_GetFeature(h.h, resp, sizeof(resp))) continue;

            int pct = -1;
            if (!ParseRazerBatteryResponse(resp, pct)) continue;

            bool charging = false;
            uint8_t chg_req[91]{};
            BuildRazerFeatureRequest(tx, 0x07, 0x84, 0x02, chg_req);
            if (api.HidD_SetFeature(h.h, chg_req, sizeof(chg_req))) {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
                uint8_t chg_resp[91]{};
                if (api.HidD_GetFeature(h.h, chg_resp, sizeof(chg_resp))) {
                    ParseRazerChargingResponse(chg_resp, charging);
                }
            }

            const uint8_t kind = ClassifyProductKind(node->product, node->vid, node->pid,
                                                     node->caps.UsagePage, node->caps.Usage);
            out_info.kind = (kind == 0) ? 2 : kind;
            out_info.name = NormalizeWirelessDeviceName(node->vid, node->pid, node->product, out_info.kind);
            out_info.percent = pct;
            out_info.charging = charging;
            out_info.transport = BatteryTransport::Wireless24G;
            out_info.device_id = MakeDeviceId(L"razer", node->vid, node->pid);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 2. Razer Barracuda X 2.4 Headset (YS-Tech 0x0550 / Macronix 0x0552)
// ---------------------------------------------------------------------------
bool ProbeBarracudaHeadset(WinApis& api, const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    const bool is_ystech = (node.pid == kPidBarracudaYsTech);
    const uint8_t report_id = is_ystech ? 0x02 : 0x01;
    if (is_ystech && !api.HidD_GetInputReport) return false;

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return false;

    uint8_t seq = 1;
    BarracudaFrameStream stream;

    auto send_cmd = [&](uint8_t group, const uint8_t* body, size_t body_len) -> bool {
        uint8_t frame[64]{};
        if (is_ystech) BuildBarracudaYsTechFrame(group, seq, body, body_len, frame);
        else BuildBarracudaMacronixFrame(group, seq, body, body_len, frame);
        seq = static_cast<uint8_t>((seq % 127) + 1);

        const int max_attempts = is_ystech ? 3 : 1;
        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            if (!WriteOverlapped(h.h, ev_w.h, frame, sizeof(frame), 250)) return false;
            if (!is_ystech) return true;

            bool busy = false;
            const uint64_t deadline = GetTickCount64() + 200;
            while (GetTickCount64() <= deadline) {
                uint8_t rep[64]{};
                rep[0] = report_id;
                if (api.HidD_GetInputReport(h.h, rep, sizeof(rep))) {
                    if (rep[1] == 'O') return true;
                    if (rep[1] == 'F') {
                        busy = true;
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (!busy) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        return false;
    };

    auto wait_frame = [&](auto&& predicate, DWORD timeout_ms, std::vector<uint8_t>& matched) -> bool {
        const uint64_t deadline = GetTickCount64() + timeout_ms;
        while (true) {
            while (stream.PopFrame(matched)) {
                if (predicate(matched)) return true;
            }
            const uint64_t now = GetTickCount64();
            if (now >= deadline) break;
            const DWORD rem = static_cast<DWORD>(std::min<uint64_t>(deadline - now, 400));
            uint8_t rbuf[64]{};
            DWORD rd = 0;
            if (!ReadOverlappedOnce(h.h, ev_r.h, rbuf, sizeof(rbuf), rem, rd)) break;
            if (rd >= 2 && rbuf[0] == report_id) {
                const size_t chunk_len = std::min<size_t>(rbuf[1], static_cast<size_t>(rd - 2));
                if (chunk_len > 0) stream.FeedChunk(rbuf + 2, chunk_len);
            }
        }
        return false;
    };

    bool remote_active = false;
    struct RemoteGuard {
        bool& active;
        decltype(send_cmd)& sender;
        ~RemoteGuard() {
            if (active) {
                const uint8_t off_body[3] = {0x02, 0xE1, 0x00};
                sender(0x0E, off_body, sizeof(off_body));
            }
        }
    } remote_guard{remote_active, send_cmd};

    const uint8_t on_body[3] = {0x02, 0xE1, 0x01};
    if (!send_cmd(0x0E, on_body, sizeof(on_body))) return false;
    remote_active = true;

    std::vector<uint8_t> ack_frame;
    wait_frame([](const std::vector<uint8_t>& f) {
        return f.size() >= 12 && f[2] == 0x01 && f[10] == 0x0E;
    }, 500, ack_frame);

    const uint8_t bat_body[4] = {0x03, 0x21, 0x00, 0x00};
    if (!send_cmd(0x08, bat_body, sizeof(bat_body))) return false;

    std::vector<uint8_t> bat_frame;
    if (!wait_frame([](const std::vector<uint8_t>& f) {
            return f.size() >= 14 && f[2] == 0x08 && f[10] == 0x21 && f[11] == 0x01;
        }, 1000, bat_frame)) {
        return false;
    }

    uint8_t pct_raw = 0;
    if (!ParseBarracudaCustomerReply(bat_frame, 0x21, pct_raw)) return false;

    bool charging = false;
    const uint8_t cable_body[4] = {0x03, 0x2A, 0x00, 0x00};
    if (send_cmd(0x08, cable_body, sizeof(cable_body))) {
        std::vector<uint8_t> cable_frame;
        if (wait_frame([](const std::vector<uint8_t>& f) {
                return f.size() >= 14 && f[2] == 0x08 && f[10] == 0x2A && f[11] == 0x01;
            }, 600, cable_frame)) {
            uint8_t cab_val = 0;
            if (ParseBarracudaCustomerReply(cable_frame, 0x2A, cab_val)) {
                charging = (cab_val != 0);
            }
        }
    }

    out_info.kind = 1;
    out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 1);
    out_info.percent = std::clamp<int>(static_cast<int>(pct_raw), 0, 100);
    out_info.charging = charging;
    out_info.transport = BatteryTransport::Wireless24G;
    out_info.device_id = MakeDeviceId(L"razer", node.vid, node.pid);
    return true;
}

// ---------------------------------------------------------------------------
// 3. Flydigi V2 Controller (0x37D7:0x2401 Vader 5 Pro / Apex series)
// ---------------------------------------------------------------------------
bool ProbeFlydigiV2(const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (node.caps.OutputReportByteLength < 32 || node.caps.InputReportByteLength < 32) return false;
    if (node.caps.OutputReportByteLength > 128 || node.caps.InputReportByteLength > 128) return false;

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return false;

    static constexpr uint8_t kReportIds[] = {0x00, 0x03};
    for (const uint8_t rid : kReportIds) {
        std::vector<uint8_t> req(node.caps.OutputReportByteLength, 0);
        BuildFlydigiV2InfoRequest(rid, req.data(), req.size());
        if (!WriteOverlapped(h.h, ev_w.h, req.data(), req.size(), 250)) continue;

        const uint64_t deadline = GetTickCount64() + 350;
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint64_t now = GetTickCount64();
            if (now >= deadline) break;
            const DWORD rem = static_cast<DWORD>(deadline - now);
            std::vector<uint8_t> rx(node.caps.InputReportByteLength, 0);
            DWORD rd = 0;
            if (!ReadOverlappedOnce(h.h, ev_r.h, rx.data(), rx.size(), rem, rd)) break;

            int pct = -1;
            bool charging = false;
            if (ParseFlydigiV2InfoResponse(rx.data(), rd, pct, charging)) {
                out_info.kind = 4;
                out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 4);
                out_info.percent = pct;
                out_info.charging = charging;
                out_info.transport = BatteryTransport::Wireless24G;
                out_info.device_id = MakeDeviceId(L"flydigi", node.vid, node.pid);
                return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 4. Generic HID Battery Page (UsagePage 0x0085) fallback
// ---------------------------------------------------------------------------
bool ProbeGenericHidBatteryPage(WinApis& api, const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (!api.HidP_GetValueCaps || !api.HidP_GetUsageValue || !api.HidD_GetFeature) return false;
    if (node.caps.NumberFeatureValueCaps == 0 || node.caps.FeatureReportByteLength < 2 ||
        node.caps.FeatureReportByteLength > 256) {
        return false;
    }

    ScopedHandle h(CreateFileW(node.path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr));
    if (!h.Valid()) return false;

    void* pp = nullptr;
    if (!api.HidD_GetPreparsedData(h.h, &pp) || !pp) return false;
    struct PpGuard {
        WinApis& api;
        void* pp;
        ~PpGuard() { api.HidD_FreePreparsedData(pp); }
    } pp_guard{api, pp};

    USHORT vc_count = node.caps.NumberFeatureValueCaps;
    std::vector<HidpValueCaps> vcaps(vc_count);
    if (api.HidP_GetValueCaps(kHidpFeature, vcaps.data(), &vc_count, pp) != kHidpStatusSuccess) {
        return false;
    }

    const HidpValueCaps* matched = nullptr;
    for (USHORT i = 0; i < vc_count; ++i) {
        if (vcaps[i].UsagePage != 0x0085) continue;
        const USHORT u = vcaps[i].IsRange ? vcaps[i].Range.UsageMin : vcaps[i].NotRange.Usage;
        if (u == 0x0065 || u == 0x0066) { // AbsoluteStateOfCharge or RemainingCapacity
            matched = &vcaps[i];
            break;
        }
    }
    if (!matched) return false;

    std::vector<uint8_t> feat(node.caps.FeatureReportByteLength, 0);
    feat[0] = matched->ReportID;
    if (!api.HidD_GetFeature(h.h, feat.data(), static_cast<ULONG>(feat.size()))) return false;

    const USHORT usage = matched->IsRange ? matched->Range.UsageMin : matched->NotRange.Usage;
    ULONG raw_val = 0;
    if (api.HidP_GetUsageValue(kHidpFeature, 0x0085, matched->LinkCollection, usage, &raw_val,
                               pp, reinterpret_cast<PCHAR>(feat.data()), static_cast<ULONG>(feat.size())) != kHidpStatusSuccess) {
        return false;
    }

    int pct = static_cast<int>(raw_val);
    if (matched->LogicalMax > 0 && matched->LogicalMax != 100 && matched->LogicalMax > matched->LogicalMin) {
        const double span = static_cast<double>(matched->LogicalMax - matched->LogicalMin);
        pct = static_cast<int>(std::lround(static_cast<double>(static_cast<LONG>(raw_val) - matched->LogicalMin) * 100.0 / span));
    }
    pct = std::clamp(pct, 0, 100);

    out_info.kind = ClassifyProductKind(node.product, node.vid, node.pid, node.caps.UsagePage, node.caps.Usage);
    out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, out_info.kind);
    out_info.percent = pct;
    out_info.charging = false;
    out_info.transport = BatteryTransport::Wireless24G;
    out_info.device_id = MakeDeviceId(L"hid85", node.vid, node.pid);
    return true;
}

// ---------------------------------------------------------------------------
// 5. Generic XInput Wireless Battery fallback (only Alkaline / NiMH wireless)
// ---------------------------------------------------------------------------
void ProbeXInputWireless(WinApis& api, bool has_vendor_gamepad,
                         std::unordered_set<std::wstring>& present_ids,
                         std::vector<BatteryDeviceInfo>& live_readings) {
    if (has_vendor_gamepad || !api.XInputGetBatteryInformation) return;

    constexpr BYTE kDevTypeGamepad = 0;
    constexpr BYTE kBatTypeAlkaline = 2;
    constexpr BYTE kBatTypeNimh = 3;

    for (DWORD user = 0; user < 4; ++user) {
        WinApis::XInputBatteryInfo bi{};
        if (api.XInputGetBatteryInformation(user, kDevTypeGamepad, &bi) != ERROR_SUCCESS) continue;
        if (bi.BatteryType != kBatTypeAlkaline && bi.BatteryType != kBatTypeNimh) continue;

        int pct = 65;
        switch (bi.BatteryLevel) {
        case 0: pct = 10; break;
        case 1: pct = 30; break;
        case 2: pct = 65; break;
        case 3: pct = 100; break;
        default: continue;
        }

        const std::wstring id = L"xinput:" + std::to_wstring(user);
        present_ids.insert(id);

        BatteryDeviceInfo info;
        info.name = (user == 0) ? L"无线手柄" : (L"无线手柄 " + std::to_wstring(user + 1));
        info.percent = pct;
        info.kind = 4;
        info.charging = false;
        info.transport = BatteryTransport::Wireless24G;
        info.device_id = id;
        live_readings.push_back(std::move(info));
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Pure protocol & cache helpers (unit-tested directly)
// ---------------------------------------------------------------------------
uint16_t Crc16Xmodem(const uint8_t* data, size_t len) noexcept {
    if (!data) return 0;
    uint16_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x8000u) crc = static_cast<uint16_t>((crc << 1) ^ 0x1021u);
            else crc = static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

std::wstring NormalizeWirelessDeviceName(uint16_t vid, uint16_t pid,
                                         std::wstring_view raw_product, uint8_t kind) {
    if (const wchar_t* known = LookupKnownShortName(vid, pid)) {
        return known;
    }

    std::wstring s(raw_product);
    TrimSpaces(s);
    if (s.size() > 13 && ContainsInsensitive(s.substr(0, 12), L"controller (") && s.back() == L')') {
        s = s.substr(12, s.size() - 13);
    }

    for (const wchar_t* tok : {
             L"Razer ", L"Flydigi ",
             L"Wireless Receiver", L"Wireless Dongle", L"2.4G Dongle", L"2.4GHz",
             L"HyperSpeed", L"Gaming Mouse", L"Gaming Headset", L"Wireless", L"2.4"}) {
        ReplaceInsensitive(s, tok);
    }
    CollapseSpaces(s);

    if (!s.empty()) return s;
    switch (kind) {
    case 1: return L"无线耳机";
    case 2: return L"无线鼠标";
    case 3: return L"无线键盘";
    case 4: return L"无线手柄";
    default: return L"无线外设";
    }
}

void BuildRazerFeatureRequest(uint8_t tx_id, uint8_t cmd_class, uint8_t cmd_id,
                              uint8_t data_size, uint8_t out_buf[91]) noexcept {
    std::memset(out_buf, 0, 91);
    out_buf[0] = 0x00; // HID Report ID
    out_buf[1] = 0x00; // Status: new command
    out_buf[2] = tx_id;
    out_buf[6] = data_size;
    out_buf[7] = cmd_class;
    out_buf[8] = cmd_id;

    uint8_t crc = 0;
    for (int i = 3; i < 89; ++i) crc ^= out_buf[i];
    out_buf[89] = crc;
}

bool ParseRazerBatteryResponse(const uint8_t resp[91], int& out_pct) noexcept {
    if (!resp) return false;
    if (resp[1] != 0x02 || resp[7] != 0x07 || resp[8] != 0x80) return false;
    if (resp[10] == 0) return false; // 0 raw value indicates sleeping/unreachable wireless mouse
    out_pct = std::clamp<int>(static_cast<int>(std::lround(static_cast<double>(resp[10]) * 100.0 / 255.0)), 1, 100);
    return true;
}

bool ParseRazerChargingResponse(const uint8_t resp[91], bool& out_charging) noexcept {
    if (!resp) return false;
    if (resp[1] != 0x02 || resp[7] != 0x07 || resp[8] != 0x84) return false;
    out_charging = (resp[10] != 0);
    return true;
}

void BuildBarracudaYsTechFrame(uint8_t group, uint8_t seq,
                               const uint8_t* body, size_t body_len,
                               uint8_t out_frame[64]) noexcept {
    std::memset(out_frame, 0, 64);
    const size_t max_body = 64 - 5 - 4;
    const size_t n = std::min(body_len, max_body);
    out_frame[0] = 0x02; // YS-Tech Report ID
    out_frame[1] = 0x80;
    out_frame[2] = static_cast<uint8_t>(4 + n);
    out_frame[5] = 0x50;
    out_frame[6] = 0x41;
    out_frame[7] = group;
    out_frame[8] = seq;
    if (n > 0 && body) std::memcpy(out_frame + 9, body, n);

    // CRC-16/XMODEM covers the 63-byte body starting at byte 1 (skipping Report ID 0x02) with bytes 3..4 zeroed.
    const uint16_t crc = Crc16Xmodem(out_frame + 1, 63);
    out_frame[3] = static_cast<uint8_t>(crc & 0xFFu);
    out_frame[4] = static_cast<uint8_t>((crc >> 8) & 0xFFu);
}

void BuildBarracudaMacronixFrame(uint8_t group, uint8_t seq,
                                 const uint8_t* body, size_t body_len,
                                 uint8_t out_frame[64]) noexcept {
    std::memset(out_frame, 0, 64);
    const size_t max_body = 64 - 3 - 4;
    const size_t n = std::min(body_len, max_body);
    out_frame[0] = 0x01; // Macronix Report ID
    out_frame[1] = 0x80;
    out_frame[2] = static_cast<uint8_t>(4 + n);
    out_frame[3] = 0x50;
    out_frame[4] = 0x41;
    out_frame[5] = group;
    out_frame[6] = seq;
    if (n > 0 && body) std::memcpy(out_frame + 7, body, n);
}

void BarracudaFrameStream::FeedChunk(const uint8_t* chunk, size_t len) {
    if (!chunk || len == 0) return;
    buf_.insert(buf_.end(), chunk, chunk + len);
    if (buf_.size() > 2048) {
        buf_.erase(buf_.begin(), buf_.end() - 1024);
    }
}

bool BarracudaFrameStream::PopFrame(std::vector<uint8_t>& out_frame) {
    while (true) {
        size_t start = buf_.size();
        for (size_t i = 0; i + 1 < buf_.size(); ++i) {
            if (buf_[i] == 0x50 && buf_[i + 1] == 0x49) {
                start = i;
                break;
            }
        }
        if (start == buf_.size()) {
            const bool keep_50 = !buf_.empty() && buf_.back() == 0x50;
            buf_.clear();
            if (keep_50) buf_.push_back(0x50);
            return false;
        }
        if (start > 0) buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(start));
        if (buf_.size() < 10) return false;

        const size_t payload_len = static_cast<size_t>(buf_[8]) | (static_cast<size_t>(buf_[9]) << 8);
        const size_t total_len = 10 + payload_len;
        if (total_len > 512) {
            buf_.erase(buf_.begin(), buf_.begin() + 2);
            continue;
        }
        if (buf_.size() < total_len) return false;

        out_frame.assign(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(total_len));
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(total_len));
        return true;
    }
}

bool ParseBarracudaCustomerReply(const std::vector<uint8_t>& frame,
                                 uint8_t expected_cmd, uint8_t& out_val) noexcept {
    if (frame.size() < 14) return false;
    if (frame[0] != 0x50 || frame[1] != 0x49) return false;
    if (frame[2] != 0x08 || frame[10] != expected_cmd || frame[11] != 0x01) return false;
    if (frame[12] < 1) return false;
    out_val = frame[13];
    return true;
}

void BuildFlydigiV2InfoRequest(uint8_t report_id, uint8_t* out_buf, size_t len) noexcept {
    if (!out_buf || len < 6) return;
    std::memset(out_buf, 0, len);
    out_buf[0] = report_id;
    out_buf[1] = 0x5A;
    out_buf[2] = 0xA5;
    out_buf[3] = 0x01; // GET_INFO
    out_buf[4] = 0x02;
    out_buf[5] = 0x00;
}

bool ParseFlydigiV2InfoResponse(const uint8_t* raw, size_t len,
                                int& out_pct, bool& out_charging) noexcept {
    if (!raw || len < 12) return false;

    const uint8_t* payload = nullptr;
    size_t avail = 0;
    if (len >= 13 && raw[0] == 0x00 && raw[1] == 0x5A && raw[2] == 0xA5) {
        payload = raw + 1;
        avail = len - 1;
    } else if (raw[0] == 0x5A && raw[1] == 0xA5) {
        payload = raw;
        avail = len;
    } else if (len >= 13 && raw[1] == 0x5A && raw[2] == 0xA5) {
        payload = raw + 1;
        avail = len - 1;
    } else {
        return false;
    }

    if (avail < 12 || payload[2] != 0x01) return false;

    const uint8_t b = payload[11];
    const uint8_t status = (b >> 4) & 0x0Fu;
    const uint8_t level = b & 0x0Fu;

    if (status == 0) {
        if (level == 0) return false; // Disconnected / sleeping behind dongle
        out_pct = std::clamp<int>(static_cast<int>(level) * 20, 0, 100);
        out_charging = false;
        return true;
    }
    if (status == 1) {
        out_pct = std::clamp<int>(static_cast<int>(level) * 20, 0, 100);
        out_charging = true;
        return true;
    }
    if (status == 2) {
        out_pct = 100;
        out_charging = true;
        return true;
    }
    return false;
}

std::vector<BatteryDeviceInfo> WirelessSleepCache::Update(const std::unordered_set<std::wstring>& present_ids,
                                                          const std::vector<BatteryDeviceInfo>& live_readings,
                                                          uint64_t now_ms) {
    // 1. Evict devices whose USB receiver / physical device was unplugged.
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (!present_ids.contains(it->first)) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }

    // 2. Refresh entries that produced a live reading this cycle.
    std::unordered_set<std::wstring> updated_ids;
    for (const auto& r : live_readings) {
        if (r.device_id.empty()) continue;
        entries_[r.device_id] = Entry{r, now_ms};
        updated_ids.insert(r.device_id);
    }

    // 3. Emit live entries plus sleeping entries within their TTL; expire stale ones.
    std::vector<BatteryDeviceInfo> out;
    out.reserve(entries_.size());
    for (auto it = entries_.begin(); it != entries_.end();) {
        const uint64_t ttl = (it->second.info.kind == 2) ? kMouseTtlMs : kDefaultTtlMs;
        if (!updated_ids.contains(it->first) && (now_ms - it->second.last_seen_ms > ttl)) {
            it = entries_.erase(it);
            continue;
        }
        out.push_back(it->second.info);
        ++it;
    }

    std::sort(out.begin(), out.end(), [](const BatteryDeviceInfo& a, const BatteryDeviceInfo& b) {
        if (a.kind != b.kind) return a.kind < b.kind;
        return a.name < b.name;
    });
    return out;
}

} // namespace wireless

std::vector<BatteryDeviceInfo> QueryWireless24GBatteries(bool force_refresh) {
    static std::mutex s_mtx;
    static std::vector<BatteryDeviceInfo> s_last_result;
    static uint64_t s_last_poll_ms = 0;
    static wireless::WirelessSleepCache s_sleep_cache;

    std::lock_guard<std::mutex> lk(s_mtx);
    const uint64_t now_ms = GetTickCount64();
    if (!force_refresh && s_last_poll_ms != 0 && (now_ms - s_last_poll_ms < 8000)) {
        return s_last_result;
    }

    auto& api = wireless::Apis();
    if (!api.Init()) return s_last_result;

    const auto nodes = wireless::EnumerateHidInterfaces(api);

    std::unordered_set<std::wstring> present_ids;
    std::vector<BatteryDeviceInfo> live_readings;
    std::unordered_set<uint32_t> handled_vidpids;

    // 1. Group Razer feature-91 interfaces by (vid, pid) and probe mice.
    std::unordered_map<uint32_t, std::vector<const wireless::HidInterfaceNode*>> razer_feat_groups;
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidRazer && n.caps.FeatureReportByteLength == 91) {
            razer_feat_groups[wireless::VidPidKey(n.vid, n.pid)].push_back(&n);
        }
    }
    for (const auto& [vp, group] : razer_feat_groups) {
        const uint16_t vid = static_cast<uint16_t>(vp >> 16);
        const uint16_t pid = static_cast<uint16_t>(vp & 0xFFFFu);
        present_ids.insert(wireless::MakeDeviceId(L"razer", vid, pid));
        handled_vidpids.insert(vp);

        BatteryDeviceInfo info;
        if (wireless::ProbeRazerMouse(api, group, info)) {
            live_readings.push_back(std::move(info));
        }
    }

    // 2. Razer Barracuda X 2.4G headsets (YS-Tech 0x0550 & Macronix 0x0552).
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidRazer &&
            (n.pid == wireless::kPidBarracudaYsTech || n.pid == wireless::kPidBarracudaMacronix) &&
            n.caps.UsagePage == 0xFF00 &&
            n.caps.InputReportByteLength == 64 &&
            n.caps.OutputReportByteLength == 64) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (!handled_vidpids.insert(vp).second) continue;

            present_ids.insert(wireless::MakeDeviceId(L"razer", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeBarracudaHeadset(api, n, info)) {
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 3. Flydigi V2 controllers (UsagePage 0xFFA0, >=32-byte reports, excluding BLE GATT).
    bool has_vendor_gamepad = false;
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidFlydigi && !n.is_ble_gatt &&
            n.caps.UsagePage == 0xFFA0 &&
            n.caps.InputReportByteLength >= 32 &&
            n.caps.OutputReportByteLength >= 32) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (!handled_vidpids.insert(vp).second) continue;

            present_ids.insert(wireless::MakeDeviceId(L"flydigi", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeFlydigiV2(n, info)) {
                has_vendor_gamepad = true;
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 4. Generic HID Battery Page (UsagePage 0x0085) fallback.
    for (const auto& n : nodes) {
        if (n.is_ble_gatt) continue;
        const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
        if (handled_vidpids.contains(vp)) continue;

        BatteryDeviceInfo info;
        if (wireless::ProbeGenericHidBatteryPage(api, n, info)) {
            handled_vidpids.insert(vp);
            present_ids.insert(info.device_id);
            if (info.kind == 4) has_vendor_gamepad = true;
            live_readings.push_back(std::move(info));
        }
    }

    // 5. Generic XInput Wireless fallback (skips WIRED dongles and vendor-handled gamepads).
    wireless::ProbeXInputWireless(api, has_vendor_gamepad, present_ids, live_readings);

    s_last_result = s_sleep_cache.Update(present_ids, live_readings, now_ms);
    s_last_poll_ms = now_ms;
    return s_last_result;
}

} // namespace pulse::desktop::live
