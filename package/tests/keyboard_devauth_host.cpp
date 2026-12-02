// SPDX-License-Identifier: BSD-2-Clause-Patent
// The runner inserts the production backend after this modeled kernel API.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <atomic>
#include <map>
#include <vector>
using IOOptionBits=unsigned;using IOByteCount=uint64_t;using thread_t=void*;using wait_result_t=int;using event_t=void*;
using IOReturn=int;
using clock_sec_t=uint64_t;using clock_usec_t=uint32_t;
static void clock_get_calendar_microtime(clock_sec_t *s,clock_usec_t *u){*s=1700000000;*u=123000;}
constexpr int kIOReturnSuccess=0,KERN_SUCCESS=0,LCK_SLEEP_DEFAULT=0,THREAD_UNINT=0;
constexpr unsigned kIODirectionInOut=1,kIOMemoryPhysicallyContiguous=2,kIOMemoryMapperNone=4,kIOMapWriteCombineCache=8;
static void *kernel_task=nullptr;static unsigned released=0,requests=0,loads=0,scenario=0;
static uint64_t nextPa=0x180000000ull;
class IOBufferMemoryDescriptor {
public:
 void *data;uint64_t size,pa;
 static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void*,unsigned,uint64_t n,uint64_t mask){
  if(nextPa > (mask|4095))return nullptr;
  auto *m=new IOBufferMemoryDescriptor;m->size=n;m->pa=nextPa;nextPa+=n;
  assert(!posix_memalign(&m->data,4096,n));return m;
 }
 int prepare(){return 0;}void complete(){}void *getBytesNoCopy(){return data;}
 uint64_t getPhysicalSegment(unsigned,uint64_t *span,unsigned){*span=size;return pa;}
 void release(){++released;free(data);delete this;}
};
#define LCK_GRP_DECLARE(name,label) [[maybe_unused]] int name
#define LCK_MTX_DECLARE(name,group) std::mutex name
static void lck_mtx_lock(std::mutex *m){m->lock();}static void lck_mtx_unlock(std::mutex *m){m->unlock();}
static void lck_mtx_sleep(std::mutex*,int,void*,int){assert(false);}
static void thread_set_thread_name(void*,const char*){}static void *current_thread(){return nullptr;}
static int kernel_thread_start(void(*)(void*,int),void*,void **out){*out=nullptr;return 0;}
static void thread_deallocate(void*){}static void thread_wakeup(void*){}
static void *IOMallocData(unsigned n){return malloc(n);}static void IOFreeData(void *p,unsigned){free(p);}
static void IOLog(const char*,...){}static void read_random(void *p,unsigned n){memset(p,0xaa,n);}
extern "C" const uint8_t uke_devauth_image[16]={0x7f,'E','L','F',2,1};
extern "C" const uint32_t uke_devauth_image_size=16,uke_devauth_mdt_size=8;
#define UKE_QTEE_HOST 1
static std::map<void*,std::vector<uint8_t>> securePages;
static void qtee_cache_model(void *data,uint64_t bytes,bool publish) {
 auto &shadow=securePages[data];
 if(publish)shadow.assign(static_cast<uint8_t*>(data),static_cast<uint8_t*>(data)+bytes);
 else {assert(shadow.size()==bytes);memcpy(data,shadow.data(),bytes);}
}
// PRODUCTION_BACKEND

Sm7675ScmResult sm7675_scm_call(uint32_t svc,uint32_t cmd,uint32_t info,uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
 assert(svc==0xc);
 if(cmd==0x1c){assert(info==0&&!a&&!b&&!c&&!d);return {0,0,0,0};}
 if(cmd==0x1e){assert(info==4&&a%4096==6&&b==a&&c%4096==512&&d==3);return {0,scenario==4?7u:0u,0x55,0};}
 assert(cmd==0x1d&&info==1);return {0,0,0,0};
}

static bool legacyLoaded=false;
static Sm7675ScmResult secure_invoke(uint32_t owner,uint32_t svc,uint32_t cmd,uint32_t info,
                                    uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
 assert(owner==50&&svc==6);
 auto *w=reinterpret_cast<uint32_t*>(gInvoke.data);
 if(cmd==1) {
  assert(info==0x22&&a==gInvoke.pa+kInvokeCapacity&&b==kInvokeCapacity&&!c&&!d);
  auto *cb=reinterpret_cast<uint32_t*>(gInvoke.data+kInvokeCapacity);
  assert(!cb[0]&&cb[8]!=kImageObject&&(cb[8]&0x80000000u)&&cb[5]==20);
  uint64_t pa=0;memcpy(&pa,gInvoke.data+kInvokeCapacity+cb[4],8);assert(pa==gImage.pa);
  assert(uke_devauth_u32(gInvoke.data+kInvokeCapacity+cb[4]+16)==6);
  w[7]=7;legacyLoaded=true;return {0,0,0,0};
 }
 assert(cmd==2&&info==0x224&&a==gInvoke.pa&&b==kInvokeCapacity&&c==a+kInvokeCapacity&&d==kInvokeCapacity);
 if(scenario==8)return {0,3,0,0};
 if(w[0]==1) {assert(w[1]==2&&w[2]==0x1100&&w[3]==kCredentialsObject);w[5]=2;return {0,0,0,0};}
 if(w[0]==2) {assert(w[1]==0&&w[2]==0x1001&&uke_devauth_u32(gInvoke.data+w[3])==122);w[5]=3;return {0,0,0,0};}
 if(w[0]==3) {
  if(w[1]==2) {assert(w[2]==0x1011&&!legacyLoaded);return {0,0,23,0};}
  assert(w[1]==0&&w[2]==0x1101&&w[5]==kImageObject);++loads;
  if(scenario==2)return {0,0,12,0};
  auto *cb=reinterpret_cast<uint32_t*>(gInvoke.data+kInvokeCapacity);
  cb[1]=0x80000000;cb[2]=0;cb[3]=0x1110;cb[4]=40;cb[5]=20;cb[6]=kImageObject;
  return {0,3,0,0};
 }
 assert(w[0]==7&&w[1]==0&&w[2]==0x424&&legacyLoaded);++requests;
 unsigned op=uke_devauth_u32(gInvoke.data+w[3]+4);assert(op==0x200b||op==0x2020);
 assert(w[15]==kWireObject&&!w[17]&&!w[19]&&!w[21]);
 if(scenario==3)return {-1,0,0,0};
 uint8_t *rsp=gInvoke.data+w[13];
 uke_devauth_put32(rsp,scenario==5?0xaa00000e:0);
 uke_devauth_put32(rsp+4,scenario==6?4097:(op==0x2020?16:scenario==16?64:0));
 if(op==0x2020)memset(rsp+8,0x77,16);
 if(scenario==7)w[13]=0x7fff;
 return {0,0,0,0};
}
Sm7675ScmResult sm7675_scm_call_owned(uint32_t owner,uint32_t svc,uint32_t cmd,uint32_t info,
                                    uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
 Memory *pages[]={&gInvoke,&gWire,&gImage};uint8_t *cpu[3]={};
 for(unsigned i=0;i<3;++i)if(pages[i]->data) {
  cpu[i]=pages[i]->data;auto &shadow=securePages[cpu[i]];
  assert(shadow.size()==pages[i]->bytes);pages[i]->data=shadow.data();
 }
 auto r=secure_invoke(owner,svc,cmd,info,a,b,c,d);
 for(unsigned i=0;i<3;++i)if(cpu[i])pages[i]->data=cpu[i];
 return r;
}
static void clean(){gUncertain=false;release(gImage);release(gWire);release(gInvoke);gApp=gLoader=gEnvironment=gArchitecture=0;for(auto &m:gMappings)m={};gAvailable=gInitialized=false;requests=loads=0;legacyLoaded=false;}
int main(){
 qcredentials();assert(kCredentials[0]==0xa2&&kCredentials[3]==6&&kCredentials[4]==0x1b);
 uint64_t stamp=0;for(unsigned i=5;i<13;++i)stamp=(stamp<<8)|kCredentials[i];assert(stamp==1700000000123ull);
 Job j{};j.mutual=true;
 assert(!authenticate(j)&&requests==2&&loads==1&&j.answer[0]==0x77);
 for(unsigned i=0;i<gWire.bytes;++i) {assert(!gWire.data[i]);}
 for(auto value:securePages[gWire.data])assert(!value);
 for(auto value:securePages[gInvoke.data])assert(!value);
 clean();
 scenario=2;assert(authenticate(j)<0&&!gAvailable);clean();
 scenario=3;assert(authenticate(j)<0&&gUncertain);auto n=released;release(gWire);assert(released==n);clean();
 scenario=4;assert(authenticate(j)<0&&!gAvailable);clean();
 scenario=5;assert(authenticate(j)<0&&requests==1);clean();
 scenario=6;assert(authenticate(j)<0&&requests==1);clean();
 scenario=7;assert(authenticate(j)<0&&gUncertain);clean();
 scenario=8;assert(authenticate(j)<0&&gUncertain);clean();
 scenario=16;assert(!authenticate(j)&&requests==2);clean();
 scenario=0;j.mutual=false;assert(!authenticate(j)&&requests==1);
 uint8_t bad[128]={};auto *w=reinterpret_cast<uint32_t*>(bad);w[1]=0x80000000;w[2]=0;w[3]=0x1110;w[4]=127;w[5]=20;
 assert(qcallback(bad,sizeof bad)<0);clean();
 assert(allocate(gImage,16));
 memset(bad,0,sizeof bad);w[1]=0x80000000;w[2]=0;w[3]=0x1110;w[4]=40;w[5]=24;w[6]=kImageObject;
 assert(!qcallback(bad,sizeof bad)&&!w[0]&&w[5]==24&&w[8]!=kImageObject);
 const unsigned first=w[8];
 w[5]=20;assert(!qcallback(bad,sizeof bad)&&!w[0]&&w[5]==20&&w[8]!=first);
 const unsigned second=w[8];
 memset(bad,0,sizeof bad);w[1]=first;w[2]=65534;assert(!qcallback(bad,sizeof bad)&&!w[0]);
 w[2]=65535;assert(!qcallback(bad,sizeof bad)&&!w[0]);assert(!qcallback(bad,sizeof bad)&&!w[0]);
 assert(!qcallback(bad,sizeof bad)&&w[0]==2);
 w[1]=second;assert(!qcallback(bad,sizeof bad)&&!w[0]);clean();
 assert(allocate(gImage,16));
 for(unsigned cycle=0;cycle<100;++cycle) {
  unsigned id=qmapping(gImage);assert(id && id!=kImageObject);
  uint32_t batch[4]={0x10000,65535,1,id};
  assert(!qasync(reinterpret_cast<uint8_t*>(batch),sizeof batch,false));
 }
 uint32_t overflow[4]={0x10000,65535,2,0};
 assert(qasync(reinterpret_cast<uint8_t*>(overflow),sizeof overflow,false)<0);clean();

 memset(bad,0,sizeof bad);w[1]=kCredentialsObject;w[2]=0;w[3]=0x10;w[4]=32;w[5]=8;
 assert(!qcallback(bad,sizeof bad)&&!w[0]&&uke_devauth_u32(bad+32)==sizeof kCredentials);
 memset(bad,0,sizeof bad);w[1]=kCredentialsObject;w[2]=1;w[3]=0x11;w[4]=32;w[5]=8;w[6]=40;w[7]=64;
 assert(!qcallback(bad,sizeof bad)&&!w[0]&&w[7]==sizeof kCredentials&&!memcmp(bad+40,kCredentials,sizeof kCredentials));
 uke_devauth_put32(bad+32,99);assert(!qcallback(bad,sizeof bad)&&w[0]==10&&!w[7]);
 gCompleted=true;gJob.generation=4;gJob.result=0;gJob.mutual=true;memset(gJob.answer,7,16);
 uint8_t token[16]={};bool mutual=false;assert(!uke_keyboard_auth_result(5,token,&mutual)&&!gCompleted&&!token[0]);
 gCompleted=true;gJob.generation=5;gJob.result=-23;assert(uke_keyboard_auth_result(5,token,&mutual)==-23);
 puts("PASS production QTEE kernel client/service122, signed object load/map callback, 4/2/4 command ABI, rejection/ownership/bounds/zeroing/stale generation");
}
