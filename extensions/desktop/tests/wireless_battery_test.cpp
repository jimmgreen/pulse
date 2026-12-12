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

void TestDeviceNameNormalization() {
    Check(NormalizeWirelessDeviceName(0x1532, 0x00B9, L"Razer Basilisk V3 X HyperSpeed", 2) == L"Basilisk V3 X",
          "Normalize Basilisk V3 X short name");
    Check(NormalizeWirelessDeviceName(0x1532, 0x0550, L"Razer Barracuda X 2.4", 1) == L"Barracuda X",
          "Normalize Barracuda X short name");
    Check(NormalizeWirelessDeviceName(0x37D7, 0x2401, L"Controller (Flydigi Vader 5 Pro)", 4) == L"Vader 5 Pro",
          "Normalize Vader 5 Pro short name");
    Check(NormalizeWirelessDeviceName(0x1234, 0x5678, L"Razer Cobra Pro Wireless Dongle", 2) == L"Cobra Pro",
          "Normalize generic Razer wireless dongle name");
}

void TestSleepCache() {
    WirelessSleepCache cache;
    const std::unordered_set<std::wstring> present = {L"razer:1532:00B9", L"razer:1532:0550"};
    const std::vector<BatteryDeviceInfo> live = {
        {L"Basilisk V3 X", 42, 2, false, BatteryTransport::Wireless24G, L"razer:1532:00B9"},
        {L"Barracuda X", 74, 1, false, BatteryTransport::Wireless24G, L"razer:1532:0550"},
    };
    auto r0 = cache.Update(present, live, 1000);
    Check(r0.size() == 2, "SleepCache emits both live devices");

    // Simulate mouse & headset entering brief sleep (present_ids still has dongles, live is empty)
    auto r1 = cache.Update(present, {}, 1000 + 120000);
    Check(r1.size() == 2, "SleepCache preserves both devices within 2 minutes");

    // At 5 minutes (300s): headset TTL (4m) expired, mouse TTL (8m) still valid
    auto r2 = cache.Update(present, {}, 1000 + 300000);
    Check(r2.size() == 1 && r2[0].name == L"Basilisk V3 X",
          "SleepCache expires headset after 4m while keeping mouse within 8m");

    // Unplugging the mouse dongle evicts immediately
    auto r3 = cache.Update({}, {}, 1000 + 305000);
    Check(r3.empty(), "SleepCache evicts immediately when USB receiver unplugged");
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
            std::printf("  - name=%ls kind=%u pct=%d%% charging=%s id=%ls\n",
                        d.name.c_str(), static_cast<unsigned>(d.kind), d.percent,
                        d.charging ? "true" : "false", d.device_id.c_str());
            Check(d.percent >= 0 && d.percent <= 100, "Live device battery percent in 0..100");
        }
    }

    std::printf("[PASS] %d check(s) passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
