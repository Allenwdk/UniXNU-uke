#!/usr/bin/env python3
"""Execute production frame admission; a successful bus read can still be empty/corrupt."""
from pathlib import Path
import subprocess,tempfile
r=Path(__file__).resolve().parents[1];s=(r/'package/KeyboardProbe.cpp').read_text();a=s.index('int handleFrame(bool acceptInput = true) {');b=s.index('\nbool recoverController()',a)
peer=r'''
#include "Wn8030.h"
#include "KeyboardTelemetry.h"
#include <cassert>
#include <cstdio>
struct Keyboard{KeyboardTelemetry telemetry={};bool diagnostic=false;unsigned diagnosticEmpty=0,diagnosticBad=0;uint8_t frame[WN8030_FRAME_BYTES]={};};static Keyboard object,*gKb=&object;
static bool bus=true;static unsigned parsed=0,accepted=0,reads=0;
static uint64_t nowMs(){return 0;}static bool readFrame(){++reads;return bus;}static void bump(unsigned i){assert(i==6);++parsed;}
static void handleReport(const Wn8030Frame &f,bool on){assert(f.kind==Wn8030Keyboard);accepted+=on?1:10;}
'''
main=r'''
int main(){
assert(!handleFrame());assert(parsed==0);
object.frame[0]=0x57;assert(!handleFrame());assert(parsed==0);
object.frame[0]=0x22;object.frame[2]=1;assert(!handleFrame());assert(parsed==0);
object.frame[0]=0x57;object.frame[3]=WN8030_KEYBOARD_ID;assert(handleFrame());assert(parsed==1&&accepted==1);
assert(handleFrame(false));assert(parsed==2&&accepted==11);
object.frame[0]=0xd7;assert(handleFrame());assert(parsed==3);
bus=false;assert(handleFrame()==-1);assert(parsed==3);
puts("PASS production FIFO admission: failed bus, empty header, missing payload, corrupt sync, packed report and wake discard");}
'''
with tempfile.TemporaryDirectory(prefix='uke-fifo-') as d:
 p=Path(d);(p/'frame.cpp').write_text(peer+s[a:b]+main)
 subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-O1','-g','-fsanitize=address,undefined','-c',str(r/'package/Wn8030.c'),'-o',str(p/'wn.o')],check=True)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-O1','-g','-fsanitize=address,undefined','-I',str(r/'package'),str(p/'frame.cpp'),str(p/'wn.o'),'-o',str(p/'frame')],check=True)
 subprocess.run([str(p/'frame')],check=True)
