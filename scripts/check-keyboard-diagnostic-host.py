#!/usr/bin/env python3
"""Run the production passive diagnostic to check its gate, rate and read-only behavior."""
from pathlib import Path
import subprocess,tempfile
r=Path(__file__).resolve().parents[1];s=(r/'package/KeyboardProbe.cpp').read_text();a=s.index('void keyboardDiagnostic() {');b=s.index('\nvoid serve()',a)
pre=r'''
#include <cstdint>
#include "KeyboardTelemetry.h"
#include <cstdio>
#include <cassert>
#include <cstdarg>
struct Region{uintptr_t va=0;};struct Keyboard{KeyboardTelemetry telemetry={};bool diagnostic=false;uint64_t diagnosticDue=0;struct{unsigned seen=0;bool recovering=false;}service;unsigned mcuIrqs=0;bool attached=true,inputEnabled=true,lid=false,tablet=false,asleep=false;Region se;unsigned diagnosticEmpty=0,diagnosticBad=0,diagnosticKinds[4]={},outputRequests=0;uint8_t frame[68]={};unsigned backlight=0,appliedBacklight=0,reportedBacklight=0;struct{unsigned phase=0;}bus;};
static Keyboard object,*gKb=&object;static unsigned reads=0,logs=0;static uint64_t now=1;static int native_keyboard_stats[21]={},native_keyboard_hid_stats[6]={};
enum{PinIrq,PinStatus,PinSleep,kIntrCfg,GENI_M_IRQ_STATUS,GENI_RX_FIFO_STATUS};
static uintptr_t pin(unsigned x){return x;}static unsigned rd32(uintptr_t,unsigned){++reads;return 0;}static unsigned level(unsigned){++reads;return 1;}static uint64_t nowMs(){return now;}static void IOLog(const char *,...){++logs;}
'''
main=r'''
int main(){keyboardDiagnostic();assert(!logs&&!reads);object.diagnostic=true;keyboardDiagnostic();assert(logs==3&&reads==7);for(unsigned i=0;i<4999;++i){++now;keyboardDiagnostic();}assert(logs==3);++now;keyboardDiagnostic();assert(logs==6&&reads==14);object.diagnostic=false;now+=10000;keyboardDiagnostic();assert(logs==6);puts("PASS production diagnostic: default off, bounded 5s interval, read-only pin/sequencer queries and HID/control path counters");}
'''
with tempfile.TemporaryDirectory(prefix='kbd-diagnostic-') as d:
 p=Path(d);(p/'diag.cpp').write_text(pre+s[a:b]+main)
 subprocess.run(['c++','-std=c++17','-I',str(r/'package'),'-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'diag.cpp'),'-o',str(p/'diag')],check=True);subprocess.run([str(p/'diag')],check=True)
