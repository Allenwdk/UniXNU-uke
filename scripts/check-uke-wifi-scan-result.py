#!/usr/bin/env python3
"""Exercise production Apple80211 scan/cache/current-network replies with ASan/UBSan."""
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'package/WifiNet.cpp').read_text()

def section(start, end):
    return start + source.split(start, 1)[1].split(end, 1)[0]

production = section('void fill_channel(', 'int copy_out(')
scan = section('  case kScanResult: case kBeaconScanCache:', '  default: return EOPNOTSUPP;')
prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <cstdio>
#include "nw_abi.h"
#include "WifiScanResult.h"
using channel = sheng_wifi_channel;
using scan_result = sheng_wifi_scan_result;
static uint64_t now = 100000000000ULL;
static uint64_t mach_continuous_time() { return now; }
static void absolutetime_to_nanoseconds(uint64_t value, uint64_t *out) { *out = value; }
static nw_bss_info bss;
int nw_wifi_bss_count() { return 1; }
int nw_wifi_bss_get(int index, nw_bss_info *out) { assert(index == 0); *out = bss; return 0; }
static bool gPower = true;
static unsigned gBeaconScanCursor, gScanCursor, gResultsShown, refreshes;
static constexpr unsigned kScanResultMaxAgeMs = 30000, kBeaconResultSize = 2280;
enum { kScanResult = 11, kCurrentNetwork = 103, kBeaconScanCache = 390 };
struct apple80211req { unsigned req_len; void *req_data; };
static void log(int, const char *, ...) {}
static int request_scan(const nw_wifi_status &, const uint8_t *, size_t, bool) { ++refreshes; return 0; }
static int copy_out(const apple80211req &rq, const void *src, size_t size) {
    if (!rq.req_data || !rq.req_len) return EINVAL;
    memcpy(rq.req_data, src, rq.req_len < size ? rq.req_len : size); return 0;
}
'''
fixtures = r'''
int main() {
    bss.freq_mhz = 5765; bss.signal_dbm = -20; bss.age_ms = 200;
    bss.ssid_len = 4; memcpy(bss.ssid, "test", 4);
    bss.bssid[0] = 2; bss.ie_len = sizeof bss.ie;
    for (unsigned i = 0; i < sizeof bss.ie; ++i) bss.ie[i] = i;
    nw_wifi_status st{}; st.state = NW_STA_UP; st.signal_dbm = -25;
    memcpy(st.bssid, bss.bssid, 6);
    unsigned checks = 0;
    for (int type : {kScanResult, kBeaconScanCache, kCurrentNetwork}) {
        for (unsigned length : {1164u, 2280u}) {
            if (type == kBeaconScanCache && length != 2280) continue;
            uint8_t wire[2296]; memset(wire, 0xa5, sizeof wire);
            apple80211req rq{length, wire}; gScanCursor = gBeaconScanCursor = 0;
            assert(reply(type, rq, st) == 0);
            scan_result got{}; memcpy(&got, wire, length);
            assert(got.version == 1 && got.ch.channel == 153 && got.ssid_length == 4);
            assert(!memcmp(got.ssid, "test", 4) && !memcmp(got.bssid, bss.bssid, 6));
            assert(got.age_ms == 200);
            assert(got.elements_length == sizeof bss.ie);
            assert(!memcmp(got.elements, bss.ie, got.elements_length));
            if (length == 2280) { assert(got.timestamp == now - 200000000); ++checks; }
            for (unsigned i = length; i < sizeof wire; ++i) assert(wire[i] == 0xa5);
            assert(got.rssi == (type == kCurrentNetwork ? -25 : -20));
            ++checks;
        }
    }
    assert(refreshes == 1);
    uint8_t wire[2280]; apple80211req rq{sizeof wire, wire};
    bss.age_ms = 30001; gScanCursor = gBeaconScanCursor = 0;
    assert(reply(kScanResult, rq, st) == EIO && gScanCursor == 0); ++checks;
    assert(reply(kBeaconScanCache, rq, st) == EIO && gBeaconScanCursor == 0); ++checks;
    gPower = false; assert(reply(kScanResult, rq, st) == ENETDOWN); ++checks;
    gPower = true; st.state = NW_STA_IDLE;
    assert(reply(kCurrentNetwork, rq, st) == ENOENT); ++checks;
    // Sleep counts towards the wire timestamp: at 130 s a fresh 200 ms BSS was heard at 129.8 s.
    now = 130000000000ULL; bss.age_ms = 200; gScanCursor = 0;
    assert(reply(kScanResult, rq, st) == 0);
    uint64_t stamp; memcpy(&stamp, wire + 0x8d0, sizeof stamp);
    assert(stamp == 129800000000ULL); ++checks;
    printf("PASS: %u production scan checks (normal, beacon, current, short buffer, expiry, continuous clock)\n", checks);
}
'''
# Range-for brace lists need initializer_list on both libc++ and libstdc++.
harness = prefix + '\n#include <initializer_list>\n' + production
harness += '\nint reply(int type, apple80211req &rq, const nw_wifi_status &st) { struct {scan_result res;} out{}; switch(type) {\n'
harness += scan + '\n default: return EOPNOTSUPP; }}\n' + fixtures
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp); (path / 'scan.cpp').write_text(harness)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=address,undefined', '-I', str(ROOT / 'package'),
                    '-I', str(ROOT.parent / 'UniXNU/drivers/Ath12kWifi/include'),
                    str(path / 'scan.cpp'), '-o', str(path / 'scan')], check=True)
    subprocess.run([str(path / 'scan')], check=True)
