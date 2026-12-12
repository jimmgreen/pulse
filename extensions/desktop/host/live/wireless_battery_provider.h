// wireless_battery_provider.h - Native Win32 HID & XInput wireless peripheral battery provider
// supporting multi-vendor 2.4G receivers (Logitech HID++, Razer HyperSpeed & Barracuda X,
// Sonix/HFD tri-mode keyboards, Compx/Nordic/Telink mice, SteelSeries, Corsair, HyperX,
// Flydigi V2, Sony DualSense/DS4) plus standard USB-IF HID Battery and XInput fallbacks.
#pragma once

#include "host/live/widget_live_extras.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pulse::desktop::live {

namespace wireless {

uint16_t Crc16Xmodem(const uint8_t* data, size_t len) noexcept;

std::wstring NormalizeWirelessDeviceName(uint16_t vid, uint16_t pid,
                                         std::wstring_view raw_product, uint8_t kind);

// Razer 90-byte feature report (+1 byte report ID = 91 bytes total)
void BuildRazerFeatureRequest(uint8_t tx_id, uint8_t cmd_class, uint8_t cmd_id,
                              uint8_t data_size, uint8_t out_buf[91]) noexcept;
bool ParseRazerBatteryResponse(const uint8_t resp[91], int& out_pct) noexcept;
bool ParseRazerChargingResponse(const uint8_t resp[91], bool& out_charging) noexcept;

// Razer Barracuda X 2.4 (YS-Tech 0x1532:0x0550 & Macronix 0x1532:0x0552)
void BuildBarracudaYsTechFrame(uint8_t group, uint8_t seq,
                               const uint8_t* body, size_t body_len,
                               uint8_t out_frame[64]) noexcept;
void BuildBarracudaMacronixFrame(uint8_t group, uint8_t seq,
                                 const uint8_t* body, size_t body_len,
                                 uint8_t out_frame[64]) noexcept;

class BarracudaFrameStream {
public:
    void FeedChunk(const uint8_t* chunk, size_t len);
    bool PopFrame(std::vector<uint8_t>& out_frame);
    void Reset() noexcept { buf_.clear(); }

private:
    std::vector<uint8_t> buf_;
};

bool ParseBarracudaCustomerReply(const std::vector<uint8_t>& frame,
                                 uint8_t expected_cmd, uint8_t& out_val) noexcept;

// Flydigi V2 HID protocol (0x37D7:0x2401 Vader 5 Pro / Apex series, UsagePage 0xFFA0)
void BuildFlydigiV2InfoRequest(uint8_t report_id, uint8_t* out_buf, size_t len) noexcept;
bool ParseFlydigiV2InfoResponse(const uint8_t* raw, size_t len,
                                int& out_pct, bool& out_charging) noexcept;

// Sonix / HFD 2.4G tri-mode keyboards (0x0C45, UsagePage 0xFF60, 33-byte reports:
// e.g. 1stPlayer NEO series, AJAZZ, AULA, Epomaker, Chilkey, Weikav)
void BuildSonixHfdInfoRequest(uint8_t out_buf[33]) noexcept;
bool ParseSonixHfdInfoResponse(const uint8_t* raw, size_t len,
                               int& out_pct, bool& out_charging,
                               uint16_t* out_inner_vid = nullptr,
                               uint16_t* out_inner_pid = nullptr) noexcept;
void BuildSonixNativeBatteryRequest(uint8_t out_buf[33]) noexcept;
bool ParseSonixNativeBatteryResponse(const uint8_t* raw, size_t len, int& out_pct) noexcept;

// Logitech HID++ 2.0 & HID++ 1.0 (0x046D: LIGHTSPEED, Unifying, Logi Bolt)
void BuildHidpp20Request(uint8_t report_id, uint8_t dev_idx, uint8_t feat_idx,
                         uint8_t fn_id, uint8_t sw_id,
                         const uint8_t* params, size_t param_len,
                         uint8_t* out_buf, size_t out_len) noexcept;
int EstimateLiPoPercentFromMv(uint16_t mv) noexcept;
bool ParseHidpp20UnifiedBattery(const uint8_t* params, size_t param_len,
                                int& out_pct, bool& out_charging) noexcept;
bool ParseHidpp20BatteryStatus(const uint8_t* params, size_t param_len,
                               int& out_pct, bool& out_charging) noexcept;
bool ParseHidpp20BatteryVoltage(const uint8_t* params, size_t param_len,
                                int& out_pct, bool& out_charging) noexcept;
bool ParseHidpp10BatteryRegister(uint8_t reg_addr, const uint8_t* params, size_t param_len,
                                 int& out_pct, bool& out_charging) noexcept;

// Compx / Nordic / Telink 17-byte 2.4G protocol (Report ID 0x08, Cmd 0x04:
// e.g. VXE, ATK, Attack Shark, MCHOSE, Zaopin, Darmoshark, Keychron M-series)
void BuildCompxBatteryRequest(uint8_t out_buf[17]) noexcept;
bool ParseCompxBatteryResponse(const uint8_t* raw, size_t len,
                               int& out_pct, bool& out_charging) noexcept;

// SteelSeries wireless mice (0x92 / 0xD2) & Arctis Nova Pro Wireless base station (0x06 0xB0)
void BuildSteelSeriesMouseBatteryRequest(uint8_t cmd, uint8_t* out_buf, size_t out_len) noexcept;
bool ParseSteelSeriesMouseBatteryResponse(const uint8_t* raw, size_t len, uint8_t expected_cmd,
                                          int& out_pct, bool& out_charging) noexcept;
bool ParseSteelSeriesNovaProResponse(const uint8_t* raw, size_t len, int& out_pct) noexcept;

// Corsair Void / Void Pro / Void Elite / HS70 wireless headsets (0xC9 0x64 -> 0x64 report)
bool ParseCorsairVoidStatusResponse(const uint8_t* raw, size_t len,
                                    int& out_pct, bool& out_charging) noexcept;

// HyperX Cloud Alpha Wireless (0x21 0xBB 0x0B)
bool ParseHyperXCloudAlphaResponse(const uint8_t* raw, size_t len, int& out_pct) noexcept;

// Sony DualSense & DualShock 4 passive HID input reports (USB & Bluetooth)
bool ParseDualSenseInputReport(const uint8_t* raw, size_t len,
                               int& out_pct, bool& out_charging) noexcept;
bool ParseDualShock4InputReport(const uint8_t* raw, size_t len,
                                int& out_pct, bool& out_charging) noexcept;

// Sleep-grace cache: preserves last valid reading while USB receiver stays plugged in,
// hides immediately on dongle unplug, and expires after device sleep TTL.
class WirelessSleepCache {
public:
    static constexpr uint64_t kMouseTtlMs = 480000ull;   // 8 minutes for wireless mice
    static constexpr uint64_t kDefaultTtlMs = 240000ull; // 4 minutes for headsets/keyboards/controllers

    std::vector<BatteryDeviceInfo> Update(const std::unordered_set<std::wstring>& present_ids,
                                          const std::vector<BatteryDeviceInfo>& live_readings,
                                          uint64_t now_ms);
    void Clear() noexcept { entries_.clear(); }

private:
    struct Entry {
        BatteryDeviceInfo info;
        uint64_t last_seen_ms = 0;
    };
    std::unordered_map<std::wstring, Entry> entries_;
};

} // namespace wireless

// Enumerates and polls connected 2.4G / USB wireless peripheral batteries.
// Safe to call from multiple background monitors; uses a mutex and 8s freshness cache.
std::vector<BatteryDeviceInfo> QueryWireless24GBatteries(bool force_refresh = false);

} // namespace pulse::desktop::live
