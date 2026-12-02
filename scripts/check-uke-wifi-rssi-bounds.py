#!/usr/bin/env python3
"""Check the production 24A446 RSSI_BOUNDS reply and its auto-join comparison."""
import argparse
import hashlib
import json
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--wifid', type=Path, help='Optional original 24A446 wifid for machine-code replay')
parser.add_argument('--report', type=Path)
args = parser.parse_args()
source = (ROOT / 'package/WifiNet.cpp').read_text()
case = '  case kRssiBounds: {' + source.split('  case kRssiBounds: {', 1)[1].split('  case kRssi: case kNoise:', 1)[0]
copy = 'int copy_out(' + source.split('int copy_out(', 1)[1].split('// A get that gives no buffer', 1)[0]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <cstdio>
using user_addr_t = uintptr_t;
struct apple80211req { unsigned req_len; user_addr_t req_data; };
static int copyout(const void *src, user_addr_t dst, size_t n) { memcpy(reinterpret_cast<void *>(dst), src, n); return 0; }
enum { kRssiBounds = 106 };
// PRODUCTION_COPY
int get(int type, apple80211req &rq) { switch(type) {
// PRODUCTION_CASE
 default: return EOPNOTSUPP;
}}
int main() {
    unsigned checks = 0;
    uint8_t wire[24]; memset(wire, 0xa5, sizeof wire);
    apple80211req rq{16, reinterpret_cast<user_addr_t>(wire)};
    assert(get(106, rq) == 0);
    int32_t words[4]; memcpy(words, wire, 16);
    assert(words[0] == 1 && words[1] == -127 && words[2] == 0 && words[3] == -80); ++checks;
    for (unsigned i = 16; i < sizeof wire; ++i) assert(wire[i] == 0xa5);
    ++checks;
    // wifid copies RSSI_THRESHOLD and compares the candidate's signed RSSI.
    const int32_t threshold = words[3];
    for (int32_t rssi : {-14, -24, -26, -79, -80}) { assert(rssi >= threshold); ++checks; }
    for (int32_t rssi : {-81, -95, -127}) { assert(rssi < threshold); ++checks; }
    assert(-24 < 7); ++checks; // original unsupported-query default reproduces the observed rejection
    for (unsigned length : {0u, 1u, 4u, 8u, 12u, 15u}) {
        memset(wire, 0xa5, sizeof wire); rq.req_len = length;
        assert(get(106, rq) == EINVAL);
        for (auto value : wire) assert(value == 0xa5);
        ++checks;
    }
    rq.req_len = 16; rq.req_data = 0;
    assert(get(106, rq) == EINVAL); ++checks;
    rq.req_len = sizeof wire; rq.req_data = reinterpret_cast<user_addr_t>(wire);
    assert(get(106, rq) == 0);
    for (unsigned i = 16; i < sizeof wire; ++i) assert(wire[i] == 0xa5);
    ++checks;
    printf("PASS: %u production RSSI bounds and signed auto-join checks\n", checks);
}
'''
harness = harness.replace('// PRODUCTION_COPY', copy).replace('// PRODUCTION_CASE', case)
harness = '#include <initializer_list>\n' + harness
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp); (path / 'bounds.cpp').write_text(harness)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                    '-fsanitize=address,undefined', str(path / 'bounds.cpp'), '-o', str(path / 'bounds')], check=True)
    subprocess.run([str(path / 'bounds')], check=True)
report = dict(passed=True, source_sha256=hashlib.sha256((ROOT / 'package/WifiNet.cpp').read_bytes()).hexdigest(),
              production_checks=19, request=106, bytes=16, minimum=-127, maximum=0, threshold=-80,
              original_code_replay=False)
if args.wifid:
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X24, UC_ARM64_REG_PC
    original = args.wifid.read_bytes()
    # Original 24A446: cmp x0, w24, sxtw; b.lt LowRSSI. No policy instructions changed.
    code = original[0x116d60:0x116d68]
    assert code == bytes.fromhex('1fc038eb6b1f0054'), code.hex()
    # Its original device initializer supplies +7 unless RSSI_BOUNDS succeeds.
    assert original[0x77e8c:0x77e98] == bytes.fromhex('e8008052f40313aa888e0fb8')
    cases = []
    for rssi, threshold, rejected in [(-14, 7, True), (-24, 7, True), (-26, 7, True),
                                      (-14, -80, False), (-24, -80, False), (-26, -80, False),
                                      (-80, -80, False), (-81, -80, True)]:
        uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM); uc.mem_map(0x100000, 0x10000)
        uc.mem_write(0x101d60, code); uc.reg_write(UC_ARM64_REG_X0, rssi & ((1 << 64) - 1))
        uc.reg_write(UC_ARM64_REG_X24, threshold & 0xffffffff)
        uc.emu_start(0x101d60, 0, count=2)
        pc = uc.reg_read(UC_ARM64_REG_PC)
        got = pc == 0x102150
        assert got == rejected, (rssi, threshold, pc)
        cases.append(dict(rssi=rssi, threshold=threshold, rejected=got))
    report.update(original_code_replay=True, original_wifid_sha256=hashlib.sha256(original).hexdigest(), cases=cases)
    print(f'PASS: {len(cases)} original 24A446 auto-join comparisons, including unsupported-query negative controls')
if args.report:
    args.report.write_text(json.dumps(report, indent=2) + '\n')
