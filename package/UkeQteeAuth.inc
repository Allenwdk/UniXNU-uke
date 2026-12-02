// SPDX-License-Identifier: BSD-2-Clause-Patent
// QTEE object wire format: Linux qcomtee_msg.h and stock Uke libQSEEComAPI.
// Included inside the private authentication worker namespace.
Memory gInvoke;
// Match Uke's existing non-coherent DMA ownership transitions. DSB orders
// stores but does not publish dirty lines or discard stale receive lines.
void qcache(Memory &m,bool publish) {
    if(!m.data || !m.bytes)return;
#ifdef UKE_QTEE_HOST
    qtee_cache_model(m.data,m.bytes,publish);
#else
    uint64_t ctr=0;
    __asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
    const uintptr_t line=uintptr_t(4)<<((ctr>>16)&15);
    const uintptr_t start=reinterpret_cast<uintptr_t>(m.data)&~(line-1);
    const uintptr_t end=reinterpret_cast<uintptr_t>(m.data)+m.bytes;
    for(uintptr_t p=start;p<end;p+=line) {
        if(publish)__asm__ volatile("dc civac, %0"::"r"(p):"memory");
        else __asm__ volatile("dc ivac, %0"::"r"(p):"memory");
    }
    __asm__ volatile("dsb sy":::"memory");
#endif
}
uint32_t gEnvironment, gRegCbo, gLoader, gArchitecture;
uint32_t gRpmbSectors, gRpmbRelWr;
bool gShmEnabled, gRpmbInited, gRpmbRegistered;
constexpr unsigned kInvokeCapacity=0x40000;
constexpr uint32_t kImageObject=0x80000001u, kWireObject=0x80000002u;
constexpr uint32_t kCredentialsObject=0x80000003u;
constexpr uint32_t kRpmbMemObject=0x80000004u, kRpmbCboObject=0x80000005u;
// Stock tzobj_new registers through root op2 and a credentials object.
// Use the native kernel caller UID0, not the Android service UID420000.
// Stock includes UID (key1) and wall-clock milliseconds (key6).
uint8_t kCredentials[13]={0xa2,0x01,0x00,0x06,0x1b};
void qcredentials() {
    clock_sec_t seconds=0;clock_usec_t micros=0;
    clock_get_calendar_microtime(&seconds,&micros);
    const uint64_t ms=uint64_t(seconds)*1000+uint64_t(micros)/1000;
    for(unsigned i=0;i<8;++i)kCredentials[5+i]=uint8_t(ms>>(56-8*i));
}
// Region and mapping objects are separate protocol capabilities. OEM
// MEM_MAP_SRVR_ID differs from MEM_RGN_SRVR_ID; mainline allocates a fresh
// callback-object ID when returning a mapping, even for one backing memory.
struct Mapping {uint32_t id,refs;Memory *memory;};
Mapping gMappings[16];
uint32_t gNextMapping=0x80000100u;
uint32_t qmapping(Memory &m) {
    for(auto &entry:gMappings)if(!entry.refs) {
        if(gNextMapping==UINT32_MAX)return 0;
        entry={gNextMapping++,1,&m};return entry.id;
    }
    return 0;
}
int rpmbInitDevice() {
#ifndef UKE_QTEE_HOST
    if(!&native_ufs_query_desc || !&native_ufs_rpmb_scsi)return -1;
#endif
    uint8_t dev[0x40]={}, geo[0x48]={}, unit[0x23]={};
    uint32_t devLen=0, geoLen=0, unitLen=0;
    if(native_ufs_query_desc(0x00u,0x00u,dev,sizeof dev,&devLen))return -2;
    if(native_ufs_query_desc(0x07u,0x00u,geo,sizeof geo,&geoLen))return -3;
    if(native_ufs_query_desc(0x02u,0xc4u,unit,sizeof unit,&unitLen))return -4;
    uint32_t sectors=0, relWr=0;
    if(uke_rpmb_ufs_params(dev,devLen,geo,geoLen,unit,unitLen,&sectors,&relWr))return -5;
    uint8_t tur[6]={};
    for(unsigned tries=0;tries<2;++tries) {
        uint32_t scsi=0;
        if(native_ufs_rpmb_scsi(tur,sizeof tur,0,nullptr,0,&scsi)==0 && scsi==0)break;
    }
    gRpmbSectors=sectors;gRpmbRelWr=relWr;gRpmbInited=true;
    IOLog("UKE KBD AUTH: UFS RPMB ready sectors=%u rel_wr=%u\n",sectors,relWr);
    return 0;
}
int handleRpmbInit() {
    UkeRpmbInitReq req{};
    memcpy(&req,gRpmb.data,sizeof req);
    int rc=gRpmbInited?0:rpmbInitDevice();
    if(req.version<=1u) {
        UkeRpmbInitResV1 res{};
        res.cmd_id=req.cmd_id;res.version=1u;res.status=rc;
        res.num_sectors=rc?0:gRpmbSectors;res.rel_wr_count=rc?0:gRpmbRelWr;
        memcpy(gRpmb.data,&res,sizeof res);
    } else {
        UkeRpmbInitResV2 res{};
        res.cmd_id=req.cmd_id;res.version=2u;res.status=rc;
        res.num_sectors=rc?0:gRpmbSectors;res.rel_wr_count=rc?0:gRpmbRelWr;
        res.dev_type=UkeRpmbDevUfs;
        memcpy(gRpmb.data,&res,sizeof res);
    }
    return 0;
}
int handleRpmbRead() {
    UkeRpmbRwReq req{};
    memcpy(&req,gRpmb.data,sizeof req);
    UkeRpmbRwRes res{};
    res.cmd_id=req.cmd_id;res.res_buff_offset=sizeof res;res.version=req.version;
    int rc=gRpmbInited?0:rpmbInitDevice();
    const uint32_t rel=gRpmbRelWr?gRpmbRelWr:1u;
    const uint32_t blkCnt=req.num_sectors;
    if(!gRpmbScratch || !blkCnt || blkCnt>UkeRpmbMaxSectors)rc=-10;
    const uint32_t numTrans=rc?0:((blkCnt+rel-1u)/rel);
    const uint32_t reqNeed=numTrans*UkeRpmbBlkSize;
    const uint32_t rspBytes=blkCnt*UkeRpmbBlkSize;
    if(!rc && (reqNeed>UkeRpmbMaxDataLen || rspBytes>UkeRpmbMaxDataLen ||
               req.req_buff_offset>gRpmb.bytes || reqNeed>gRpmb.bytes-req.req_buff_offset ||
               sizeof res+rspBytes>gRpmb.bytes)) {
        rc=-10;
    }
    if(!rc) {
        memcpy(gRpmbScratch,gRpmb.data+req.req_buff_offset,reqNeed);
        uint8_t *dst=gRpmb.data+sizeof res;
        uint32_t rem=blkCnt;
        for(uint32_t i=0;i<numTrans;++i) {
            const uint32_t chunk=rem>rel?rel:rem;
            const uint32_t inBytes=chunk*UkeRpmbBlkSize;
            uint8_t cdbOut[12],cdbIn[12];
            uint32_t scsi=0xffffu;
            uke_rpmb_build_cdb(cdbOut,0xb5u,UkeRpmbBlkSize);
            if(native_ufs_rpmb_scsi(cdbOut,12,1,gRpmbScratch+i*UkeRpmbBlkSize,UkeRpmbBlkSize,&scsi)!=0 || scsi!=0) {
                rc=-11;break;
            }
            uke_rpmb_build_cdb(cdbIn,0xa2u,inBytes);
            if(native_ufs_rpmb_scsi(cdbIn,12,2,dst,inBytes,&scsi)!=0 || scsi!=0) {
                rc=-12;break;
            }
            dst+=inBytes;rem-=chunk;
        }
        bzero(gRpmbScratch,reqNeed);
    }
    res.status=rc;res.res_buff_len=rc?0:rspBytes;
    if(rc)IOLog("UKE KBD AUTH: RPMB read failed rc=%d blks=%u\n",rc,blkCnt);
    memcpy(gRpmb.data,&res,sizeof res);
    return 0;
}
int handleRpmbWrite() {
    UkeRpmbRwReq req{};
    memcpy(&req,gRpmb.data,sizeof req);
    UkeRpmbRwRes res{};
    res.cmd_id=req.cmd_id;res.res_buff_offset=sizeof res;res.version=req.version;
    int rc=gRpmbInited?0:rpmbInitDevice();
    const uint32_t maxRel=gRpmbRelWr?gRpmbRelWr:1u;
    const uint32_t blkCnt=req.num_sectors;
    const uint32_t perTrans=(req.rel_wr_count && req.rel_wr_count<=maxRel)?req.rel_wr_count:maxRel;
    if(!gRpmbScratch || !blkCnt || blkCnt>UkeRpmbMaxSectors)rc=-20;
    const uint32_t reqBytes=rc?0:blkCnt*UkeRpmbBlkSize;
    if(!rc && (reqBytes>UkeRpmbMaxDataLen || req.req_buff_offset>gRpmb.bytes ||
               reqBytes>gRpmb.bytes-req.req_buff_offset || sizeof res+UkeRpmbBlkSize>gRpmb.bytes)) {
        rc=-20;
    }
    if(!rc) {
        memcpy(gRpmbScratch,gRpmb.data+req.req_buff_offset,reqBytes);
        uint8_t *dst=gRpmb.data+sizeof res;
        uint8_t resReqFrame[UkeRpmbBlkSize]={};
        resReqFrame[510]=0x00u;resReqFrame[511]=0x05u;
        uint32_t done=0;
        while(done<blkCnt) {
            const uint32_t chunk=(blkCnt-done)>perTrans?perTrans:(blkCnt-done);
            const uint32_t outBytes=chunk*UkeRpmbBlkSize;
            uint8_t cdbOut[12],cdbResOut[12],cdbIn[12];
            uint32_t scsi=0xffffu;
            uke_rpmb_build_cdb(cdbOut,0xb5u,outBytes);
            if(native_ufs_rpmb_scsi(cdbOut,12,1,gRpmbScratch+done*UkeRpmbBlkSize,outBytes,&scsi)!=0 || scsi!=0) {
                rc=-21;break;
            }
            uke_rpmb_build_cdb(cdbResOut,0xb5u,UkeRpmbBlkSize);
            if(native_ufs_rpmb_scsi(cdbResOut,12,1,resReqFrame,UkeRpmbBlkSize,&scsi)!=0 || scsi!=0) {
                rc=-22;break;
            }
            uke_rpmb_build_cdb(cdbIn,0xa2u,UkeRpmbBlkSize);
            if(native_ufs_rpmb_scsi(cdbIn,12,2,dst,UkeRpmbBlkSize,&scsi)!=0 || scsi!=0) {
                rc=-23;break;
            }
            done+=chunk;
        }
        bzero(gRpmbScratch,reqBytes);
    }
    res.status=rc;res.res_buff_len=rc?0u:uint32_t(UkeRpmbBlkSize);
    if(rc)IOLog("UKE KBD AUTH: RPMB write failed rc=%d blks=%u\n",rc,blkCnt);
    memcpy(gRpmb.data,&res,sizeof res);
    return 0;
}
int handleRpmbPartition() {
    UkeRpmbPartReq req{};
    memcpy(&req,gRpmb.data,sizeof req);
    UkeRpmbPartRes res{};
    res.cmd_id=req.cmd_id;res.status=-1;res.num_partitions=0;res.rsp_buff_offset=sizeof res;
    memcpy(gRpmb.data,&res,sizeof res);
    return 0;
}
int handleRpmbDispatch() {
    if(!gRpmb.data || gRpmb.bytes<UkeRpmbBufAlloc)return -1;
    qcache(gRpmb,false);
    uint32_t cmd=0;
    memcpy(&cmd,gRpmb.data,sizeof cmd);
    int rc=-1;
    switch(cmd) {
    case UkeRpmbCmdInit: rc=handleRpmbInit(); break;
    case UkeRpmbCmdRead: rc=handleRpmbRead(); break;
    case UkeRpmbCmdWrite: rc=handleRpmbWrite(); break;
    case UkeRpmbCmdPartition: rc=handleRpmbPartition(); break;
    default:
        IOLog("UKE KBD AUTH: RPMB unknown cmd=0x%x\n",cmd);
        rc=-1;
        break;
    }
    qcache(gRpmb,true);
    return rc;
}
struct QArg {void *data; uint32_t size, object;};
uint32_t qalign(uint32_t n) {return (n+7)&~7u;}
uint32_t qcount(uint32_t n) {return (n&15)+((n>>4)&15)+((n>>8)&15)+((n>>12)&15);}
bool qrange(uint32_t offset,uint32_t bytes,uint32_t size) {
    return offset<=size && bytes<=size-offset;
}
// Callback records are validated before exposing any mapped memory.
int qcallback(uint8_t *out,uint32_t size) {
    if(size<16)return -30;
    auto *w=reinterpret_cast<uint32_t *>(out);
    const uint32_t object=w[1],op=w[2]&65535,counts=w[3],n=qcount(counts);
    if(!object || !(object&0x80000000u) || counts>>16 || n>16 || 16+8*n>size)return -30;
    const uint32_t nib=counts&15u, nob=(counts>>4)&15u, nio=(counts>>8)&15u, noo=(counts>>12)&15u;
    const uint32_t begin=qalign(16+8*n);
    uint32_t cbEnd=begin;
    for(unsigned i=0;i<nib+nob;++i) {
        const uint32_t offset=w[4+2*i],bytes=w[5+2*i];
        if(offset<begin || !qrange(offset,bytes,size))return -30;
        const uint32_t end=qalign(offset+bytes);
        if(end>cbEnd)cbEnd=end;
    }
    uint32_t result=2;
    if(op==65535 || op==65534) {
        if(!counts && (object==kImageObject || object==kWireObject ||
                       object==kCredentialsObject || object==kRpmbMemObject ||
                       object==kRpmbCboObject))result=0;
        if(!counts)for(auto &entry:gMappings)if(entry.id==object && entry.refs) {
            if(op==65535) {if(!--entry.refs)entry.memory=nullptr;result=0;}
            else if(entry.refs<UINT32_MAX) {++entry.refs;result=0;}
            break;
        }
    } else if(object==kCredentialsObject && !op && counts==0x10 && w[5]==8) {
        const uint64_t bytes=sizeof kCredentials;
        memcpy(out+w[4],&bytes,8);w[5]=8;result=0;
    } else if(object==kCredentialsObject && op==1 && counts==0x11 && w[5]==8) {
        uint64_t offset=0;memcpy(&offset,out+w[4],8);
        if(offset<sizeof kCredentials) {
            const uint32_t remain=sizeof kCredentials-unsigned(offset);
            const uint32_t bytes=remain<w[7]?remain:w[7];
            memcpy(out+w[6],kCredentials+offset,bytes);w[7]=bytes;result=0;
        } else {w[7]=0;result=10;}
    } else if(object==kCredentialsObject && op==2 && counts==2 && w[5]==8) {
        result=1; // Stock read-only IIO object refuses write requests.
    } else if(object==0x80000000u && !op && counts==0x1110) {
        const uint32_t target=w[6];
        Memory *m=target==kImageObject?&gImage:target==kWireObject?&gWire:
                  target==kRpmbMemObject?&gRpmb:nullptr;
        const uint32_t mapping=m && m->data && w[5]>=20?qmapping(*m):0;
        if(m && m->data && w[5]>=20 && !mapping)result=5;
        if(mapping) {
            uint8_t *info=out+w[4];
            memcpy(info,&m->pa,8);memcpy(info+8,&m->bytes,8);
            // qcom_scm.h QCOM_SCM_PERM_RW, not bridge permission bits.
            // OEM smcinvoke writes these fields in the caller-sized BO and
            // preserves its size. Its native struct is 24 bytes including
            // tail padding. Do not substitute the 20-byte field sum for the
            // requested ABI size; preserve the OEM buffer contract.
            uke_devauth_put32(info+16,6);
            if(w[5]>=24)memset(info+20,0,4);
            w[8]=mapping;result=0;
            IOLog("UKE KBD AUTH: map target=%x info_bytes=%u region_bytes=%llu image_bytes=%u\n",
                  target,w[5],(unsigned long long)m->bytes,uke_devauth_image_size);
        }
    } else if(object==0x80000000u && op==1 && !counts) {
        IOSleep(1);result=0;
    } else if(object==0x80000000u && op==2 && nib>=1 && w[5]>=4) {
        uint32_t ms=0;memcpy(&ms,out+w[4],4);
        if(ms>5000u)ms=5000u;
        IOSleep(ms);result=0;
    } else if(object==kRpmbCboObject) {
        if(!op) {
            const int rc=handleRpmbDispatch();
            for(unsigned i=0;i<nob;++i) {
                const uint32_t off=w[4+2*(nib+i)],sz=w[5+2*(nib+i)];
                if(sz)memset(out+off,0,sz);
                w[5+2*(nib+i)]=(sz==4u)?4u:0u;
            }
            for(unsigned i=0;i<noo;++i)w[4+2*(nib+nob+nio+i)]=0;
            result=rc==0?0u:1u;
        } else if(op==1) {
            result=0;
        }
    }
    IOLog("UKE KBD AUTH: callback object=%x op=%u counts=%x result=%u\n",object,op,counts,result);
    w[0]=result;
    if(cbEnd<size)memset(out+cbEnd,0,size-cbEnd);
    return 0;
}
int qasync(uint8_t *out,unsigned size,bool callback) {
    unsigned start=0;
    const auto *header=reinterpret_cast<const uint32_t *>(out);
    if(callback) {
        if(size<16 || header[3]>>16 || qcount(header[3])>16)return -30;
        start=qalign(16+8*qcount(header[3]));
        if(start>size)return -30;
        const unsigned buffers=(header[3]&15)+((header[3]>>4)&15);
        for(unsigned i=0;i<buffers;++i) {
            unsigned offset=header[4+2*i],bytes=header[5+2*i];
            if(!qrange(offset,bytes,size))return -30;
            if(offset+bytes>start)start=qalign(offset+bytes);
        }
    }
    if(!qrange(start,12,size))return 0;
    const auto *msg=reinterpret_cast<const uint32_t *>(out+start);
    if((msg[0]>>16)!=1)return 0; // no advertised async record
    if(msg[1]!=65535 || msg[2]>(size-start-12)/4)return -30;
    for(unsigned i=0;i<msg[2];++i) {
        uint32_t releaseMessage[4]={0,msg[3+i],65535,0};
        if(qcallback(reinterpret_cast<uint8_t *>(releaseMessage),sizeof releaseMessage) || releaseMessage[0])return -30;
    }
    return 0;
}
int qinvoke(uint32_t object,uint32_t op,uint32_t counts,QArg *args) {
    const unsigned ib=counts&15,ob=(counts>>4)&15,oi=(counts>>8)&15,oo=(counts>>12)&15;
    const unsigned n=ib+ob+oi+oo;
    if(counts>>16 || n>16 || !gInvoke.data || (n&&!args))return -30;
    constexpr unsigned capacity=kInvokeCapacity;
    uint8_t *in=gInvoke.data,*out=in+capacity;
    bzero(in,2*capacity);auto *w=reinterpret_cast<uint32_t *>(in);
    w[0]=object;w[1]=op;w[2]=counts;
    uint32_t offset=qalign(12+8*n),offsets[16]={},sizes[16]={};
    for(unsigned i=0;i<ib+ob;++i) {
        if(!qrange(offset,args[i].size,capacity) || (args[i].size&&!args[i].data))return -30;
        offsets[i]=offset;sizes[i]=args[i].size;w[3+2*i]=offset;w[4+2*i]=sizes[i];
        if(i<ib && sizes[i])memcpy(in+offset,args[i].data,sizes[i]);
        offset=qalign(offset+sizes[i]);
    }
    for(unsigned i=ib+ob;i<n;++i)w[3+2*i]=args[i].object;
    qcache(gImage,true);qcache(gWire,true);qcache(gRpmb,true);qcache(gInvoke,true);
    auto r=sm7675_scm_call_owned(50,6,2,0x224,gInvoke.pa,capacity,gInvoke.pa+capacity,capacity);
    qcache(gInvoke,false);qcache(gRpmb,false);qcache(gWire,false);
    unsigned callbacks=0;
    while(!r.x0 && r.x1==3 && callbacks++<512) {
        if(qasync(out,capacity,true)) {gUncertain=true;return -30;}
        if(qcallback(out,capacity)) {
            const auto *header=reinterpret_cast<const uint32_t *>(out);
            IOLog("UKE KBD AUTH: invalid callback header=%x/%x/%x/%x caller=%u/%u\n",
                  header[0],header[1],header[2],header[3],object,op);
            gUncertain=true;return -30;
        }
        // Only the callback buffer has host modifications. Clean+invalidate
        // all private shared pages before handing their ownership back.
        qcache(gImage,true);qcache(gWire,true);qcache(gRpmb,true);qcache(gInvoke,true);
        r=sm7675_scm_call_owned(50,6,1,0x22,gInvoke.pa+capacity,capacity,0);
        qcache(gInvoke,false);qcache(gRpmb,false);qcache(gWire,false);
    }
    __asm__ volatile("dsb sy":::"memory");
    if(r.x0 || r.x1) {
        gUncertain=true;
        IOLog("UKE KBD AUTH: QTEE transport object=%u op=%u x0=%lld type=%llu\n",object,op,
              (long long)r.x0,(unsigned long long)r.x1);return -31;
    }
    if(qasync(out,capacity,false)) {gUncertain=true;return -30;}
    if(int32_t(r.x2)) {
        IOLog("UKE KBD AUTH: QTEE object=%u op=%u result=%d\n",object,op,int32_t(r.x2));return -32;
    }
    // Secure world may shrink outputs; it cannot move them outside their slots.
    for(unsigned i=ib;i<ib+ob;++i) {
        if(w[3+2*i]!=offsets[i] || w[4+2*i]>sizes[i]) {gUncertain=true;return -30;}
        args[i].size=w[4+2*i];
        if(args[i].size)memcpy(args[i].data,in+offsets[i],args[i].size);
    }
    for(unsigned i=ib+ob+oi;i<n;++i) {
        if(w[3+2*i]&0x80000000u) {gUncertain=true;return -30;}
        args[i].object=w[3+2*i];
    }
    return 0;
}
bool ready() {
    if(gAvailable)return true;
    if(gUncertain)return false;
    if(!gRpmbInited) {
        const int rpmbErr=rpmbInitDevice();
        if(rpmbErr) {
            IOLog("UKE KBD AUTH: UFS RPMB init not ready err=%d\n",rpmbErr);
            return false;
        }
    }
    if(!gShmEnabled) {
        const auto enabled=sm7675_scm_call(0xc,0x1c,0,0,0,0);
        if(!successful(enabled))return false;
        gShmEnabled=true;
    }
    if(!gRpmbScratch) {
        gRpmbScratch=static_cast<uint8_t *>(IOMallocData(UkeRpmbMaxDataLen));
        if(!gRpmbScratch)return false;
    }
    if(!gWire.data && !allocate(gWire,0x4000))return false;
    if(!gInvoke.data && !allocate(gInvoke,2*kInvokeCapacity))return false;
    if(!gRpmb.data && !allocate(gRpmb,UkeRpmbBufAlloc))return false;
    int error=0;
    if(!gEnvironment) {
        qcredentials();
        QArg env[2]={{nullptr,0,kCredentialsObject},{nullptr,0,0}};
        error=qinvoke(1,2,0x1100,env);
        if(!error && !env[1].object)error=-34;
        if(error) {IOLog("UKE KBD AUTH: QTEE root env failed error=%d\n",error);return false;}
        gEnvironment=env[1].object;
    }
    if(!gRegCbo) {
        uint32_t uid=87;QArg service[2]={{&uid,4,0},{nullptr,0,0}};
        error=qinvoke(gEnvironment,0,0x1001,service);
        if(!error && !service[1].object)error=-35;
        if(error) {IOLog("UKE KBD AUTH: QTEE service 87 failed error=%d\n",error);return false;}
        gRegCbo=service[1].object;
    }
    if(!gRpmbRegistered) {
        uint32_t svc=UkeRpmbServiceId;
        QArg reg[3]={{&svc,4,0},{nullptr,0,kRpmbCboObject},{nullptr,0,kRpmbMemObject}};
        error=qinvoke(gRegCbo,0,0x0201,reg);
        if(error) {IOLog("UKE KBD AUTH: QTEE RPMB register 0x2000 failed error=%d\n",error);return false;}
        gRpmbRegistered=true;
    }
    if(!gLoader) {
        uint32_t uid=122;QArg service[2]={{&uid,4,0},{nullptr,0,0}};
        error=qinvoke(gEnvironment,0,0x1001,service);
        if(!error && !service[1].object)error=-33;
        if(error) {IOLog("UKE KBD AUTH: QTEE service 122 failed error=%d\n",error);return false;}
        gLoader=service[1].object;
    }
    const char name[]="devauth";
    if(!gApp) {
        QArg lookup[3]={{const_cast<char *>(name),7,0},{&gArchitecture,4,0},{nullptr,0,0}};
        int found=qinvoke(gLoader,2,0x1011,lookup);
        if(!found)gApp=lookup[2].object;
        else if(gUncertain)return false;
    }
    if(!gApp) {
        if(!gImage.data && !allocate(gImage,uke_devauth_image_size))return false;
        memcpy(gImage.data,uke_devauth_image,uke_devauth_image_size);
        QArg load[3]={{const_cast<char *>(name),7,0},{nullptr,0,kImageObject},{nullptr,0,0}};
        error=qinvoke(gLoader,0,0x1101,load);
        if(!error)gApp=load[2].object;
        if(!error)gArchitecture=uke_devauth_image[4];
    }
    if(error || !gApp || (gArchitecture!=1 && gArchitecture!=2)) {
        IOLog("UKE KBD AUTH: QTEE signed load failed error=%d architecture=%u app=%u\n",error,gArchitecture,gApp);
        return false;
    }
    gInitialized=true;gAvailable=true;
    IOLog("UKE KBD AUTH: signed devauth TA ready id=%u QTEE architecture=%u\n",gApp,gArchitecture);return true;
}
int command(uint32_t id,const uint8_t *payload,unsigned length,uint8_t *out,unsigned *size) {
    if(!ready() || gUncertain)return -20;
    if(!uke_devauth_request(gWire.data,id,payload,length))return -21;
    uint8_t *rsp=gWire.data+UkeDevauthBlock;
    memset(rsp,0xff,UkeDevauthBlock);uke_devauth_put32(rsp+4,4096);
    uint32_t wide=gArchitecture==2;
    uint8_t empty=0;
    QArg args[10]={{gWire.data,UkeDevauthBlock,0},{rsp,UkeDevauthBlock,0},
        {&empty,0,0},{&wide,4,0},{gWire.data,UkeDevauthBlock,0},{rsp,UkeDevauthBlock,0},
        {nullptr,0,0},{nullptr,0,0},{nullptr,0,0},{nullptr,0,0}};
    int result=qinvoke(gApp,0,0x424,args);
    if(!result) {
        const uint32_t status=uke_devauth_u32(rsp),n=uke_devauth_u32(rsp+4);
        const bool statusOk=(status==0) || (id==0x2020u && status==UkeDevauthNoFsStatus);
        if(args[5].size<8 || !statusOk || n>4096 || n>*size || n>args[5].size-8) {
            IOLog("UKE KBD AUTH: TA cmd=%x status=%x length=%u\n",id,status,n);result=-23;
        } else {if(n)memcpy(out,rsp+8,n);*size=n;}
    }
    if(!gUncertain) {
        bzero(gWire.data,gWire.bytes);bzero(gInvoke.data,gInvoke.bytes);
        if(gRpmb.data)bzero(gRpmb.data,gRpmb.bytes);
        qcache(gWire,true);qcache(gInvoke,true);qcache(gRpmb,true);
    }
    return result;
}
