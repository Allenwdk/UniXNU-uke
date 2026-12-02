#!/usr/bin/env python3
"""Run production reset/suspend/resume GPIO sequences against the Uke OEM raw-level contract."""
from pathlib import Path
import subprocess,tempfile
r=Path(__file__).resolve().parents[1];s=(r/'package/KeyboardProbe.cpp').read_text()
def function(marker):
 a=s.index(marker);b=s.index('{',a);depth=1;i=b+1
 while depth:
  depth+=(s[i]=='{')-(s[i]=='}');i+=1
 return s[a:i]
helper=function('void setControllerAwake(');reset=function('void resetController()');power=function('void notePowerChange()')
pre=r'''
#include <cstdint>
#include <cassert>
#include <cstdio>
#include <vector>
#include <atomic>
using PinIndex=unsigned;enum{PinSleep=1,PinReset=2,PinStatus=3};
static std::vector<unsigned> writes;static std::vector<unsigned> delays;
static void setOutput(PinIndex p,bool high){writes.push_back(p*2+high);}
static void IOSleep(unsigned n){delays.push_back(n);}
static bool level(PinIndex){return true;}
struct Keyboard {unsigned powerSeen=0;bool asleep=false,attached=true;struct {uint64_t readDue=9,outputDue=9,powerDue=0,pollDue=0,recoveryDue=0;uint32_t seen=0;bool statePending=false,recovering=false;}service;uint32_t mcuIrqs=0;};
static Keyboard object,*gKb=&object;static uint32_t gPowerEvents=0;static bool gSystemAsleep=false;static int32_t native_keyboard_stats[21]={};
struct KeyboardService{static constexpr unsigned pollMs=12000;};
static void releaseInputs(){}static void readHall(){}static void invalidateOutput(){}static uint64_t nowMs(){return 100;}static bool handleFrame(bool){return true;}
'''
main=r'''
int main(){
setControllerAwake(false);assert(writes.back()==PinSleep*2);setControllerAwake(true);assert(writes.back()==PinSleep*2+1);
writes.clear();resetController();assert((writes==std::vector<unsigned>{PinSleep*2,PinReset*2,PinReset*2+1,PinSleep*2+1}));assert((delays==std::vector<unsigned>{2,500,50}));
writes.clear();delays.clear();gSystemAsleep=true;++gPowerEvents;notePowerChange();assert(object.asleep&&writes.back()==PinSleep*2&&delays.empty());
gSystemAsleep=false;++gPowerEvents;notePowerChange();assert(!object.asleep&&writes.back()==PinSleep*2+1);assert(delays.back()==25&&object.service.statePending&&object.service.powerDue==100);
auto n=writes.size();notePowerChange();assert(writes.size()==n);
puts("PASS production GPIO98: low asleep, high awake; reset, suspend, resume and duplicate power notification");}
'''
assert 'setControllerAwake(false); wr32(pin(PinSleep), kCtl' in s
assert 'setOutput(PinSleep, true)' not in s and 'setOutput(PinSleep, false)' not in s
with tempfile.TemporaryDirectory(prefix='uke-kbd-power-') as d:
 p=Path(d);(p/'power.cpp').write_text(pre+helper+'\n'+reset+'\n'+power+'\n'+main)
 subprocess.run(['c++','-std=c++17','-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'power.cpp'),'-o',str(p/'power')],check=True)
 subprocess.run([str(p/'power')],check=True)
