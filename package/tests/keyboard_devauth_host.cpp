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
static void IOSleep(unsigned){}
static unsigned ufsDescCalls=0,ufsScsiCalls=0,rpmbReads=0,rpmbWrites=0,rpmbInits=0,yieldsSeen=0,sleepsSeen=0,cbPhase=0;
static bool ufsFailInit=false,turCleared=false;
static int native_ufs_query_desc(uint8_t idn,uint8_t index,void *dst,uint32_t max_bytes,uint32_t *actual_bytes) {
 ++ufsDescCalls;
 if(ufsFailInit)return -1;
 auto *b=static_cast<uint8_t*>(dst);
 memset(b,0,max_bytes);
 if(idn==0x00u&&index==0x00u) {
  assert(max_bytes>=18);
  b[0]=0x40;b[1]=0x00;b[16]=0x03;b[17]=0x10;*actual_bytes=0x40;return 0;
 }
 if(idn==0x07u&&index==0x00u) {
  assert(max_bytes>=24);
  b[0]=0x48;b[1]=0x07;b[23]=4;*actual_bytes=0x48;return 0;
 }
 if(idn==0x02u&&index==0xc4u) {
  assert(max_bytes>=20);
  b[0]=0x23;b[1]=0x02;b[19]=64;*actual_bytes=0x23;return 0;
 }
 return -1;
}
static int native_ufs_rpmb_scsi(const uint8_t *cdb,uint32_t cdb_len,int direction,void *buf,uint32_t bytes,uint32_t *scsi_status) {
 ++ufsScsiCalls;
 if(cdb[0]==0x00u) {
  assert(cdb_len==6&&direction==0&&!bytes&&!buf);
  if(!turCleared){turCleared=true;*scsi_status=0x02u;return 0;}
  *scsi_status=0;return 0;
 }
 assert(cdb_len==12&&cdb[1]==0xecu&&cdb[2]==0x00u&&cdb[3]==0x01u&&bytes>0&&(bytes%512u)==0);
 if(cdb[0]==0xb5u){assert(direction==1&&buf);*scsi_status=0;return 0;}
 if(cdb[0]==0xa2u){assert(direction==2&&buf);memset(buf,0x3cu,bytes);*scsi_status=0;return 0;}
 assert(false);return -1;
}
// PRODUCTION_BACKEND

Sm7675ScmResult sm7675_scm_call(uint32_t svc,uint32_t cmd,uint32_t info,uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
 assert(svc==0xc);
 if(cmd==0x1c){assert(info==0&&!a&&!b&&!c&&!d);return {0,0,0,0};}
 if(cmd==0x1e){assert(info==4&&a%4096==6&&b==a&&c%4096==512&&d==3);return {0,scenario==4?7u:0u,0x55,0};}
 assert(cmd==0x1d&&info==1);return {0,0,0,0};
}

static bool legacyLoaded=false,rpmbRegMapped=false;
static void write_ta_response(uint32_t *w,unsigned op) {
 uint8_t *rsp=gInvoke.data+w[13];
 uint32_t status=0;
 if(scenario==5)status=0xaa00000e;
 else if(scenario==10 && op==0x2020)status=UkeDevauthNoFsStatus;
 else if(scenario==11 && op==0x2020)status=UkeDevauthNoFsStatus;
 else if(scenario==12 && op==0x200b)status=UkeDevauthNoFsStatus;
 uke_devauth_put32(rsp,status);
 uint32_t len=0;
 if(scenario==6)len=4097;
 else if(scenario==11 && op==0x2020)len=0;
 else if(op==0x2020)len=16;
 else if(scenario==16)len=64;
 uke_devauth_put32(rsp+4,len);
 if(op==0x2020&&len==16)memset(rsp+8,0x77,16);
 if(scenario==7)w[13]=0x7fff;
}
static Sm7675ScmResult secure_invoke(uint32_t owner,uint32_t svc,uint32_t cmd,uint32_t info,
                                    uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
 assert(owner==50&&svc==6);
 auto *w=reinterpret_cast<uint32_t*>(gInvoke.data);
 if(cmd==1) {
  assert(info==0x22&&a==gInvoke.pa+kInvokeCapacity&&b==kInvokeCapacity&&!c&&!d);
  auto *cb=reinterpret_cast<uint32_t*>(gInvoke.data+kInvokeCapacity);
  if(cbPhase==1) {
   assert(!cb[0]&&cb[8]!=kImageObject&&(cb[8]&0x80000000u)&&cb[5]==20);
   uint64_t pa=0;memcpy(&pa,gInvoke.data+kInvokeCapacity+cb[4],8);assert(pa==gImage.pa);
   assert(uke_devauth_u32(gInvoke.data+kInvokeCapacity+cb[4]+16)==6);
   w[7]=7;legacyLoaded=true;cbPhase=0;return {0,0,0,0};
  }
  if(cbPhase==2) {
   assert(!cb[0]&&cb[8]!=kRpmbMemObject&&(cb[8]&0x80000000u)&&cb[5]==24);
   uint64_t pa=0,len=0;memcpy(&pa,gInvoke.data+kInvokeCapacity+cb[4],8);memcpy(&len,gInvoke.data+kInvokeCapacity+cb[4]+8,8);
   assert(pa==gRpmb.pa&&len==UkeRpmbBufAlloc&&uke_devauth_u32(gInvoke.data+kInvokeCapacity+cb[4]+16)==6);
   rpmbRegMapped=true;cbPhase=0;return {0,0,0,0};
  }
  if(cbPhase==10) {
   assert(!cb[0]&&cb[5]==4);
   UkeRpmbInitResV2 r{};memcpy(&r,gRpmb.data,sizeof r);
   assert(r.cmd_id==UkeRpmbCmdInit&&r.version==2&&!r.status&&r.num_sectors==16384&&r.rel_wr_count==4&&r.dev_type==UkeRpmbDevUfs);
   ++rpmbInits;cbPhase=11;memset(cb,0,64);cb[1]=0x80000000u;cb[2]=1;cb[3]=0;return {0,3,0,0};
  }
  if(cbPhase==11) {
   assert(!cb[0]);++yieldsSeen;cbPhase=12;
   UkeRpmbRwReq q{UkeRpmbCmdRead,2,UkeRpmbBlkSize,256,2,4};
   memset(gRpmb.data,0,gRpmb.bytes);memcpy(gRpmb.data,&q,sizeof q);memset(gRpmb.data+256,0x5a,UkeRpmbBlkSize);
   memset(cb,0,64);cb[1]=kRpmbCboObject;cb[2]=0;cb[3]=0;return {0,3,0,0};
  }
  if(cbPhase==12) {
   assert(!cb[0]);
   UkeRpmbRwRes r{};memcpy(&r,gRpmb.data,sizeof r);
   assert(r.cmd_id==UkeRpmbCmdRead&&!r.status&&r.res_buff_len==1024&&r.res_buff_offset==sizeof r);
   assert(gRpmb.data[sizeof r]==0x3cu&&gRpmb.data[sizeof r+1023]==0x3cu);
   ++rpmbReads;cbPhase=13;memset(cb,0,64);
   cb[1]=0x80000000u;cb[2]=2;cb[3]=0x01;cb[4]=32;cb[5]=4;uke_devauth_put32(gInvoke.data+kInvokeCapacity+32,1);
   return {0,3,0,0};
  }
  if(cbPhase==13) {
   assert(!cb[0]);++sleepsSeen;cbPhase=14;
   UkeRpmbRwReq q{UkeRpmbCmdWrite,1,UkeRpmbBlkSize,256,2,1};
   memset(gRpmb.data,0,gRpmb.bytes);memcpy(gRpmb.data,&q,sizeof q);memset(gRpmb.data+256,0xa5,UkeRpmbBlkSize);
   memset(cb,0,64);cb[1]=kRpmbCboObject;cb[2]=0;cb[3]=0;return {0,3,0,0};
  }
  if(cbPhase==14) {
   assert(!cb[0]);
   UkeRpmbRwRes r{};memcpy(&r,gRpmb.data,sizeof r);
   assert(r.cmd_id==UkeRpmbCmdWrite&&!r.status&&r.res_buff_len==UkeRpmbBlkSize&&gRpmb.data[sizeof r]==0x3cu);
   ++rpmbWrites;cbPhase=0;write_ta_response(w,uke_devauth_u32(gInvoke.data+w[3]+4));return {0,0,0,0};
  }
  assert(false);
 }
 assert(cmd==2&&info==0x224&&a==gInvoke.pa&&b==kInvokeCapacity&&c==a+kInvokeCapacity&&d==kInvokeCapacity);
 if(scenario==8)return {0,3,0,0};
 if(w[0]==1) {assert(w[1]==2&&w[2]==0x1100&&w[3]==kCredentialsObject);w[5]=2;return {0,0,0,0};}
 if(w[0]==2) {
  assert(w[1]==0&&w[2]==0x1001);
  const uint32_t uid=uke_devauth_u32(gInvoke.data+w[3]);
  if(uid==87){w[5]=4;return {0,0,0,0};}
  assert(uid==122);w[5]=3;return {0,0,0,0};
 }
 if(w[0]==4) {
  assert(w[1]==0&&w[2]==0x0201&&uke_devauth_u32(gInvoke.data+w[3])==UkeRpmbServiceId);
  assert(w[5]==kRpmbCboObject&&w[7]==kRpmbMemObject);
  cbPhase=2;
  auto *cb=reinterpret_cast<uint32_t*>(gInvoke.data+kInvokeCapacity);
  cb[1]=0x80000000;cb[2]=0;cb[3]=0x1110;cb[4]=40;cb[5]=24;cb[6]=kRpmbMemObject;
  return {0,3,0,0};
 }
 if(w[0]==3) {
  if(w[1]==2) {assert(w[2]==0x1011&&!legacyLoaded);return {0,0,23,0};}
  assert(w[1]==0&&w[2]==0x1101&&w[5]==kImageObject);++loads;
  if(scenario==2)return {0,0,12,0};
  cbPhase=1;
  auto *cb=reinterpret_cast<uint32_t*>(gInvoke.data+kInvokeCapacity);
  cb[1]=0x80000000;cb[2]=0;cb[3]=0x1110;cb[4]=40;cb[5]=20;cb[6]=kImageObject;
  return {0,3,0,0};
 }
 assert(w[0]==7&&w[1]==0&&w[2]==0x424&&legacyLoaded&&rpmbRegMapped);++requests;
 unsigned op=uke_devauth_u32(gInvoke.data+w[3]+4);assert(op==0x200b||op==0x2020);
 // Must pass null offsets size (0) and 4 null IO objects so QTEE never patches req[0..7].
 assert(!w[8]&&!w[15]&&!w[17]&&!w[19]&&!w[21]);
 if(scenario==3)return {-1,0,0,0};
 if(op==0x200b&&!scenario&&!rpmbReads) {
  cbPhase=10;
  UkeRpmbInitReq q{UkeRpmbCmdInit,2};
  memset(gRpmb.data,0,gRpmb.bytes);memcpy(gRpmb.data,&q,sizeof q);
  auto *cb=reinterpret_cast<uint32_t*>(gInvoke.data+kInvokeCapacity);
  cb[1]=kRpmbCboObject;cb[2]=0;cb[3]=0x10;cb[4]=40;cb[5]=4;
  return {0,3,0,0};
 }
 write_ta_response(w,op);
 return {0,0,0,0};
}
Sm7675ScmResult sm7675_scm_call_owned(uint32_t owner,uint32_t svc,uint32_t cmd,uint32_t info,
                                    uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
 Memory *pages[]={&gInvoke,&gWire,&gImage,&gRpmb};uint8_t *cpu[4]={};
 for(unsigned i=0;i<4;++i)if(pages[i]->data) {
  cpu[i]=pages[i]->data;auto &shadow=securePages[cpu[i]];
  assert(shadow.size()==pages[i]->bytes);pages[i]->data=shadow.data();
 }
 auto r=secure_invoke(owner,svc,cmd,info,a,b,c,d);
 for(unsigned i=0;i<4;++i)if(cpu[i])pages[i]->data=cpu[i];
 return r;
}
static void clean(){
 gUncertain=false;release(gImage);release(gWire);release(gInvoke);release(gRpmb);
 if(gRpmbScratch){free(gRpmbScratch);gRpmbScratch=nullptr;}
 gApp=gLoader=gRegCbo=gEnvironment=gArchitecture=0;for(auto &m:gMappings)m={};
 gAvailable=gInitialized=gShmEnabled=gRpmbInited=gRpmbRegistered=false;
 gRpmbSectors=gRpmbRelWr=0;
 requests=loads=rpmbInits=rpmbReads=rpmbWrites=yieldsSeen=sleepsSeen=cbPhase=0;
 legacyLoaded=rpmbRegMapped=turCleared=false;ufsFailInit=false;
}
int main(){
 qcredentials();assert(kCredentials[0]==0xa2&&kCredentials[3]==6&&kCredentials[4]==0x1b);
 uint64_t stamp=0;for(unsigned i=5;i<13;++i)stamp=(stamp<<8)|kCredentials[i];assert(stamp==1700000000123ull);
 Job j{};j.mutual=true;
 assert(!authenticate(j)&&requests==2&&loads==1&&rpmbInits==1&&rpmbReads==1&&rpmbWrites==1&&yieldsSeen==1&&sleepsSeen==1&&j.answer[0]==0x77);
 for(unsigned i=0;i<gWire.bytes;++i) {assert(!gWire.data[i]);}
 for(unsigned i=0;i<gRpmb.bytes;++i) {assert(!gRpmb.data[i]);}
 for(auto value:securePages[gWire.data])assert(!value);
 for(auto value:securePages[gInvoke.data])assert(!value);
 for(auto value:securePages[gRpmb.data])assert(!value);
 clean();
 // Early-boot UFS-not-ready must remain retryable (neither gAvailable nor gUncertain).
 ufsFailInit=true;assert(authenticate(j)<0&&!gAvailable&&!gUncertain);
 ufsFailInit=false;assert(!authenticate(j)&&gAvailable&&requests==2&&rpmbReads==1);clean();
 scenario=2;assert(authenticate(j)<0&&!gAvailable);clean();
 scenario=3;assert(authenticate(j)<0&&gUncertain);auto n=released;release(gWire);assert(released==n);clean();
 scenario=4;assert(authenticate(j)<0&&!gAvailable);clean();
 scenario=5;assert(authenticate(j)<0&&requests==1);clean();
 scenario=6;assert(authenticate(j)<0&&requests==1);clean();
 scenario=7;assert(authenticate(j)<0&&gUncertain);clean();
 scenario=8;assert(authenticate(j)<0&&gUncertain);clean();
 scenario=10;assert(!authenticate(j)&&requests==2&&j.answer[0]==0x77);clean();
 scenario=11;assert(authenticate(j)==-25&&requests==2);clean();
 scenario=12;assert(authenticate(j)<0&&requests==1);clean();
 scenario=16;assert(!authenticate(j)&&requests==2);clean();
 scenario=0;j.mutual=false;assert(!authenticate(j)&&requests==1);
 // Direct RPMB dispatch bounds, UFS descriptor version parsing, and CDB construction tests.
 UkeRpmbRwReq badCnt{UkeRpmbCmdRead,0,512,256,2,1};
 memcpy(gRpmb.data,&badCnt,sizeof badCnt);qcache(gRpmb,true);
 assert(!handleRpmbDispatch());UkeRpmbRwRes badRes{};memcpy(&badRes,gRpmb.data,sizeof badRes);assert(badRes.status==-10);
 badCnt.num_sectors=UkeRpmbMaxSectors+1;memcpy(gRpmb.data,&badCnt,sizeof badCnt);qcache(gRpmb,true);
 assert(!handleRpmbDispatch());memcpy(&badRes,gRpmb.data,sizeof badRes);assert(badRes.status==-10);
 UkeRpmbPartReq partReq{UkeRpmbCmdPartition,1,0};memcpy(gRpmb.data,&partReq,sizeof partReq);qcache(gRpmb,true);
 assert(!handleRpmbDispatch());UkeRpmbPartRes partRes{};memcpy(&partRes,gRpmb.data,sizeof partRes);assert(partRes.status==-1&&!partRes.num_partitions);
 uint8_t dev2[0x40]={},geo[0x48]={},unit2[0x23]={};dev2[16]=0x02;dev2[17]=0x10;geo[23]=2;unit2[17]=0x40;
 uint32_t s512=0,rel=0;assert(!uke_rpmb_ufs_params(dev2,sizeof dev2,geo,sizeof geo,unit2,sizeof unit2,&s512,&rel)&&s512==0x2000&&rel==2);
 uint8_t cdb[12];uke_rpmb_build_cdb(cdb,0xa2u,1024);assert(cdb[0]==0xa2u&&cdb[1]==0xecu&&cdb[3]==0x01u&&cdb[8]==4&&!cdb[9]);
 clean();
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
 puts("PASS production QTEE kernel client/service122, RPMB listener 0x2000 (INIT/READ/WRITE), null-IO 4/2/4 ABI, 0x2020 NO_FS acceptance, and bounds/cache/ownership checks");
}
