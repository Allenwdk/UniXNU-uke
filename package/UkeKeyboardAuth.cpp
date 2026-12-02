// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stock devauth TA protocol; signed OEM code owns the offline master key.
#include "UkeKeyboardAuth.h"
#include "UkeDevauthProtocol.h"
#include "Sm7675Scm.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <sys/random.h>
#include <sys/errno.h>

extern "C" const uint8_t uke_devauth_image[];
extern "C" const uint32_t uke_devauth_image_size, uke_devauth_mdt_size;
extern "C" {
#ifndef UKE_QTEE_HOST
int native_ufs_query_desc(uint8_t idn, uint8_t index, void *dst, uint32_t max_bytes, uint32_t *actual_bytes) __attribute__((weak_import));
int native_ufs_rpmb_scsi(const uint8_t *cdb, uint32_t cdb_len, int direction, void *buf, uint32_t bytes, uint32_t *scsi_status) __attribute__((weak_import));
#endif
}
namespace {
struct Memory {
    IOBufferMemoryDescriptor *descriptor;
    uint8_t *data;
    uint64_t pa, bytes, bridge;
    bool prepared, registered;
};
Memory gWire, gImage, gRpmb;
uint8_t *gRpmbScratch;
uint32_t gApp;
bool gInitialized, gAvailable, gUncertain;
LCK_GRP_DECLARE(gAuthGroup,"uke-keyboard-auth");
LCK_MTX_DECLARE(gAuthLock,&gAuthGroup);
struct Job {
    uint32_t generation;
    uint8_t uid[16], meta[4], challenge[16], token[16], peer[16], answer[16];
    bool mutual;
    int result;
};
Job gJob;
bool gWorker, gPending, gRunning, gCompleted;

bool successful(const Sm7675ScmResult &r) {return !r.x0 && !r.x1;}
// Uke's effective FDT has no qcom,support-hypervisor on qtee_shmbridge.
// Match the OEM HLOS path: VMID 3, one NS VM, read/write on both sides.
bool allocate(Memory &m, unsigned bytes) {
    m.bytes=(bytes+4095u)&~uint64_t(4095);
    m.descriptor=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryPhysicallyContiguous)|
        IOOptionBits(kIOMemoryMapperNone)|IOOptionBits(kIOMapWriteCombineCache),m.bytes,0xfffffffffffff000ull);
    if(!m.descriptor) {
        IOLog("UKE KBD AUTH: shared allocation failed bytes=%llu\n",(unsigned long long)m.bytes);return false;
    }
    const IOReturn prepared=m.descriptor->prepare();
    if(prepared!=kIOReturnSuccess) {
        IOLog("UKE KBD AUTH: shared prepare failed result=%x\n",prepared);return false;
    }
    m.prepared=true; IOByteCount span=0;
    m.data=static_cast<uint8_t *>(m.descriptor->getBytesNoCopy());
    m.pa=m.descriptor->getPhysicalSegment(0,&span,kIOMemoryMapperNone);
    // QSEE v4+ uses 64-bit physical addresses, just like Uke's PAS metadata.
    if(!m.data || !m.pa || (m.pa&4095) || span<m.bytes || m.pa>UINT64_MAX-m.bytes) {
        IOLog("UKE KBD AUTH: shared physical range failed bytes=%llu span=%llu\n",
              (unsigned long long)m.bytes,(unsigned long long)span);return false;
    }
    bzero(m.data,m.bytes);
    // secure_buffer.h uses R=4, W=2, X=1 (distinct from SCM buffer types).
    constexpr uint64_t readWrite=4|2;
    const auto r=sm7675_scm_call(0xc,0x1e,4,m.pa|readWrite,m.pa|readWrite,m.bytes|512,3);
    if(!successful(r)) {
        IOLog("UKE KBD AUTH: bridge failed x0=%lld result=%llu\n",(long long)r.x0,(unsigned long long)r.x1);
        return false;
    }
    m.bridge=r.x2; m.registered=true; return true;
}
[[maybe_unused]] void release(Memory &m) {
    // Never reclaim pages still referenced by secure world after an incomplete call.
    if(gUncertain)return;
    if(m.data)bzero(m.data,m.bytes);
    if(m.registered) {
        const auto r=sm7675_scm_call(0xc,0x1d,1,m.bridge,0,0);
        if(r.x0) {gUncertain=true;return;}
    }
    if(m.descriptor) {if(m.prepared)m.descriptor->complete();m.descriptor->release();}
    m={};
}
#include "UkeQteeAuth.inc"
int authenticate(Job &j) {
    auto *workspace=static_cast<uint8_t *>(IOMallocData(8192));
    if(!workspace)return -24;
    bzero(workspace,8192);
    uint8_t *payload=workspace,*response=workspace+4096;
    uke_devauth_payload(payload,j.uid,j.meta,j.challenge,j.token);
    // Stock run_cmd accepts a full 4096-byte response for verification;
    // only generated host tokens have the strict 16-byte requirement.
    unsigned size=4096;
    int error=command(0x200b,payload,4096,response,&size);
    if(!error && j.mutual) {
        uke_devauth_payload(payload,j.uid,j.meta,j.peer,nullptr);size=16;
        error=command(0x2020,payload,4096,j.answer,&size);
        if(!error && size!=16)error=-25;
    }
    bzero(workspace,8192);IOFreeData(workspace,8192);return error;
}
void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"keyboard-auth");
    for(;;) {
        lck_mtx_lock(&gAuthLock);
        while(!gPending)lck_mtx_sleep(&gAuthLock,LCK_SLEEP_DEFAULT,(event_t)&gJob,THREAD_UNINT);
        Job job=gJob;gPending=false;gRunning=true;lck_mtx_unlock(&gAuthLock);
        job.result=authenticate(job);
        lck_mtx_lock(&gAuthLock);bzero(&gJob,sizeof gJob);gJob=job;gRunning=false;gCompleted=true;
        lck_mtx_unlock(&gAuthLock);bzero(&job,sizeof job);
    }
}
}

bool uke_keyboard_auth_random(uint8_t *out,unsigned bytes) {
    if(!out || bytes!=16)return false;
    read_random(out,bytes);return true;
}
bool uke_keyboard_auth_submit(uint32_t gen,const uint8_t uid[16],const uint8_t meta[4],
                              const uint8_t challenge[16],const uint8_t token[16],const uint8_t *peer) {
    lck_mtx_lock(&gAuthLock);
    if(gPending || gRunning) {lck_mtx_unlock(&gAuthLock);return false;}
    if(!gWorker) {
        thread_t thread=nullptr;
        if(kernel_thread_start(worker,nullptr,&thread)!=KERN_SUCCESS) {lck_mtx_unlock(&gAuthLock);return false;}
        thread_deallocate(thread);gWorker=true;
    }
    bzero(&gJob,sizeof gJob);gJob.generation=gen;
    memcpy(gJob.uid,uid,16);memcpy(gJob.meta,meta,4);memcpy(gJob.challenge,challenge,16);
    memcpy(gJob.token,token,16);gJob.mutual=peer!=nullptr;if(peer)memcpy(gJob.peer,peer,16);
    gPending=true;gCompleted=false;thread_wakeup((event_t)&gJob);lck_mtx_unlock(&gAuthLock);return true;
}
int uke_keyboard_auth_result(uint32_t gen,uint8_t token[16],bool *mutual) {
    lck_mtx_lock(&gAuthLock);int result=0;
    if(gCompleted) {
        if(gJob.generation==gen) {result=gJob.result?gJob.result:1;*mutual=gJob.mutual;if(result>0)memcpy(token,gJob.answer,16);}
        bzero(&gJob,sizeof gJob);gCompleted=false;
    }
    lck_mtx_unlock(&gAuthLock);return result;
}
