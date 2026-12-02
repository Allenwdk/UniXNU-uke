#!/usr/bin/env python3
"""Exercise the actual CPU governor input sampler with report/idle peers."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
source=(ROOT/'package/CpuFreqProbe.cpp').read_text()
start=source.index('    auto hidActivity = [&]() -> uint32_t {')
body=source[start:source.index('    uint32_t hidCount',start)]
program='''#include <cstdint>
#include <cassert>
volatile uint32_t native_hid_input_events[8]{};
volatile int32_t native_keyboard_hid_stats[6]{};
bool gHidBoost=true;
int main(){
'''+body+'''
assert(hidActivity()==0);
native_hid_input_events[3]=99; assert(hidActivity()==0);
native_hid_input_events[6]=5; assert(hidActivity()==5);
native_hid_input_events[4]=2; native_hid_input_events[5]=3; assert(hidActivity()==10);
native_keyboard_hid_stats[1]=4; assert(hidActivity()==14);
gHidBoost=false; assert(hidActivity()==5);
}
'''
with tempfile.TemporaryDirectory(prefix='uke-cpufreq-') as name:
    out=Path(name);(out/'test.cpp').write_text(program)
    subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-pointer-bool-conversion',str(out/'test.cpp'),'-o',str(out/'test')],check=True)
    subprocess.run([str(out/'test')],check=True)
print('PASS: real HID reports extend boost; idle tick is excluded; kill switch restores touch-only activity')
