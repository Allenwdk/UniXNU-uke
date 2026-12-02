#!/usr/bin/env python3
"""Execute the production accessory wake-state handler with cached controller state."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
s=(root/'package/KeyboardProbe.cpp').read_text()
a=s.index('void invalidateOutput() {');b=s.index('\nbool setupPins()',a);invalidate=s[a:b]
a=s.index('    case Wn8030KeyboardSleep: {');b=s.index('    case Wn8030BacklightLevel:',a);case=s[a:b]
a=s.index('    void status(unsigned phase, unsigned error) const {');b=s.index('\n};',a);auth_status=s[a:b]
peer=r'''
#include <cstdint>
#include <cassert>
#include <cstdio>
struct KeyboardAuth {enum {Idle, Init, Challenge, Crypto, Confirm, Complete, Failed};};
struct Keyboard {uint8_t appliedTouchpad=1,appliedCaps=2,appliedMic=3,appliedBacklight=4,reportedSleep=0xff,reportedBacklight=4;bool attached=true,inputEnabled=true;unsigned backlight=0;struct {uint64_t outputDue=900;bool statePending=false;}service;struct {unsigned attempts=1;}authentication;};
static Keyboard object;static Keyboard *gKb=&object;
static unsigned logs=0;
#define IOLog(...) (++logs)
enum {Wn8030KeyboardSleep=1};
struct Frame {int kind;uint8_t value;};
'''
main=r'''
struct ProbeAuth {
'''+auth_status+r'''
};
int main(){
report({1,1});assert(!object.reportedSleep&&object.service.statePending&&!object.service.outputDue);assert(object.appliedTouchpad==255&&object.appliedCaps==255&&object.appliedMic==255&&object.appliedBacklight==255);assert(object.backlight==0&&logs==1);
object.service.statePending=false;object.service.outputDue=222;object.appliedTouchpad=1;report({1,1});assert(!object.service.statePending&&object.service.outputDue==222&&object.appliedTouchpad==1&&logs==1);
report({1,0});assert(object.reportedSleep&&object.appliedTouchpad==1&&!object.service.statePending&&logs==2);
object.inputEnabled=false;report({1,1});assert(object.service.statePending&&!object.inputEnabled&&object.appliedTouchpad==255&&logs==3);
ProbeAuth pa;
object.inputEnabled=true;object.attached=true;object.backlight=100;object.appliedBacklight=100;object.appliedTouchpad=1;object.service.statePending=false;object.service.outputDue=333;
pa.status(KeyboardAuth::Init,0);assert(!object.service.statePending&&object.service.outputDue==333&&object.appliedBacklight==100);
pa.status(KeyboardAuth::Complete,1);assert(!object.service.statePending&&object.service.outputDue==333&&object.appliedBacklight==100);
pa.status(KeyboardAuth::Complete,0);assert(object.service.statePending&&!object.service.outputDue&&object.appliedTouchpad==255&&object.appliedCaps==255&&object.appliedMic==255&&object.appliedBacklight==255&&object.backlight==100);
object.attached=false;object.service.statePending=false;report({1,0});report({1,1});assert(!object.service.statePending);
pa.status(KeyboardAuth::Complete,0);assert(!object.service.statePending);
puts("PASS production wake & auth-complete reapplies cached touchpad/LED/backlight state once, preserves zero brightness and disabled input, and ignores detached output");}
'''
with tempfile.TemporaryDirectory(prefix='uke-keyboard-wake-') as d:
 p=Path(d);(p/'wake.cpp').write_text(peer+invalidate+'\nvoid report(Frame f){auto *kb=gKb;switch(f.kind){\n'+case+'default:break;}}\n'+main)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-unused-variable','-O1','-g','-fsanitize=address,undefined',str(p/'wake.cpp'),'-o',str(p/'wake')],check=True)
 subprocess.run([str(p/'wake')],check=True)
