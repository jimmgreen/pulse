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
constexpr uint16_t kVidLogitech = 0x046D;
constexpr uint16_t kVidSonix = 0x0C45;
constexpr uint16_t kVidSteelSeries = 0x1038;
constexpr uint16_t kVidCorsair = 0x1B1C;
constexpr uint16_t kVidHpHyperX = 0x03F0;
constexpr uint16_t kVidSony = 0x054C;

constexpr uint16_t kPidBarracudaYsTech = 0x0550;
constexpr uint16_t kPidBarracudaMacronix = 0x0552;
constexpr uint16_t kPidHyperXCloudAlpha = 0x098D;

bool IsCompxVendor(uint16_t vid) noexcept {
    switch (vid) {
    case 0x373B: // ATK / VXE
    case 0x3554: // Compx (VXE, Attack Shark, MCHOSE, Zaopin, Darmoshark)
    case 0x248A: // Telink / Maxxter OEM
    case 0x1D57: // Xenta / Compx OEM
    case 0x1915: // Nordic Semiconductor wireless mice
    case 0x3434: // Keychron 2.4G mice
        return true;
    default:
        return false;
    }
}

bool IsSteelSeriesNovaProPid(uint16_t pid) noexcept {
    return pid == 0x12E0 || pid == 0x12E5;
}

bool IsCorsairVoidPid(uint16_t pid) noexcept {
    switch (pid) {
    case 0x0A14: // Void Pro Wireless
    case 0x0A16: // Void Pro Wireless SE
    case 0x0A1A: // Void Wireless
    case 0x0A2B: // Void Pro Wireless (rev)
    case 0x0A38: // HS70 Wireless
    case 0x0A3E: // Void RGB Elite Wireless
    case 0x0A4F: // HS70 Pro Wireless
    case 0x0A51: // Void Elite Wireless
    case 0x0A52: // Void Elite Wireless (white)
    case 0x0A55: // Void RGB Elite Wireless (rev)
    case 0x0A56: // Void RGB Elite Wireless (carbon)
    case 0x0A57: // HS70 Pro Wireless (rev)
        return true;
    default:
        return false;
    }
}

bool IsSonyDualSensePid(uint16_t pid) noexcept {
    return pid == 0x0CE6 || pid == 0x0DF2;
}

bool IsSonyDualShock4Pid(uint16_t pid) noexcept {
    return pid == 0x05C4 || pid == 0x09CC;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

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
    if (vid == kVidFlydigi || vid == kVidSony) return 4; // Gamepad
    if (vid == kVidCorsair && IsCorsairVoidPid(pid)) return 1; // Headset
    if (vid == kVidHpHyperX && pid == kPidHyperXCloudAlpha) return 1; // Headset
    if (vid == kVidSteelSeries && IsSteelSeriesNovaProPid(pid)) return 1; // Headset

    const std::wstring lo = ToLowerCopy(name);
    if (lo.find(L"barracuda") != std::wstring::npos || lo.find(L"blackshark") != std::wstring::npos ||
        lo.find(L"kraken") != std::wstring::npos || lo.find(L"nari") != std::wstring::npos ||
        lo.find(L"arctis") != std::wstring::npos || lo.find(L"nova") != std::wstring::npos ||
        lo.find(L"void") != std::wstring::npos || lo.find(L"virtuoso") != std::wstring::npos ||
        lo.find(L"hs70") != std::wstring::npos || lo.find(L"hs80") != std::wstring::npos ||
        lo.find(L"cloud") != std::wstring::npos || lo.find(L"g733") != std::wstring::npos ||
        lo.find(L"headset") != std::wstring::npos || lo.find(L"headphone") != std::wstring::npos ||
        lo.find(L"ear") != std::wstring::npos || lo.find(L"audio") != std::wstring::npos ||
        lo.find(L"耳机") != std::wstring::npos) {
        return 1;
    }
    if (lo.find(L"vader") != std::wstring::npos || lo.find(L"apex") != std::wstring::npos ||
        lo.find(L"dualsense") != std::wstring::npos || lo.find(L"dualshock") != std::wstring::npos ||
        lo.find(L"controller") != std::wstring::npos || lo.find(L"gamepad") != std::wstring::npos ||
        lo.find(L"手柄") != std::wstring::npos ||
        (usage_page == 0x0001 && (usage == 0x0004 || usage == 0x0005))) {
        return 4;
    }
    if (lo.find(L"keyboard") != std::wstring::npos || lo.find(L"blackwidow") != std::wstring::npos ||
        lo.find(L"huntsman") != std::wstring::npos || lo.find(L"deathstalker") != std::wstring::npos ||
        lo.find(L"pro type") != std::wstring::npos || lo.find(L"mx keys") != std::wstring::npos ||
        lo.find(L"g915") != std::wstring::npos || lo.find(L"keychron") != std::wstring::npos ||
        lo.find(L"ajazz") != std::wstring::npos || lo.find(L"aula") != std::wstring::npos ||
        lo.find(L"epomaker") != std::wstring::npos || lo.find(L"nuphy") != std::wstring::npos ||
        lo.find(L"键盘") != std::wstring::npos ||
        (usage_page == 0x0001 && usage == 0x0006)) {
        return 3;
    }
    if (lo.find(L"basilisk") != std::wstring::npos || lo.find(L"viper") != std::wstring::npos ||
        lo.find(L"deathadder") != std::wstring::npos || lo.find(L"orochi") != std::wstring::npos ||
        lo.find(L"naga") != std::wstring::npos || lo.find(L"cobra") != std::wstring::npos ||
        lo.find(L"superlight") != std::wstring::npos || lo.find(L"mx master") != std::wstring::npos ||
        lo.find(L"mx anywhere") != std::wstring::npos || lo.find(L"aerox") != std::wstring::npos ||
        lo.find(L"rival") != std::wstring::npos || lo.find(L"vxe") != std::wstring::npos ||
        lo.find(L"mad r") != std::wstring::npos || lo.find(L"atk") != std::wstring::npos ||
        lo.find(L"zaopin") != std::wstring::npos || lo.find(L"darmoshark") != std::wstring::npos ||
        lo.find(L"mchose") != std::wstring::npos || lo.find(L"mouse") != std::wstring::npos ||
        lo.find(L"鼠标") != std::wstring::npos ||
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
        case 0x0258:
        case 0x0271: return L"BlackWidow V3 Mini";
        case 0x0290:
        case 0x0292: return L"DeathStalker V2 Pro";
        case 0x0296:
        case 0x0298: return L"DeathStalker V2 Pro TKL";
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
    if (vid == kVidSony) {
        switch (pid) {
        case 0x0CE6: return L"DualSense";
        case 0x0DF2: return L"DualSense Edge";
        case 0x05C4:
        case 0x09CC: return L"DualShock 4";
        default: break;
        }
    }
    if (vid == kVidHpHyperX && pid == kPidHyperXCloudAlpha) {
        return L"Cloud Alpha";
    }
    if (vid == kVidSteelSeries && IsSteelSeriesNovaProPid(pid)) {
        return L"Arctis Nova Pro";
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
constexpr int kHidpInput = 0;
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
// 4. Sonix / HFD 2.4G Tri-Mode Keyboards (0x0C45, UsagePage 0xFF60, 33-byte)
//    Covers 1stPlayer NEO series, AJAZZ, AULA, Epomaker, Chilkey, Weikav, etc.
// ---------------------------------------------------------------------------
bool ProbeSonixHfdKeyboard(const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (node.caps.InputReportByteLength != 33 || node.caps.OutputReportByteLength != 33) return false;

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return false;

    // 4a. Primary: HFD / Sonix GET_DEVICE_INFO (AA 10 18 ... checksum)
    {
        uint8_t req[33]{};
        BuildSonixHfdInfoRequest(req);
        if (WriteOverlapped(h.h, ev_w.h, req, sizeof(req), 250)) {
            const uint64_t deadline = GetTickCount64() + 350;
            for (int attempt = 0; attempt < 3; ++attempt) {
                const uint64_t now = GetTickCount64();
                if (now >= deadline) break;
                uint8_t rx[33]{};
                DWORD rd = 0;
                if (!ReadOverlappedOnce(h.h, ev_r.h, rx, sizeof(rx), static_cast<DWORD>(deadline - now), rd)) break;

                int pct = -1;
                bool charging = false;
                uint16_t inner_vid = 0;
                uint16_t inner_pid = 0;
                if (ParseSonixHfdInfoResponse(rx, rd, pct, charging, &inner_vid, &inner_pid)) {
                    out_info.kind = 3;
                    const uint16_t name_vid = inner_vid ? inner_vid : node.vid;
                    const uint16_t name_pid = inner_pid ? inner_pid : node.pid;
                    out_info.name = NormalizeWirelessDeviceName(name_vid, name_pid, node.product, 3);
                    out_info.percent = pct;
                    out_info.charging = charging;
                    out_info.transport = BatteryTransport::Wireless24G;
                    out_info.device_id = MakeDeviceId(L"sonix", node.vid, node.pid);
                    return true;
                }
            }
        }
    }

    // 4b. Fallback: Sonix native battery poll (20 01 ... checksum)
    {
        uint8_t req[33]{};
        BuildSonixNativeBatteryRequest(req);
        if (WriteOverlapped(h.h, ev_w.h, req, sizeof(req), 250)) {
            const uint64_t deadline = GetTickCount64() + 300;
            for (int attempt = 0; attempt < 2; ++attempt) {
                const uint64_t now = GetTickCount64();
                if (now >= deadline) break;
                uint8_t rx[33]{};
                DWORD rd = 0;
                if (!ReadOverlappedOnce(h.h, ev_r.h, rx, sizeof(rx), static_cast<DWORD>(deadline - now), rd)) break;

                int pct = -1;
                if (ParseSonixNativeBatteryResponse(rx, rd, pct)) {
                    out_info.kind = 3;
                    out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 3);
                    out_info.percent = pct;
                    out_info.charging = false;
                    out_info.transport = BatteryTransport::Wireless24G;
                    out_info.device_id = MakeDeviceId(L"sonix", node.vid, node.pid);
                    return true;
                }
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 5. Logitech HID++ 2.0 & HID++ 1.0 (0x046D: LIGHTSPEED, Unifying, Logi Bolt)
// ---------------------------------------------------------------------------
enum class HidppReplyKind : uint8_t { Timeout = 0, Ok, Error10, Error20 };

HidppReplyKind HidppExchange(HANDLE h, HANDLE ev_w, HANDLE ev_r,
                             const uint8_t* req, size_t req_len,
                             uint8_t dev_idx, uint8_t expected_b2, uint8_t sw_id,
                             bool is_hidpp10_reg,
                             uint8_t* out_rx, size_t out_cap, DWORD& out_rd,
                             uint8_t& out_err, DWORD timeout_ms) noexcept {
    out_rd = 0;
    out_err = 0;
    if (!WriteOverlapped(h, ev_w, req, req_len, 200)) return HidppReplyKind::Timeout;

    const uint64_t deadline = GetTickCount64() + timeout_ms;
    while (true) {
        const uint64_t now = GetTickCount64();
        if (now >= deadline) break;
        DWORD rd = 0;
        if (!ReadOverlappedOnce(h, ev_r, out_rx, out_cap, static_cast<DWORD>(deadline - now), rd)) break;
        if (rd < 7) continue;
        if (out_rx[0] != 0x10 && out_rx[0] != 0x11) continue;
        if (out_rx[1] != dev_idx) continue;

        // HID++ 1.0 error report: [10/11, dev, 8F, sub_id, reg_or_addr, err_code, 00]
        if (out_rx[2] == 0x8F) {
            out_rd = rd;
            out_err = out_rx[5];
            return HidppReplyKind::Error10;
        }
        // HID++ 2.0 error report: [10/11, dev, FF, feat_idx, fn|sw, err_code, 00]
        if (out_rx[2] == 0xFF && out_rx[3] == expected_b2) {
            out_rd = rd;
            out_err = out_rx[5];
            return HidppReplyKind::Error20;
        }

        if (is_hidpp10_reg) {
            if (out_rx[2] == expected_b2 && out_rx[3] == req[3]) {
                out_rd = rd;
                return HidppReplyKind::Ok;
            }
        } else {
            if (out_rx[2] == expected_b2 && (out_rx[3] & 0x0Fu) == (sw_id & 0x0Fu)) {
                out_rd = rd;
                return HidppReplyKind::Ok;
            }
        }
    }
    return HidppReplyKind::Timeout;
}

uint8_t MapLogitechDeviceTypeToKind(uint8_t logi_type, uint8_t fallback) noexcept {
    switch (logi_type) {
    case 0: // Keyboard
    case 2: // Numpad
        return 3;
    case 1: // Mouse
    case 4: // Trackball
    case 5: // Touchpad
        return 2;
    case 8: // Headset
        return 1;
    case 9: // Gamepad
        return 4;
    default:
        return fallback;
    }
}

void ProbeLogitechHidpp(const std::vector<const HidInterfaceNode*>& nodes,
                        std::unordered_set<std::wstring>& present_ids,
                        std::vector<BatteryDeviceInfo>& live_readings) {
    const HidInterfaceNode* long_node = nullptr;
    const HidInterfaceNode* short_node = nullptr;
    for (const HidInterfaceNode* n : nodes) {
        if (!long_node && n->caps.InputReportByteLength == 20 && n->caps.OutputReportByteLength == 20) {
            long_node = n;
        } else if (!short_node && n->caps.InputReportByteLength == 7 && n->caps.OutputReportByteLength == 7) {
            short_node = n;
        }
    }
    const HidInterfaceNode* primary = long_node ? long_node : short_node;
    if (!primary) return;

    ScopedHandle h_main(CreateFileW(primary->path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h_main.Valid()) return;

    ScopedHandle h_short;
    if (short_node && short_node != primary) {
        h_short = ScopedHandle(CreateFileW(short_node->path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    }

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return;

    const bool use_long = (primary->caps.OutputReportByteLength == 20);
    const uint8_t rid = use_long ? 0x11 : 0x10;
    const size_t pkt_len = use_long ? 20u : 7u;
    constexpr uint8_t kSwId = 0x0Bu;

    auto make_slot_id = [&](uint8_t slot) {
        wchar_t buf[56]{};
        std::swprintf(buf, ARRAYSIZE(buf), L"logi:%04X:%04X:%02X", primary->vid, primary->pid, slot);
        return std::wstring(buf);
    };

    static constexpr uint8_t kSlots[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0xFF};
    for (const uint8_t slot : kSlots) {
        present_ids.insert(make_slot_id(slot));
    }

    auto resolve_feature = [&](uint8_t dev_idx, uint16_t feat_id, uint8_t& out_idx,
                               HidppReplyKind& out_kind, uint8_t& out_err) -> bool {
        out_idx = 0;
        const uint8_t params[2] = {static_cast<uint8_t>(feat_id >> 8), static_cast<uint8_t>(feat_id & 0xFFu)};
        uint8_t req[20]{};
        BuildHidpp20Request(rid, dev_idx, 0x00, 0x00, kSwId, params, 2, req, pkt_len);
        uint8_t rx[20]{};
        DWORD rd = 0;
        out_kind = HidppExchange(h_main.h, ev_w.h, ev_r.h, req, pkt_len, dev_idx, 0x00, kSwId,
                                 false, rx, pkt_len, rd, out_err, 160);
        if (out_kind != HidppReplyKind::Ok || rd < 5) return false;
        out_idx = rx[4];
        return out_idx != 0;
    };

    for (const uint8_t slot : kSlots) {
        uint8_t feat_idx = 0;
        HidppReplyKind rk = HidppReplyKind::Timeout;
        uint8_t err = 0;
        bool got_battery = false;
        int pct = -1;
        bool charging = false;
        bool is_hidpp20 = false;

        // 5a. Probe Feature 0x1004 (Unified Battery) via IRoot
        if (resolve_feature(slot, 0x1004, feat_idx, rk, err)) {
            is_hidpp20 = true;
            uint8_t req[20]{};
            BuildHidpp20Request(rid, slot, feat_idx, 0x01, kSwId, nullptr, 0, req, pkt_len);
            uint8_t rx[20]{};
            DWORD rd = 0;
            if (HidppExchange(h_main.h, ev_w.h, ev_r.h, req, pkt_len, slot, feat_idx, kSwId,
                              false, rx, pkt_len, rd, err, 200) == HidppReplyKind::Ok && rd >= 7) {
                got_battery = ParseHidpp20UnifiedBattery(rx + 4, rd - 4, pct, charging);
            }
        } else if (rk == HidppReplyKind::Timeout) {
            continue;
        } else if (rk == HidppReplyKind::Error10) {
            // Error 0x01 = ERR_INVALID_SUBID -> legacy HID++ 1.0 device; other errors = empty/offline slot.
            if (err != 0x01) continue;
            HANDLE h10 = h_short.Valid() ? h_short.h : (!use_long ? h_main.h : INVALID_HANDLE_VALUE);
            if (h10 != INVALID_HANDLE_VALUE) {
                for (const uint8_t reg : {static_cast<uint8_t>(0x0D), static_cast<uint8_t>(0x07)}) {
                    uint8_t req[7] = {0x10, slot, 0x81, reg, 0x00, 0x00, 0x00};
                    uint8_t rx[7]{};
                    DWORD rd = 0;
                    uint8_t rerr = 0;
                    if (HidppExchange(h10, ev_w.h, ev_r.h, req, 7, slot, 0x81, 0, true,
                                      rx, 7, rd, rerr, 180) == HidppReplyKind::Ok && rd >= 7) {
                        if (ParseHidpp10BatteryRegister(reg, rx + 4, rd - 4, pct, charging)) {
                            got_battery = true;
                            break;
                        }
                    }
                }
            }
        } else if (rk == HidppReplyKind::Ok) {
            is_hidpp20 = true;
        }

        // 5b. Fallback HID++ 2.0 features: 0x1000 (Battery Status), then 0x1001 (Battery Voltage)
        if (is_hidpp20 && !got_battery) {
            if (resolve_feature(slot, 0x1000, feat_idx, rk, err)) {
                uint8_t req[20]{};
                BuildHidpp20Request(rid, slot, feat_idx, 0x00, kSwId, nullptr, 0, req, pkt_len);
                uint8_t rx[20]{};
                DWORD rd = 0;
                if (HidppExchange(h_main.h, ev_w.h, ev_r.h, req, pkt_len, slot, feat_idx, kSwId,
                                  false, rx, pkt_len, rd, err, 200) == HidppReplyKind::Ok && rd >= 7) {
                    got_battery = ParseHidpp20BatteryStatus(rx + 4, rd - 4, pct, charging);
                }
            }
        }
        if (is_hidpp20 && !got_battery) {
            if (resolve_feature(slot, 0x1001, feat_idx, rk, err)) {
                uint8_t req[20]{};
                BuildHidpp20Request(rid, slot, feat_idx, 0x00, kSwId, nullptr, 0, req, pkt_len);
                uint8_t rx[20]{};
                DWORD rd = 0;
                if (HidppExchange(h_main.h, ev_w.h, ev_r.h, req, pkt_len, slot, feat_idx, kSwId,
                                  false, rx, pkt_len, rd, err, 200) == HidppReplyKind::Ok && rd >= 7) {
                    got_battery = ParseHidpp20BatteryVoltage(rx + 4, rd - 4, pct, charging);
                }
            }
        }

        if (!got_battery) continue;

        // 5c. Optionally query Feature 0x0005 (DeviceTypeAndName) for per-slot name & kind
        std::wstring dev_name = primary->product;
        uint8_t dev_kind = ClassifyProductKind(dev_name, primary->vid, primary->pid,
                                               primary->caps.UsagePage, primary->caps.Usage);
        if (is_hidpp20) {
            uint8_t name_feat = 0;
            if (resolve_feature(slot, 0x0005, name_feat, rk, err)) {
                uint8_t req[20]{};
                uint8_t rx[20]{};
                DWORD rd = 0;
                // fn 0: GetCount
                BuildHidpp20Request(rid, slot, name_feat, 0x00, kSwId, nullptr, 0, req, pkt_len);
                if (HidppExchange(h_main.h, ev_w.h, ev_r.h, req, pkt_len, slot, name_feat, kSwId,
                                  false, rx, pkt_len, rd, err, 150) == HidppReplyKind::Ok && rd >= 5) {
                    const size_t total_chars = std::min<size_t>(rx[4], 48);
                    const size_t chunk_cap = use_long ? 16u : 3u;
                    std::string utf8_name;
                    utf8_name.reserve(total_chars);
                    for (size_t off = 0; off < total_chars; off += chunk_cap) {
                        const uint8_t p[1] = {static_cast<uint8_t>(off)};
                        BuildHidpp20Request(rid, slot, name_feat, 0x01, kSwId, p, 1, req, pkt_len);
                        if (HidppExchange(h_main.h, ev_w.h, ev_r.h, req, pkt_len, slot, name_feat, kSwId,
                                          false, rx, pkt_len, rd, err, 150) != HidppReplyKind::Ok || rd < 5) {
                            break;
                        }
                        const size_t take = std::min<size_t>(total_chars - off, std::min<size_t>(chunk_cap, rd - 4));
                        for (size_t i = 0; i < take; ++i) {
                            const char c = static_cast<char>(rx[4 + i]);
                            if (c == '\0') break;
                            utf8_name.push_back(c);
                        }
                    }
                    if (!utf8_name.empty()) {
                        dev_name = Utf8ToWide(utf8_name);
                    }
                }
                // fn 2: GetDeviceType
                BuildHidpp20Request(rid, slot, name_feat, 0x02, kSwId, nullptr, 0, req, pkt_len);
                if (HidppExchange(h_main.h, ev_w.h, ev_r.h, req, pkt_len, slot, name_feat, kSwId,
                                  false, rx, pkt_len, rd, err, 150) == HidppReplyKind::Ok && rd >= 5) {
                    dev_kind = MapLogitechDeviceTypeToKind(rx[4], dev_kind);
                }
            }
        }

        if (dev_kind == 0) {
            dev_kind = ClassifyProductKind(dev_name, primary->vid, primary->pid,
                                           primary->caps.UsagePage, primary->caps.Usage);
        }
        BatteryDeviceInfo info;
        info.kind = (dev_kind == 0) ? 2 : dev_kind;
        info.name = NormalizeWirelessDeviceName(primary->vid, primary->pid, dev_name, info.kind);
        info.percent = pct;
        info.charging = charging;
        info.transport = BatteryTransport::Wireless24G;
        info.device_id = make_slot_id(slot);
        live_readings.push_back(std::move(info));
    }
}

// ---------------------------------------------------------------------------
// 6. Compx / Nordic / Telink 17-byte 2.4G Protocol (RID 0x08, Cmd 0x04)
//    Covers VXE, ATK, Attack Shark, MCHOSE, Zaopin, Darmoshark, Keychron M-series
// ---------------------------------------------------------------------------
bool ProbeCompxWireless(const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (node.caps.InputReportByteLength != 17 || node.caps.OutputReportByteLength != 17) return false;

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return false;

    uint8_t req[17]{};
    BuildCompxBatteryRequest(req);
    if (!WriteOverlapped(h.h, ev_w.h, req, sizeof(req), 200)) return false;

    const uint64_t deadline = GetTickCount64() + 300;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t now = GetTickCount64();
        if (now >= deadline) break;
        uint8_t rx[17]{};
        DWORD rd = 0;
        if (!ReadOverlappedOnce(h.h, ev_r.h, rx, sizeof(rx), static_cast<DWORD>(deadline - now), rd)) break;

        int pct = -1;
        bool charging = false;
        if (ParseCompxBatteryResponse(rx, rd, pct, charging)) {
            const uint8_t kind = ClassifyProductKind(node.product, node.vid, node.pid,
                                                     node.caps.UsagePage, node.caps.Usage);
            out_info.kind = (kind == 0) ? 2 : kind;
            out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, out_info.kind);
            out_info.percent = pct;
            out_info.charging = charging;
            out_info.transport = BatteryTransport::Wireless24G;
            out_info.device_id = MakeDeviceId(L"compx", node.vid, node.pid);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 7. SteelSeries Wireless Mice (0x92 / 0xD2) & Arctis Nova Pro Base (0x06 0xB0)
// ---------------------------------------------------------------------------
bool ProbeSteelSeries(const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (node.caps.InputReportByteLength < 32 || node.caps.OutputReportByteLength < 32 ||
        node.caps.InputReportByteLength > 128 || node.caps.OutputReportByteLength > 128) {
        return false;
    }

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return false;

    const size_t out_len = node.caps.OutputReportByteLength;
    const size_t in_len = node.caps.InputReportByteLength;

    if (IsSteelSeriesNovaProPid(node.pid)) {
        std::vector<uint8_t> req(out_len, 0);
        const size_t off = (out_len == 65) ? 1u : 0u;
        req[off] = 0x06;
        req[off + 1] = 0xB0;
        if (!WriteOverlapped(h.h, ev_w.h, req.data(), req.size(), 200)) return false;

        const uint64_t deadline = GetTickCount64() + 300;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint64_t now = GetTickCount64();
            if (now >= deadline) break;
            std::vector<uint8_t> rx(in_len, 0);
            DWORD rd = 0;
            if (!ReadOverlappedOnce(h.h, ev_r.h, rx.data(), rx.size(), static_cast<DWORD>(deadline - now), rd)) break;
            int pct = -1;
            if (ParseSteelSeriesNovaProResponse(rx.data(), rd, pct)) {
                out_info.kind = 1;
                out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 1);
                out_info.percent = pct;
                out_info.charging = false;
                out_info.transport = BatteryTransport::Wireless24G;
                out_info.device_id = MakeDeviceId(L"steelseries", node.vid, node.pid);
                return true;
            }
        }
        return false;
    }

    // SteelSeries wireless mice (Aerox, Rival, Prime Wireless)
    const uint8_t kind_hint = ClassifyProductKind(node.product, node.vid, node.pid,
                                                  node.caps.UsagePage, node.caps.Usage);
    if (kind_hint == 1 || kind_hint == 3) return false; // Skip unrelated SteelSeries headsets/keyboards

    for (const uint8_t cmd : {static_cast<uint8_t>(0x92), static_cast<uint8_t>(0xD2)}) {
        std::vector<uint8_t> req(out_len, 0);
        BuildSteelSeriesMouseBatteryRequest(cmd, req.data(), req.size());
        if (!WriteOverlapped(h.h, ev_w.h, req.data(), req.size(), 200)) continue;

        const uint64_t deadline = GetTickCount64() + 260;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint64_t now = GetTickCount64();
            if (now >= deadline) break;
            std::vector<uint8_t> rx(in_len, 0);
            DWORD rd = 0;
            if (!ReadOverlappedOnce(h.h, ev_r.h, rx.data(), rx.size(), static_cast<DWORD>(deadline - now), rd)) break;

            int pct = -1;
            bool charging = false;
            if (ParseSteelSeriesMouseBatteryResponse(rx.data(), rd, cmd, pct, charging)) {
                out_info.kind = 2;
                out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 2);
                out_info.percent = pct;
                out_info.charging = charging;
                out_info.transport = BatteryTransport::Wireless24G;
                out_info.device_id = MakeDeviceId(L"steelseries", node.vid, node.pid);
                return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 8. Corsair Void / HS70 Wireless Headsets (0x1B1C, 0xC9 0x64 -> 0x64)
// ---------------------------------------------------------------------------
bool ProbeCorsairVoidHeadset(const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (node.caps.OutputReportByteLength < 2 || node.caps.InputReportByteLength < 5 ||
        node.caps.OutputReportByteLength > 128 || node.caps.InputReportByteLength > 128) {
        return false;
    }

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return false;

    std::vector<uint8_t> req(node.caps.OutputReportByteLength, 0);
    req[0] = 0xC9;
    req[1] = 0x64;
    if (!WriteOverlapped(h.h, ev_w.h, req.data(), req.size(), 200)) return false;

    const uint64_t deadline = GetTickCount64() + 300;
    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint64_t now = GetTickCount64();
        if (now >= deadline) break;
        std::vector<uint8_t> rx(node.caps.InputReportByteLength, 0);
        DWORD rd = 0;
        if (!ReadOverlappedOnce(h.h, ev_r.h, rx.data(), rx.size(), static_cast<DWORD>(deadline - now), rd)) break;

        int pct = -1;
        bool charging = false;
        if (ParseCorsairVoidStatusResponse(rx.data(), rd, pct, charging)) {
            out_info.kind = 1;
            out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 1);
            out_info.percent = pct;
            out_info.charging = charging;
            out_info.transport = BatteryTransport::Wireless24G;
            out_info.device_id = MakeDeviceId(L"corsair", node.vid, node.pid);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 9. HyperX Cloud Alpha Wireless (0x03F0:0x098D, 0x21 0xBB 0x0B)
// ---------------------------------------------------------------------------
bool ProbeHyperXHeadset(const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (node.caps.OutputReportByteLength < 20 || node.caps.InputReportByteLength < 20 ||
        node.caps.OutputReportByteLength > 128 || node.caps.InputReportByteLength > 128) {
        return false;
    }

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_w(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_w.Valid() || !ev_r.Valid()) return false;

    std::vector<uint8_t> req(node.caps.OutputReportByteLength, 0);
    req[0] = 0x21;
    req[1] = 0xBB;
    req[2] = 0x0B;
    if (!WriteOverlapped(h.h, ev_w.h, req.data(), req.size(), 200)) return false;

    const uint64_t deadline = GetTickCount64() + 300;
    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint64_t now = GetTickCount64();
        if (now >= deadline) break;
        std::vector<uint8_t> rx(node.caps.InputReportByteLength, 0);
        DWORD rd = 0;
        if (!ReadOverlappedOnce(h.h, ev_r.h, rx.data(), rx.size(), static_cast<DWORD>(deadline - now), rd)) break;

        int pct = -1;
        if (ParseHyperXCloudAlphaResponse(rx.data(), rd, pct)) {
            out_info.kind = 1;
            out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 1);
            out_info.percent = pct;
            out_info.charging = false;
            out_info.transport = BatteryTransport::Wireless24G;
            out_info.device_id = MakeDeviceId(L"hyperx", node.vid, node.pid);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 10. Sony DualSense & DualShock 4 Passive HID Input Report Reader (0x054C)
// ---------------------------------------------------------------------------
bool ProbeSonyController(const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (node.caps.InputReportByteLength < 32 || node.caps.InputReportByteLength > 128) return false;

    ScopedHandle h(CreateFileW(node.path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!h.Valid()) return false;

    ScopedHandle ev_r(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev_r.Valid()) return false;

    std::vector<uint8_t> rx(node.caps.InputReportByteLength, 0);
    DWORD rd = 0;
    if (!ReadOverlappedOnce(h.h, ev_r.h, rx.data(), rx.size(), 120, rd)) return false;

    int pct = -1;
    bool charging = false;
    const bool ok = IsSonyDualSensePid(node.pid)
                        ? ParseDualSenseInputReport(rx.data(), rd, pct, charging)
                        : ParseDualShock4InputReport(rx.data(), rd, pct, charging);
    if (!ok) return false;

    out_info.kind = 4;
    out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, 4);
    out_info.percent = pct;
    out_info.charging = charging;
    out_info.transport = BatteryTransport::Wireless24G;
    out_info.device_id = MakeDeviceId(L"sony", node.vid, node.pid);
    return true;
}

// ---------------------------------------------------------------------------
// 11. Standard USB-IF HID Battery fallback (UsagePage 0x0085 & 0x0006/0x0020)
//     Supports both Feature reports and Input reports (via HidD_GetInputReport).
// ---------------------------------------------------------------------------
bool ProbeStandardHidBattery(WinApis& api, const HidInterfaceNode& node, BatteryDeviceInfo& out_info) {
    if (!api.HidP_GetValueCaps || !api.HidP_GetUsageValue) return false;
    const bool has_feat = api.HidD_GetFeature && node.caps.NumberFeatureValueCaps > 0 &&
                          node.caps.FeatureReportByteLength >= 2 && node.caps.FeatureReportByteLength <= 256;
    const bool has_in = api.HidD_GetInputReport && node.caps.NumberInputValueCaps > 0 &&
                        node.caps.InputReportByteLength >= 2 && node.caps.InputReportByteLength <= 256;
    if (!has_feat && !has_in) return false;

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

    auto try_report_type = [&](int report_type, USHORT num_caps, USHORT rep_len) -> bool {
        if (num_caps == 0 || rep_len < 2 || rep_len > 256) return false;
        USHORT vc_count = num_caps;
        std::vector<HidpValueCaps> vcaps(vc_count);
        if (api.HidP_GetValueCaps(report_type, vcaps.data(), &vc_count, pp) != kHidpStatusSuccess) {
            return false;
        }

        const HidpValueCaps* matched = nullptr;
        const HidpValueCaps* chg_cap = nullptr;
        for (USHORT i = 0; i < vc_count; ++i) {
            const USHORT u = vcaps[i].IsRange ? vcaps[i].Range.UsageMin : vcaps[i].NotRange.Usage;
            if (!matched) {
                if ((vcaps[i].UsagePage == 0x0085 && (u == 0x0065 || u == 0x0066)) ||
                    (vcaps[i].UsagePage == 0x0006 && u == 0x0020)) {
                    matched = &vcaps[i];
                }
            }
            if (!chg_cap && vcaps[i].UsagePage == 0x0085 && u == 0x0044) {
                chg_cap = &vcaps[i];
            }
        }
        if (!matched) return false;

        std::vector<uint8_t> rep(rep_len, 0);
        rep[0] = matched->ReportID;
        const BOOLEAN ok = (report_type == kHidpFeature)
                               ? api.HidD_GetFeature(h.h, rep.data(), static_cast<ULONG>(rep.size()))
                               : api.HidD_GetInputReport(h.h, rep.data(), static_cast<ULONG>(rep.size()));
        if (!ok) return false;

        const USHORT usage = matched->IsRange ? matched->Range.UsageMin : matched->NotRange.Usage;
        ULONG raw_val = 0;
        if (api.HidP_GetUsageValue(report_type, matched->UsagePage, matched->LinkCollection, usage, &raw_val,
                                   pp, reinterpret_cast<PCHAR>(rep.data()),
                                   static_cast<ULONG>(rep.size())) != kHidpStatusSuccess) {
            return false;
        }

        int pct = static_cast<int>(raw_val);
        if (matched->LogicalMax > 0 && matched->LogicalMax != 100 && matched->LogicalMax > matched->LogicalMin) {
            const double span = static_cast<double>(matched->LogicalMax - matched->LogicalMin);
            pct = static_cast<int>(std::lround(static_cast<double>(static_cast<LONG>(raw_val) - matched->LogicalMin) * 100.0 / span));
        }
        pct = std::clamp(pct, 0, 100);
        // Ignore uninitialized 0% readings on Input reports / Battery Strength page.
        if (pct == 0 && (report_type == kHidpInput || matched->UsagePage == 0x0006)) return false;

        bool charging = false;
        if (chg_cap && chg_cap->ReportID == matched->ReportID) {
            ULONG chg_raw = 0;
            if (api.HidP_GetUsageValue(report_type, 0x0085, chg_cap->LinkCollection, 0x0044, &chg_raw,
                                       pp, reinterpret_cast<PCHAR>(rep.data()),
                                       static_cast<ULONG>(rep.size())) == kHidpStatusSuccess) {
                charging = (chg_raw != 0);
            }
        }

        out_info.kind = ClassifyProductKind(node.product, node.vid, node.pid, node.caps.UsagePage, node.caps.Usage);
        out_info.name = NormalizeWirelessDeviceName(node.vid, node.pid, node.product, out_info.kind);
        out_info.percent = pct;
        out_info.charging = charging;
        out_info.transport = BatteryTransport::Wireless24G;
        out_info.device_id = MakeDeviceId(L"hidbat", node.vid, node.pid);
        return true;
    };

    if (has_feat && try_report_type(kHidpFeature, node.caps.NumberFeatureValueCaps, node.caps.FeatureReportByteLength)) {
        return true;
    }
    if (has_in && try_report_type(kHidpInput, node.caps.NumberInputValueCaps, node.caps.InputReportByteLength)) {
        return true;
    }
    return false;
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
             L"Razer ", L"Flydigi ", L"Logitech ", L"SteelSeries ", L"CORSAIR ", L"Corsair ", L"HyperX ",
             L"2.4GHz Wireless Receiver", L"2.4G Wireless Receiver", L"2.4GHz Receiver", L"2.4G Receiver",
             L"2.4G Dongle", L"2.4GHz", L"2.4G",
             L"Lightspeed Receiver", L"Logi Bolt Receiver", L"Unifying Receiver",
             L"Wireless Receiver", L"Wireless Dongle", L"USB Receiver",
             L"HyperSpeed", L"Gaming Mouse", L"Gaming Headset", L"Gaming Keyboard",
             L"Wireless", L"Receiver", L"Dongle", L"2.4"}) {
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

void BuildSonixHfdInfoRequest(uint8_t out_buf[33]) noexcept {
    std::memset(out_buf, 0, 33);
    out_buf[0] = 0x00; // HID Report ID
    out_buf[1] = 0xAA;
    out_buf[2] = 0x10;
    out_buf[3] = 0x18;
    uint32_t sum = 0;
    for (int i = 1; i < 32; ++i) sum += out_buf[i];
    out_buf[32] = static_cast<uint8_t>(sum & 0xFFu);
}

bool ParseSonixHfdInfoResponse(const uint8_t* raw, size_t len,
                               int& out_pct, bool& out_charging,
                               uint16_t* out_inner_vid,
                               uint16_t* out_inner_pid) noexcept {
    if (!raw || len < 27) return false;
    const uint8_t* p = nullptr;
    size_t avail = 0;
    if (len >= 28 && raw[0] == 0x00 && raw[1] == 0x55 && raw[2] == 0x10) {
        p = raw + 1;
        avail = len - 1;
    } else if (raw[0] == 0x55 && raw[1] == 0x10) {
        p = raw;
        avail = len;
    } else {
        return false;
    }
    if (avail < 27) return false;
    if (p[2] != 0x18 && p[2] != 0x38) return false;

    const uint8_t level = p[25];
    if (level == 0 || level > 100) return false;

    out_pct = static_cast<int>(level);
    // Live-verified on Sonix/HFD (0C45:FEFE): p[26] = 0x00 discharging, 0x01 charging, 0x02 full/charging.
    out_charging = (p[26] == 0x01 || p[26] == 0x02);
    if (out_inner_vid) *out_inner_vid = static_cast<uint16_t>((static_cast<uint16_t>(p[11]) << 8) | p[12]);
    if (out_inner_pid) *out_inner_pid = static_cast<uint16_t>((static_cast<uint16_t>(p[13]) << 8) | p[14]);
    return true;
}

void BuildSonixNativeBatteryRequest(uint8_t out_buf[33]) noexcept {
    std::memset(out_buf, 0, 33);
    out_buf[0] = 0x00;
    out_buf[1] = 0x20;
    out_buf[2] = 0x01;
    out_buf[32] = 0x21;
}

bool ParseSonixNativeBatteryResponse(const uint8_t* raw, size_t len, int& out_pct) noexcept {
    if (!raw || len < 4) return false;
    const uint8_t* p = nullptr;
    size_t avail = 0;
    if (len >= 5 && raw[0] == 0x00 && raw[1] == 0x20 && raw[2] == 0x01) {
        p = raw + 1;
        avail = len - 1;
    } else if (raw[0] == 0x20 && raw[1] == 0x01) {
        p = raw;
        avail = len;
    } else {
        return false;
    }
    if (avail < 4 || p[3] == 0 || p[3] > 100) return false;
    out_pct = static_cast<int>(p[3]);
    return true;
}

void BuildHidpp20Request(uint8_t report_id, uint8_t dev_idx, uint8_t feat_idx,
                         uint8_t fn_id, uint8_t sw_id,
                         const uint8_t* params, size_t param_len,
                         uint8_t* out_buf, size_t out_len) noexcept {
    if (!out_buf || out_len < 7) return;
    std::memset(out_buf, 0, out_len);
    out_buf[0] = report_id;
    out_buf[1] = dev_idx;
    out_buf[2] = feat_idx;
    out_buf[3] = static_cast<uint8_t>(((fn_id & 0x0Fu) << 4) | (sw_id & 0x0Fu));
    if (params && param_len > 0) {
        const size_t n = std::min(param_len, out_len - 4);
        std::memcpy(out_buf + 4, params, n);
    }
}

int EstimateLiPoPercentFromMv(uint16_t mv) noexcept {
    static constexpr struct { uint16_t mv; int pct; } kCurve[] = {
        {4186, 100}, {4067, 90}, {3989, 80}, {3922, 70}, {3859, 60},
        {3811, 50},  {3778, 40}, {3751, 30}, {3717, 20}, {3671, 10}, {3500, 0},
    };
    if (mv >= kCurve[0].mv) return 100;
    if (mv <= kCurve[std::size(kCurve) - 1].mv) return 0;
    for (size_t i = 0; i + 1 < std::size(kCurve); ++i) {
        if (mv >= kCurve[i + 1].mv) {
            const double num = static_cast<double>(mv - kCurve[i + 1].mv);
            const double den = static_cast<double>(kCurve[i].mv - kCurve[i + 1].mv);
            const double frac = (den > 0.0) ? (num / den) : 0.0;
            return std::clamp<int>(static_cast<int>(std::lround(kCurve[i + 1].pct + frac * (kCurve[i].pct - kCurve[i + 1].pct))), 0, 100);
        }
    }
    return 0;
}

bool ParseHidpp20UnifiedBattery(const uint8_t* params, size_t param_len,
                                int& out_pct, bool& out_charging) noexcept {
    if (!params || param_len < 3) return false;
    const uint8_t pct_raw = params[0];
    const uint8_t lvl_mask = params[1];
    const uint8_t status = params[2];
    if (status >= 5) return false; // 5=invalid battery, 6=thermal error

    int pct = -1;
    if (pct_raw >= 1 && pct_raw <= 100) {
        pct = static_cast<int>(pct_raw);
    } else if (lvl_mask != 0) {
        if (lvl_mask & 0x08u) pct = 90;
        else if (lvl_mask & 0x04u) pct = 50;
        else if (lvl_mask & 0x02u) pct = 20;
        else if (lvl_mask & 0x01u) pct = 5;
    } else {
        return false;
    }

    out_pct = std::clamp(pct, 0, 100);
    out_charging = (status >= 1 && status <= 4);
    return true;
}

bool ParseHidpp20BatteryStatus(const uint8_t* params, size_t param_len,
                               int& out_pct, bool& out_charging) noexcept {
    if (!params || param_len < 3) return false;
    const uint8_t pct_raw = params[0];
    const uint8_t status = params[2];
    if (pct_raw == 0 || pct_raw > 100 || status >= 5) return false;
    out_pct = static_cast<int>(pct_raw);
    out_charging = (status >= 1 && status <= 4);
    return true;
}

bool ParseHidpp20BatteryVoltage(const uint8_t* params, size_t param_len,
                                int& out_pct, bool& out_charging) noexcept {
    if (!params || param_len < 3) return false;
    const uint16_t mv = static_cast<uint16_t>((static_cast<uint16_t>(params[0]) << 8) | params[1]);
    if (mv < 2500 || mv > 4600) return false;
    const uint8_t flags = params[2];
    out_pct = EstimateLiPoPercentFromMv(mv);
    out_charging = (flags & 0x80u) != 0;
    return true;
}

bool ParseHidpp10BatteryRegister(uint8_t reg_addr, const uint8_t* params, size_t param_len,
                                 int& out_pct, bool& out_charging) noexcept {
    if (!params || param_len < 3) return false;
    if (reg_addr == 0x0D) {
        const uint8_t pct = params[0];
        if (pct == 0 || pct > 100) return false;
        const uint8_t hi = params[2] & 0xF0u;
        out_pct = static_cast<int>(pct);
        out_charging = (hi == 0x10u || hi == 0x20u || hi == 0x30u);
        return true;
    }
    if (reg_addr == 0x07) {
        int pct = -1;
        switch (params[0]) {
        case 1: pct = 10; break;
        case 3: pct = 30; break;
        case 5: pct = 65; break;
        case 7: pct = 100; break;
        default: return false;
        }
        out_pct = pct;
        out_charging = (params[1] == 0x21 || params[1] == 0x22 || params[1] == 0x25 || params[1] == 0x26);
        return true;
    }
    return false;
}

void BuildCompxBatteryRequest(uint8_t out_buf[17]) noexcept {
    std::memset(out_buf, 0, 17);
    out_buf[0] = 0x08; // Report ID
    out_buf[1] = 0x04; // Get Battery Info
    uint32_t sum = 0;
    for (int i = 0; i < 16; ++i) sum += out_buf[i];
    out_buf[16] = static_cast<uint8_t>((0x55u - (sum & 0xFFu)) & 0xFFu);
}

bool ParseCompxBatteryResponse(const uint8_t* raw, size_t len,
                               int& out_pct, bool& out_charging) noexcept {
    if (!raw || len < 10) return false;
    if (raw[0] != 0x08 || raw[1] != 0x04) return false;
    if (raw[6] == 0 || raw[6] > 100) return false;
    out_pct = static_cast<int>(raw[6]);
    out_charging = (raw[7] != 0);
    return true;
}

void BuildSteelSeriesMouseBatteryRequest(uint8_t cmd, uint8_t* out_buf, size_t out_len) noexcept {
    if (!out_buf || out_len < 2) return;
    std::memset(out_buf, 0, out_len);
    if (out_len == 65) {
        out_buf[0] = 0x00;
        out_buf[1] = cmd;
    } else {
        out_buf[0] = cmd;
    }
}

bool ParseSteelSeriesMouseBatteryResponse(const uint8_t* raw, size_t len, uint8_t expected_cmd,
                                          int& out_pct, bool& out_charging) noexcept {
    if (!raw || len < 2) return false;
    const uint8_t* p = raw;
    size_t avail = len;
    if (len >= 3 && raw[0] == 0x00 && raw[1] == expected_cmd) {
        p = raw + 1;
        avail = len - 1;
    }
    if (avail < 2 || p[0] != expected_cmd) return false;

    const uint8_t v = p[1];
    if (v == 0x00 || v == 0xFF) return false;
    const bool charging = (v & 0x80u) != 0;
    const uint8_t raw_lvl = v & 0x7Fu;
    if (raw_lvl == 0 || raw_lvl > 21) return false;

    out_pct = std::clamp<int>((static_cast<int>(raw_lvl) - 1) * 5, 0, 100);
    out_charging = charging;
    return true;
}

bool ParseSteelSeriesNovaProResponse(const uint8_t* raw, size_t len, int& out_pct) noexcept {
    if (!raw || len < 16) return false;
    const uint8_t* p = raw;
    size_t avail = len;
    if (len >= 17 && raw[0] == 0x00 && raw[1] == 0x06 && raw[2] == 0xB0) {
        p = raw + 1;
        avail = len - 1;
    }
    if (avail < 16 || p[0] != 0x06 || p[1] != 0xB0) return false;
    if (p[15] == 0x01) return false; // Headset powered off or out of range
    if (p[6] > 8) return false;
    out_pct = std::clamp<int>((static_cast<int>(p[6]) * 100) / 8, 0, 100);
    return true;
}

bool ParseCorsairVoidStatusResponse(const uint8_t* raw, size_t len,
                                    int& out_pct, bool& out_charging) noexcept {
    if (!raw || len < 5 || raw[0] != 0x64) return false;
    if (raw[3] != 0xB1 && raw[3] != 0x10) return false; // 0xB1=wireless connected, 0x10=wired
    if (raw[4] == 0) return false;                      // 0=disconnected/off
    out_pct = std::clamp<int>(static_cast<int>(raw[2] & 0x7Fu), 0, 100);
    out_charging = (raw[4] == 4 || raw[4] == 5);
    return true;
}

bool ParseHyperXCloudAlphaResponse(const uint8_t* raw, size_t len, int& out_pct) noexcept {
    if (!raw || len < 4) return false;
    if (raw[0] != 0x21 || raw[1] != 0xBB || raw[2] != 0x0B) return false;
    if (raw[3] == 0 || raw[3] > 100) return false;
    out_pct = static_cast<int>(raw[3]);
    return true;
}

bool ParseDualSenseInputReport(const uint8_t* raw, size_t len,
                               int& out_pct, bool& out_charging) noexcept {
    if (!raw || len < 54) return false;
    size_t bat_idx = 0;
    if (raw[0] == 0x01 && len >= 54) {
        bat_idx = 53;
    } else if (raw[0] == 0x31 && len >= 55) {
        bat_idx = 54;
    } else {
        return false;
    }
    const uint8_t b = raw[bat_idx];
    const uint8_t lvl = b & 0x0Fu;
    const uint8_t state = (b >> 4) & 0x0Fu;
    if (state == 0x02) {
        out_pct = 100;
        out_charging = true;
        return true;
    }
    if (state == 0x00 || state == 0x01) {
        if (lvl > 10) return false;
        out_pct = std::clamp<int>((lvl == 10) ? 100 : (static_cast<int>(lvl) * 10 + 5), 0, 100);
        out_charging = (state == 0x01);
        return true;
    }
    return false;
}

bool ParseDualShock4InputReport(const uint8_t* raw, size_t len,
                                int& out_pct, bool& out_charging) noexcept {
    if (!raw || len < 31) return false;
    size_t bat_idx = 0;
    if (raw[0] == 0x01 && len >= 31) {
        bat_idx = 30;
    } else if (raw[0] == 0x11 && len >= 33) {
        bat_idx = 32;
    } else {
        return false;
    }
    const uint8_t b = raw[bat_idx];
    const bool cable = (b & 0x10u) != 0;
    const uint8_t lvl = b & 0x0Fu;
    if (cable) {
        if (lvl > 11) return false;
        out_pct = (lvl >= 11) ? 100 : std::clamp<int>(static_cast<int>(lvl) * 10, 0, 100);
        out_charging = true;
        return true;
    }
    if (lvl > 10) return false;
    out_pct = std::clamp<int>(static_cast<int>(lvl) * 10, 0, 100);
    out_charging = false;
    return true;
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
        const uint64_t ttl = (it->second.info.kind == 2 || it->second.info.kind == 3) ? kMouseTtlMs : kDefaultTtlMs;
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

    // 4. Sonix / HFD 2.4G tri-mode keyboards (0x0C45, UsagePage 0xFF60, 33-byte reports).
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidSonix && !n.is_ble_gatt &&
            n.caps.UsagePage == 0xFF60 &&
            n.caps.InputReportByteLength == 33 &&
            n.caps.OutputReportByteLength == 33) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (!handled_vidpids.insert(vp).second) continue;

            present_ids.insert(wireless::MakeDeviceId(L"sonix", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeSonixHfdKeyboard(n, info)) {
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 5. Logitech HID++ 2.0 & 1.0 receivers/devices (0x046D, UsagePage 0xFF00 / 0xFF43).
    std::unordered_map<uint32_t, std::vector<const wireless::HidInterfaceNode*>> logi_groups;
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidLogitech && !n.is_ble_gatt &&
            (n.caps.UsagePage == 0xFF00 || n.caps.UsagePage == 0xFF43) &&
            ((n.caps.InputReportByteLength == 20 && n.caps.OutputReportByteLength == 20) ||
             (n.caps.InputReportByteLength == 7 && n.caps.OutputReportByteLength == 7))) {
            logi_groups[wireless::VidPidKey(n.vid, n.pid)].push_back(&n);
        }
    }
    for (const auto& [vp, group] : logi_groups) {
        handled_vidpids.insert(vp);
        wireless::ProbeLogitechHidpp(group, present_ids, live_readings);
    }

    // 6. Compx / Nordic / Telink 17-byte 2.4G wireless peripherals (RID 0x08, Cmd 0x04).
    for (const auto& n : nodes) {
        if (!n.is_ble_gatt && wireless::IsCompxVendor(n.vid) &&
            n.caps.UsagePage >= 0xFF00 &&
            n.caps.InputReportByteLength == 17 &&
            n.caps.OutputReportByteLength == 17) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (!handled_vidpids.insert(vp).second) continue;

            present_ids.insert(wireless::MakeDeviceId(L"compx", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeCompxWireless(n, info)) {
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 7. SteelSeries wireless mice & Arctis Nova Pro Wireless base station (0x1038).
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidSteelSeries && !n.is_ble_gatt &&
            n.caps.UsagePage >= 0xFF00 &&
            n.caps.InputReportByteLength >= 32 &&
            n.caps.OutputReportByteLength >= 32) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (handled_vidpids.contains(vp)) continue;

            present_ids.insert(wireless::MakeDeviceId(L"steelseries", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeSteelSeries(n, info)) {
                handled_vidpids.insert(vp);
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 8. Corsair Void / HS70 wireless headsets (0x1B1C).
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidCorsair && !n.is_ble_gatt &&
            wireless::IsCorsairVoidPid(n.pid) &&
            n.caps.UsagePage >= 0xFF00) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (!handled_vidpids.insert(vp).second) continue;

            present_ids.insert(wireless::MakeDeviceId(L"corsair", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeCorsairVoidHeadset(n, info)) {
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 9. HyperX Cloud Alpha Wireless headset (0x03F0:0x098D).
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidHpHyperX && n.pid == wireless::kPidHyperXCloudAlpha &&
            !n.is_ble_gatt && n.caps.UsagePage >= 0xFF00) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (!handled_vidpids.insert(vp).second) continue;

            present_ids.insert(wireless::MakeDeviceId(L"hyperx", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeHyperXHeadset(n, info)) {
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 10. Sony DualSense & DualShock 4 passive HID input reports (0x054C).
    for (const auto& n : nodes) {
        if (n.vid == wireless::kVidSony &&
            (wireless::IsSonyDualSensePid(n.pid) || wireless::IsSonyDualShock4Pid(n.pid)) &&
            n.caps.UsagePage == 0x0001 && n.caps.Usage == 0x0005) {
            const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
            if (!handled_vidpids.insert(vp).second) continue;

            present_ids.insert(wireless::MakeDeviceId(L"sony", n.vid, n.pid));
            BatteryDeviceInfo info;
            if (wireless::ProbeSonyController(n, info)) {
                has_vendor_gamepad = true;
                live_readings.push_back(std::move(info));
            }
        }
    }

    // 11. Standard USB-IF HID Battery fallback (UsagePage 0x0085 & 0x0006/0x0020).
    for (const auto& n : nodes) {
        if (n.is_ble_gatt) continue;
        const uint32_t vp = wireless::VidPidKey(n.vid, n.pid);
        if (handled_vidpids.contains(vp)) continue;

        BatteryDeviceInfo info;
        if (wireless::ProbeStandardHidBattery(api, n, info)) {
            handled_vidpids.insert(vp);
            present_ids.insert(info.device_id);
            if (info.kind == 4) has_vendor_gamepad = true;
            live_readings.push_back(std::move(info));
        }
    }

    // 12. Generic XInput Wireless fallback (skips WIRED dongles and vendor-handled gamepads).
    wireless::ProbeXInputWireless(api, has_vendor_gamepad, present_ids, live_readings);

    s_last_result = s_sleep_cache.Update(present_ids, live_readings, now_ms);
    s_last_poll_ms = now_ms;
    return s_last_result;
}

} // namespace pulse::desktop::live
