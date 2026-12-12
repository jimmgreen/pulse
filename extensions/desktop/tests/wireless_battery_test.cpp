// wireless_battery_test.cpp - Unit tests for 2.4G wireless peripheral battery protocols,
// sleep-grace cache, device naming, WidgetPrefs backwards compatibility, and optional --live probe.
#include "host/live/wireless_battery_provider.h"
#include "host/render/desktop_renderer.h"
#include "ipc/widget_prefs.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

using namespace pulse::desktop;
using namespace pulse::desktop::live;
using namespace pulse::desktop::live::wireless;

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const char* msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", msg);
    }
}

void TestCrc16Xmodem() {
    const uint8_t sample[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    Check(Crc16Xmodem(sample, sizeof(sample)) == 0x31C3u, "CRC16-XMODEM standard test vector 0x31C3");
    Check(Crc16Xmodem(nullptr, 0) == 0u, "CRC16-XMODEM null/empty returns 0");
}

void TestRazerMouseProtocol() {
    uint8_t req[91]{};
    BuildRazerFeatureRequest(0x1F, 0x07, 0x80, 0x02, req);
    Check(req[0] == 0x00 && req[1] == 0x00 && req[2] == 0x1F, "Razer feature request header bytes");
    Check(req[6] == 0x02 && req[7] == 0x07 && req[8] == 0x80, "Razer feature request class/cmd");
    uint8_t expected_crc = 0x02u ^ 0x07u ^ 0x80u;
    Check(req[89] == expected_crc, "Razer feature request XOR checksum at byte 89");

    // Live verified Basilisk V3 X response: 02 1f 00 00 00 02 07 80 00 49 ... -> 29%
    uint8_t resp[91]{};
    resp[1] = 0x02;
    resp[2] = 0x1F;
    resp[6] = 0x02;
    resp[7] = 0x07;
    resp[8] = 0x80;
    resp[10] = 0x49;
    int pct = -1;
    Check(ParseRazerBatteryResponse(resp, pct) && pct == 29, "Razer battery 0x49 parses as 29%");

    resp[10] = 0xFF;
    Check(ParseRazerBatteryResponse(resp, pct) && pct == 100, "Razer battery 0xFF parses as 100%");

    resp[10] = 0x00;
    Check(!ParseRazerBatteryResponse(resp, pct), "Razer battery raw=0 rejected as sleeping/unreachable");

    resp[10] = 0x80;
    resp[1] = 0x05;
    Check(!ParseRazerBatteryResponse(resp, pct), "Razer battery status!=0x02 rejected");

    uint8_t chg[91]{};
    chg[1] = 0x02;
    chg[7] = 0x07;
    chg[8] = 0x84;
    chg[10] = 0x01;
    bool charging = false;
    Check(ParseRazerChargingResponse(chg, charging) && charging, "Razer charging=1 parses true");

    chg[1] = 0x05; // unsupported on AA mouse
    Check(!ParseRazerChargingResponse(chg, charging), "Razer charging status=0x05 ignored gracefully");
}

void TestBarracudaHeadsetProtocol() {
    uint8_t ys_frame[64]{};
    const uint8_t body[4] = {0x03, 0x21, 0x00, 0x00};
    BuildBarracudaYsTechFrame(0x08, 0x03, body, sizeof(body), ys_frame);
    Check(ys_frame[0] == 0x02 && ys_frame[1] == 0x80 && ys_frame[2] == 8, "YS-Tech frame header & length");
    Check(ys_frame[5] == 0x50 && ys_frame[6] == 0x41 && ys_frame[7] == 0x08 && ys_frame[8] == 0x03,
          "YS-Tech frame 50 41 payload");

    // Verify CRC16-XMODEM was computed over bytes [1..63] with bytes [3..4] zeroed.
    uint8_t zeroed[64]{};
    std::memcpy(zeroed, ys_frame, 64);
    zeroed[3] = 0;
    zeroed[4] = 0;
    const uint16_t expected_crc = Crc16Xmodem(zeroed + 1, 63);
    const uint16_t got_crc = static_cast<uint16_t>(ys_frame[3]) | (static_cast<uint16_t>(ys_frame[4]) << 8);
    Check(got_crc == expected_crc, "YS-Tech CRC16-XMODEM covers 63 bytes from index 1");

    uint8_t mx_frame[64]{};
    BuildBarracudaMacronixFrame(0x08, 0x05, body, sizeof(body), mx_frame);
    Check(mx_frame[0] == 0x01 && mx_frame[1] == 0x80 && mx_frame[2] == 8 && mx_frame[3] == 0x50 && mx_frame[4] == 0x41,
          "Macronix frame layout");

    // Multi-chunk stream reassembly using live verified response 504908f3a08a090004002101014a (74%)
    const uint8_t live_bat[] = {0x50, 0x49, 0x08, 0xF3, 0xA0, 0x8A, 0x09, 0x00, 0x04, 0x00, 0x21, 0x01, 0x01, 0x4A};
    BarracudaFrameStream stream;
    const uint8_t junk[3] = {0xAA, 0xBB, 0x50}; // ends with 0x50 to test split magic!
    stream.FeedChunk(junk, 2);
    stream.FeedChunk(live_bat, 6);
    std::vector<uint8_t> popped;
    Check(!stream.PopFrame(popped), "Partial Barracuda frame waits for rest");
    stream.FeedChunk(live_bat + 6, sizeof(live_bat) - 6);
    Check(stream.PopFrame(popped) && popped.size() == sizeof(live_bat), "Reassembled complete Barracuda frame");

    uint8_t val = 0;
    Check(ParseBarracudaCustomerReply(popped, 0x21, val) && val == 74, "Barracuda battery 0x4A parses as 74%");
    Check(!ParseBarracudaCustomerReply(popped, 0x2A, val), "Barracuda cmd filter rejects mismatched cmd");

    const std::vector<uint8_t> live_cab = {0x50, 0x49, 0x08, 0xF4, 0xAD, 0x8A, 0x09, 0x00, 0x04, 0x00, 0x2A, 0x01, 0x01, 0x01};
    Check(ParseBarracudaCustomerReply(live_cab, 0x2A, val) && val == 1, "Barracuda cable=1 parses as charging");
}

void TestFlydigiProtocol() {
    uint8_t req[33]{};
    BuildFlydigiV2InfoRequest(0x00, req, sizeof(req));
    Check(req[0] == 0x00 && req[1] == 0x5A && req[2] == 0xA5 && req[3] == 0x01 && req[4] == 0x02,
          "Flydigi V2 GET_INFO request bytes");

    // Live verified Vader 5 Pro packet: 00 5a a5 01 01 00 82 02 00 00 00 00 05 45 ...
    const uint8_t live_rx[] = {
        0x00, 0x5A, 0xA5, 0x01, 0x01, 0x00, 0x82, 0x02, 0x00, 0x00, 0x00, 0x00, 0x05, 0x45, 0x01, 0x00
    };
    int pct = -1;
    bool chg = true;
    Check(ParseFlydigiV2InfoResponse(live_rx, sizeof(live_rx), pct, chg) && pct == 100 && !chg,
          "Flydigi live Vader 5 Pro response 0x05 parses as 100% discharging");

    uint8_t charging_rx[16]{};
    std::memcpy(charging_rx, live_rx + 1, 15); // without leading 0x00 report id
    charging_rx[11] = 0x13; // status=1 (charging), level=3 (60%)
    Check(ParseFlydigiV2InfoResponse(charging_rx, 15, pct, chg) && pct == 60 && chg,
          "Flydigi 0x13 parses as 60% charging");

    charging_rx[11] = 0x25; // status=2 (charged)
    Check(ParseFlydigiV2InfoResponse(charging_rx, 15, pct, chg) && pct == 100 && chg,
          "Flydigi 0x25 parses as 100% charged");

    charging_rx[11] = 0x00; // status=0, level=0 -> asleep/offline
    Check(!ParseFlydigiV2InfoResponse(charging_rx, 15, pct, chg),
          "Flydigi 0x00 rejected as offline/sleeping");
}

void TestSonixHfdKeyboardProtocol() {
    uint8_t req[33]{};
    BuildSonixHfdInfoRequest(req);
    Check(req[0] == 0x00 && req[1] == 0xAA && req[2] == 0x10 && req[3] == 0x18 && req[32] == 0xD2,
          "Sonix/HFD AA 10 18 request header and checksum");

    // Live verified 1stPlayer NEO180 (0C45:FEFE) response while charging: 75% (0x4B), p[26]=0x01 charging, internal ID 0C45:0C06
    const uint8_t live_chg_rx[33] = {
        0x00, 0x55, 0x10, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00,
        0x0C, 0x45, 0x0C, 0x06, 0x80, 0x13, 0x01, 0xFF, 0xFF, 0x08, 0x00, 0x27,
        0x00, 0x02, 0x4B, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    int pct = -1;
    bool chg = false;
    uint16_t ivid = 0, ipid = 0;
    Check(ParseSonixHfdInfoResponse(live_chg_rx, sizeof(live_chg_rx), pct, chg, &ivid, &ipid) &&
              pct == 75 && chg && ivid == 0x0C45 && ipid == 0x0C06,
          "Sonix/HFD live NEO180 response parses 75% charging (p[26]=0x01) and internal ID 0C45:0C06");

    uint8_t disch_rx[33]{};
    std::memcpy(disch_rx, live_chg_rx, sizeof(live_chg_rx));
    disch_rx[27] = 0x00; // live-verified unplugged state
    Check(ParseSonixHfdInfoResponse(disch_rx, sizeof(disch_rx), pct, chg) && pct == 75 && !chg,
          "Sonix/HFD status=0x00 parses as discharging");

    disch_rx[27] = 0x02; // full/charging on other firmware revisions
    Check(ParseSonixHfdInfoResponse(disch_rx, sizeof(disch_rx), pct, chg) && pct == 75 && chg,
          "Sonix/HFD status=0x02 parses as charging");

    disch_rx[26] = 0x00;
    Check(!ParseSonixHfdInfoResponse(disch_rx, sizeof(disch_rx), pct, chg),
          "Sonix/HFD level=0 rejected as sleeping/offline");

    uint8_t nat_req[33]{};
    BuildSonixNativeBatteryRequest(nat_req);
    Check(nat_req[0] == 0x00 && nat_req[1] == 0x20 && nat_req[2] == 0x01 && nat_req[32] == 0x21,
          "Sonix native 20 01 battery request bytes");
    const uint8_t nat_rx[33] = {0x00, 0x20, 0x01, 0x00, 0x5A};
    Check(ParseSonixNativeBatteryResponse(nat_rx, sizeof(nat_rx), pct) && pct == 90,
          "Sonix native 20 01 response 0x5A parses as 90%");
}

void TestLogitechHidppProtocol() {
    uint8_t req[20]{};
    const uint8_t fid[2] = {0x10, 0x04};
    BuildHidpp20Request(0x11, 0x01, 0x00, 0x00, 0x0B, fid, 2, req, sizeof(req));
    Check(req[0] == 0x11 && req[1] == 0x01 && req[2] == 0x00 && req[3] == 0x0B && req[4] == 0x10 && req[5] == 0x04,
          "Logitech HID++ 2.0 IRoot GetFeature(0x1004) packet");

    int pct = -1;
    bool chg = false;
    const uint8_t uni_disch[4] = {82, 0x04, 0x00, 0x00};
    Check(ParseHidpp20UnifiedBattery(uni_disch, sizeof(uni_disch), pct, chg) && pct == 82 && !chg,
          "HID++ 0x1004 Unified Battery 82% discharging");
    const uint8_t uni_chg[4] = {45, 0x04, 0x01, 0x00};
    Check(ParseHidpp20UnifiedBattery(uni_chg, sizeof(uni_chg), pct, chg) && pct == 45 && chg,
          "HID++ 0x1004 Unified Battery 45% charging");
    const uint8_t uni_mask[4] = {0, 0x08, 0x00, 0x00};
    Check(ParseHidpp20UnifiedBattery(uni_mask, sizeof(uni_mask), pct, chg) && pct == 90 && !chg,
          "HID++ 0x1004 coarse level bitmask fallback");
    const uint8_t uni_err[4] = {50, 0x04, 0x06, 0x00};
    Check(!ParseHidpp20UnifiedBattery(uni_err, sizeof(uni_err), pct, chg),
          "HID++ 0x1004 rejects thermal error status=6");

    const uint8_t st1000[3] = {67, 20, 0x02};
    Check(ParseHidpp20BatteryStatus(st1000, sizeof(st1000), pct, chg) && pct == 67 && chg,
          "HID++ 0x1000 Battery Status 67% charging");

    // 0x0EE3 = 3811 mV -> 50% on Li-Po curve; flags 0x80 = external power / charging
    const uint8_t v1001[3] = {0x0E, 0xE3, 0x80};
    Check(ParseHidpp20BatteryVoltage(v1001, sizeof(v1001), pct, chg) && pct == 50 && chg,
          "HID++ 0x1001 Battery Voltage 3811mV parses as 50% charging");
    Check(EstimateLiPoPercentFromMv(4200) == 100 && EstimateLiPoPercentFromMv(3500) == 0,
          "Li-Po voltage curve boundary clamping");

    const uint8_t r0d[3] = {78, 0x00, 0x10};
    Check(ParseHidpp10BatteryRegister(0x0D, r0d, sizeof(r0d), pct, chg) && pct == 78 && chg,
          "HID++ 1.0 register 0x0D parses 78% charging");
    const uint8_t r07[3] = {5, 0x00, 0x00};
    Check(ParseHidpp10BatteryRegister(0x07, r07, sizeof(r07), pct, chg) && pct == 65 && !chg,
          "HID++ 1.0 register 0x07 level=5 parses 65% discharging");
}

void TestCompxSteelSeriesCorsairHyperXSony() {
    uint8_t compx_req[17]{};
    BuildCompxBatteryRequest(compx_req);
    uint32_t sum = 0;
    for (uint8_t b : compx_req) sum += b;
    Check(compx_req[0] == 0x08 && compx_req[1] == 0x04 && (sum & 0xFFu) == 0x55u,
          "Compx/Nordic 17-byte request checksum sums to 0x55");

    int pct = -1;
    bool chg = false;
    const uint8_t compx_rx[17] = {0x08, 0x04, 0, 0, 0, 0, 88, 1, 0x0F, 0xCE};
    Check(ParseCompxBatteryResponse(compx_rx, sizeof(compx_rx), pct, chg) && pct == 88 && chg,
          "Compx/Nordic response parses 88% charging");
    const uint8_t compx_off[17] = {0x08, 0x04, 0, 0, 0, 0, 0, 0};
    Check(!ParseCompxBatteryResponse(compx_off, sizeof(compx_off), pct, chg),
          "Compx/Nordic 0% rejected as sleeping/offline");

    uint8_t ss_req[65]{};
    BuildSteelSeriesMouseBatteryRequest(0x92, ss_req, sizeof(ss_req));
    Check(ss_req[0] == 0x00 && ss_req[1] == 0x92, "SteelSeries 65-byte mouse battery request");
    const uint8_t ss_rx[3] = {0x00, 0x92, 0x91}; // bit7=charging, (17-1)*5 = 80%
    Check(ParseSteelSeriesMouseBatteryResponse(ss_rx, sizeof(ss_rx), 0x92, pct, chg) && pct == 80 && chg,
          "SteelSeries mouse 0x91 parses as 80% charging");
    const uint8_t ss_off[3] = {0x00, 0x92, 0xFF};
    Check(!ParseSteelSeriesMouseBatteryResponse(ss_off, sizeof(ss_off), 0x92, pct, chg),
          "SteelSeries mouse 0xFF rejected as sleeping");

    uint8_t nova_rx[17]{};
    nova_rx[0] = 0x00;
    nova_rx[1] = 0x06;
    nova_rx[2] = 0xB0;
    nova_rx[7] = 6; // 6/8 = 75%
    nova_rx[16] = 0x08;
    Check(ParseSteelSeriesNovaProResponse(nova_rx, sizeof(nova_rx), pct) && pct == 75,
          "SteelSeries Arctis Nova Pro level=6 parses as 75%");
    nova_rx[16] = 0x01;
    Check(!ParseSteelSeriesNovaProResponse(nova_rx, sizeof(nova_rx), pct),
          "SteelSeries Arctis Nova Pro status=0x01 rejected as powered off");

    const uint8_t corsair_rx[5] = {0x64, 0x00, 0xC6, 0xB1, 0x05}; // 0xC6 & 0x7F = 70%, charging (5)
    Check(ParseCorsairVoidStatusResponse(corsair_rx, sizeof(corsair_rx), pct, chg) && pct == 70 && chg,
          "Corsair Void/HS70 0x64 report parses 70% charging");
    const uint8_t corsair_off[5] = {0x64, 0x00, 0x50, 0x34, 0x00};
    Check(!ParseCorsairVoidStatusResponse(corsair_off, sizeof(corsair_off), pct, chg),
          "Corsair Void/HS70 disconnected status rejected");

    const uint8_t hx_rx[8] = {0x21, 0xBB, 0x0B, 83};
    Check(ParseHyperXCloudAlphaResponse(hx_rx, sizeof(hx_rx), pct) && pct == 83,
          "HyperX Cloud Alpha response parses 83%");

    uint8_t ds_usb[64]{};
    ds_usb[0] = 0x01;
    ds_usb[53] = 0x17; // charging (1), level 7 -> 75%
    Check(ParseDualSenseInputReport(ds_usb, sizeof(ds_usb), pct, chg) && pct == 75 && chg,
          "DualSense USB input report parses 75% charging");

    uint8_t ds4_bt[64]{};
    ds4_bt[0] = 0x11;
    ds4_bt[32] = 0x08; // battery only, level 8 -> 80%
    Check(ParseDualShock4InputReport(ds4_bt, sizeof(ds4_bt), pct, chg) && pct == 80 && !chg,
          "DualShock 4 BT input report parses 80% discharging");
}

void TestDeviceNameNormalization() {
    Check(NormalizeWirelessDeviceName(0x1532, 0x00B9, L"Razer Basilisk V3 X HyperSpeed", 2) == L"Basilisk V3 X",
          "Normalize Basilisk V3 X short name");
    Check(NormalizeWirelessDeviceName(0x1532, 0x0550, L"Razer Barracuda X 2.4", 1) == L"Barracuda X",
          "Normalize Barracuda X short name");
    Check(NormalizeWirelessDeviceName(0x37D7, 0x2401, L"Controller (Flydigi Vader 5 Pro)", 4) == L"Vader 5 Pro",
          "Normalize Vader 5 Pro short name");
    Check(NormalizeWirelessDeviceName(0x1234, 0x5678, L"Razer Cobra Pro Wireless Dongle", 2) == L"Cobra Pro",
          "Normalize generic Razer wireless dongle name");
    Check(NormalizeWirelessDeviceName(0x0C45, 0xFEFE, L"2.4G Wireless Receiver", 3) == L"无线键盘",
          "Normalize generic 2.4G Wireless Receiver falls back cleanly to 无线键盘");
    Check(NormalizeWirelessDeviceName(0x046D, 0xC547, L"Logitech PRO X SUPERLIGHT", 2) == L"PRO X SUPERLIGHT",
          "Normalize Logitech device name strips vendor prefix");
}

void TestSleepCache() {
    WirelessSleepCache cache;
    const std::unordered_set<std::wstring> present = {L"razer:1532:00B9", L"razer:1532:0550", L"sonix:0C45:FEFE"};
    const std::vector<BatteryDeviceInfo> live = {
        {L"Basilisk V3 X", 42, 2, false, BatteryTransport::Wireless24G, L"razer:1532:00B9"},
        {L"Barracuda X", 74, 1, false, BatteryTransport::Wireless24G, L"razer:1532:0550"},
        {L"无线键盘", 74, 3, false, BatteryTransport::Wireless24G, L"sonix:0C45:FEFE"},
    };
    auto r0 = cache.Update(present, live, 1000);
    Check(r0.size() == 3, "SleepCache emits all 3 live devices");

    // Simulate mouse, keyboard & headset entering brief sleep (present_ids still has dongles, live is empty)
    auto r1 = cache.Update(present, {}, 1000 + 120000);
    Check(r1.size() == 3, "SleepCache preserves all 3 devices within 2 minutes");

    // At 5 minutes (300s): headset TTL (4m) expired, mouse & keyboard TTL (8m) still valid
    auto r2 = cache.Update(present, {}, 1000 + 300000);
    Check(r2.size() == 2 && r2[0].kind == 2 && r2[1].kind == 3,
          "SleepCache expires headset after 4m while keeping mouse and keyboard within 8m");

    // Unplugging the dongles evicts immediately
    auto r3 = cache.Update({}, {}, 1000 + 305000);
    Check(r3.empty(), "SleepCache evicts immediately when USB receivers unplugged");
}

void TestWidgetPrefsBackCompat() {
    WidgetPrefs p;
    Check(p.battery_wireless_24g, "WidgetPrefs defaults battery_wireless_24g to true");
    p.battery_wireless_24g = false;
    const std::wstring encoded = EncodeWidgetPrefs(p);
    WidgetPrefs decoded;
    Check(DecodeWidgetPrefs(encoded, decoded) && !decoded.battery_wireless_24g,
          "WidgetPrefs round-trips battery_wireless_24g=false");

    // Legacy 27-field string (indices 0..26) should leave battery_wireless_24g=true
    const std::wstring legacy = L"w1;0,1,FF0A84FF,1,0,30,1,1,1,1,1,0,31,2,1,25,5,15,1,1,20,1,1,1,10,0,1;";
    WidgetPrefs leg_out;
    Check(DecodeWidgetPrefs(legacy, leg_out) && leg_out.battery_wireless_24g,
          "Legacy 27-field WidgetPrefs keeps battery_wireless_24g=true");
}

void TestBatteryScrollMetrics() {
    model::DesktopTile tile2x2{};
    tile2x2.id = "bat-1";
    tile2x2.kind = model::TileKind::Battery;
    tile2x2.size = {2, 2};
    const D2D1_RECT_F r2x2 = D2D1::RectF(0.0f, 0.0f, 168.0f, 168.0f);

    const auto m2_fit = render::DesktopRenderer::ComputeBatteryScrollMetrics(tile2x2, r2x2, 4, 0.0f);
    Check(!m2_fit.scrollable && m2_fit.max_scroll == 0.0f, "2x2 with 4 devices does not require scrollbar");

    const auto m2_top = render::DesktopRenderer::ComputeBatteryScrollMetrics(tile2x2, r2x2, 6, 0.0f);
    const auto m2_bot = render::DesktopRenderer::ComputeBatteryScrollMetrics(tile2x2, r2x2, 6, m2_top.max_scroll);
    Check(m2_top.scrollable && m2_top.max_scroll > 50.0f, "2x2 with 6 devices enables vertical scroll");
    Check(std::abs(m2_top.thumb_rect.top - m2_top.track_rect.top) < 0.5f, "2x2 thumb starts at track top");
    Check(std::abs(m2_bot.thumb_rect.bottom - m2_bot.track_rect.bottom) < 0.5f, "2x2 thumb reaches track bottom");
    Check(m2_top.hit_rect.left <= m2_top.track_rect.left && m2_top.hit_rect.right >= m2_top.track_rect.right,
          "2x2 scrollbar hit_rect encloses track_rect");

    model::DesktopTile tile4x2{};
    tile4x2.id = "bat-2";
    tile4x2.kind = model::TileKind::Battery;
    tile4x2.size = {4, 2};
    const D2D1_RECT_F r4x2 = D2D1::RectF(0.0f, 0.0f, 424.0f, 208.0f);

    const auto m4_fit = render::DesktopRenderer::ComputeBatteryScrollMetrics(tile4x2, r4x2, 4, 0.0f);
    Check(!m4_fit.scrollable, "4x2 with 4 devices does not require scrollbar");

    const auto m4_over = render::DesktopRenderer::ComputeBatteryScrollMetrics(tile4x2, r4x2, 6, 18.0f);
    Check(m4_over.scrollable && m4_over.max_scroll > 60.0f, "4x2 with 6 devices enables list scrollbar");
    Check(m4_over.clip_rect.bottom <= r4x2.bottom - 18.0f, "4x2 list clip preserves bottom footer area");

    model::DesktopTile tile1x1{};
    tile1x1.size = {1, 1};
    Check(!render::DesktopRenderer::ComputeBatteryScrollMetrics(tile1x1, D2D1::RectF(0, 0, 78, 78), 6, 0.0f).scrollable,
          "1x1 battery tile never enables scrollbar");

    model::DesktopModelState st{};
    render::LiveTileRuntimeData live{};
    live.battery.has_battery = false;
    live.battery.bt_devices = {
        {L"Basilisk V3 X", 29, 2, false, BatteryTransport::Wireless24G, L"razer:1532:00B9"},
        {L"FlyDigi BS3", 94, 4, false, BatteryTransport::Bluetooth, L"bt:flydigi"},
    };
    Check(render::DesktopRenderer::BatteryDisplayDeviceCount(st, live) == 2,
          "BatteryDisplayDeviceCount skips AC slot on desktop with peripherals");
    st.settings.widgets.battery_bluetooth = false;
    Check(render::DesktopRenderer::BatteryDisplayDeviceCount(st, live) == 1,
          "BatteryDisplayDeviceCount respects battery_bluetooth toggle");
}

} // namespace

int main(int argc, char** argv) {
    TestCrc16Xmodem();
    TestRazerMouseProtocol();
    TestBarracudaHeadsetProtocol();
    TestFlydigiProtocol();
    TestSonixHfdKeyboardProtocol();
    TestLogitechHidppProtocol();
    TestCompxSteelSeriesCorsairHyperXSony();
    TestDeviceNameNormalization();
    TestSleepCache();
    TestWidgetPrefsBackCompat();
    TestBatteryScrollMetrics();

    bool live_mode = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--live") == 0) live_mode = true;
    }

    if (live_mode) {
        const auto devs = QueryWireless24GBatteries(true);
        std::printf("[LIVE] Detected %zu 2.4G peripheral(s):\n", devs.size());
        for (const auto& d : devs) {
            std::string utf8_name;
            if (!d.name.empty()) {
                const int n = WideCharToMultiByte(CP_UTF8, 0, d.name.c_str(), static_cast<int>(d.name.size()),
                                                  nullptr, 0, nullptr, nullptr);
                if (n > 0) {
                    utf8_name.resize(static_cast<size_t>(n));
                    WideCharToMultiByte(CP_UTF8, 0, d.name.c_str(), static_cast<int>(d.name.size()),
                                        utf8_name.data(), n, nullptr, nullptr);
                }
            }
            std::string utf8_id;
            if (!d.device_id.empty()) {
                const int n = WideCharToMultiByte(CP_UTF8, 0, d.device_id.c_str(), static_cast<int>(d.device_id.size()),
                                                  nullptr, 0, nullptr, nullptr);
                if (n > 0) {
                    utf8_id.resize(static_cast<size_t>(n));
                    WideCharToMultiByte(CP_UTF8, 0, d.device_id.c_str(), static_cast<int>(d.device_id.size()),
                                        utf8_id.data(), n, nullptr, nullptr);
                }
            }
            std::printf("  - name=%s kind=%u pct=%d%% charging=%s id=%s\n",
                        utf8_name.c_str(), static_cast<unsigned>(d.kind), d.percent,
                        d.charging ? "true" : "false", utf8_id.c_str());
            Check(d.percent >= 0 && d.percent <= 100, "Live device battery percent in 0..100");
        }
    }

    std::printf("[PASS] %d check(s) passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
