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
uint32_t gEnvironment, gLoader, gArchitecture;
constexpr unsigned kInvokeCapacity=0x40000;
constexpr uint32_t kImageObject=0x80000001u, kWireObject=0x80000002u;
constexpr uint32_t kCredentialsObject=0x80000003u;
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
    const uint32_t begin=qalign(16+8*n);
    for(unsigned i=0;i<(counts&15)+((counts>>4)&15);++i) {
        const uint32_t offset=w[4+2*i],bytes=w[5+2*i];
        if(offset<begin || !qrange(offset,bytes,size))return -30;
    }
    uint32_t result=2;
    if(op==65535 || op==65534) {
        if(!counts && (object==kImageObject || object==kWireObject || object==kCredentialsObject))result=0;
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
        Memory *m=target==kImageObject?&gImage:target==kWireObject?&gWire:nullptr;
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
    } else if(object==0x80000000u && op==1 && !counts) result=0;
    IOLog("UKE KBD AUTH: callback object=%x op=%u counts=%x result=%u\n",object,op,counts,result);
    w[0]=result;return 0;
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
    qcache(gImage,true);qcache(gWire,true);qcache(gInvoke,true);
    auto r=sm7675_scm_call_owned(50,6,2,0x224,gInvoke.pa,capacity,gInvoke.pa+capacity,capacity);
    qcache(gInvoke,false);qcache(gWire,false);
    unsigned callbacks=0;
    while(!r.x0 && r.x1==3 && callbacks++<64) {
        if(qasync(out,capacity,true)) {gUncertain=true;return -30;}
        if(qcallback(out,capacity)) {
            const auto *header=reinterpret_cast<const uint32_t *>(out);
            IOLog("UKE KBD AUTH: invalid callback header=%x/%x/%x/%x caller=%u/%u\n",
                  header[0],header[1],header[2],header[3],object,op);
            gUncertain=true;return -30;
        }
        // Only the callback buffer has host modifications. Clean+invalidate
        // all private shared pages before handing their ownership back.
        qcache(gImage,true);qcache(gWire,true);qcache(gInvoke,true);
        r=sm7675_scm_call_owned(50,6,1,0x22,gInvoke.pa+capacity,capacity,0);
        qcache(gInvoke,false);qcache(gWire,false);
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
    if(gInitialized)return gAvailable;
    gInitialized=true;
    const auto enabled=sm7675_scm_call(0xc,0x1c,0,0,0,0);
    if(!successful(enabled) || !allocate(gWire,0x4000) || !allocate(gInvoke,2*kInvokeCapacity))return false;
    qcredentials();
    QArg env[2]={{nullptr,0,kCredentialsObject},{nullptr,0,0}};
    int error=qinvoke(1,2,0x1100,env);
    if(!error && !env[1].object)error=-34;
    if(!error)gEnvironment=env[1].object;
    uint32_t uid=122;QArg service[2]={{&uid,4,0},{nullptr,0,0}};
    if(!error && gEnvironment)error=qinvoke(gEnvironment,0,0x1001,service);
    if(!error)gLoader=service[1].object;
    const char name[]="devauth";
    QArg lookup[3]={{const_cast<char *>(name),7,0},{&gArchitecture,4,0},{nullptr,0,0}};
    if(!error && gLoader) {
        int found=qinvoke(gLoader,2,0x1011,lookup);
        if(!found)gApp=lookup[2].object;
        else if(gUncertain)return false;
    } else error=-33;
    if(!error && !gApp) {
        if(!allocate(gImage,uke_devauth_image_size))return false;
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
    gAvailable=true;
    IOLog("UKE KBD AUTH: signed devauth TA ready id=%u QTEE architecture=%u\n",gApp,gArchitecture);return true;
}
int command(uint32_t id,const uint8_t *payload,unsigned length,uint8_t *out,unsigned *size) {
    if(!ready() || gUncertain)return -20;
    if(!uke_devauth_request(gWire.data,id,payload,length))return -21;
    uint8_t *rsp=gWire.data+UkeDevauthBlock;
    memset(rsp,0xff,UkeDevauthBlock);uke_devauth_put32(rsp+4,4096);
    uint32_t offsets[4]={},wide=gArchitecture==2;
    QArg args[10]={{gWire.data,UkeDevauthBlock,0},{rsp,UkeDevauthBlock,0},
        {offsets,sizeof offsets,0},{&wide,4,0},{gWire.data,UkeDevauthBlock,0},{rsp,UkeDevauthBlock,0},
        {nullptr,0,kWireObject},{nullptr,0,0},{nullptr,0,0},{nullptr,0,0}};
    int result=qinvoke(gApp,0,0x424,args);
    if(!result) {
        const uint32_t status=uke_devauth_u32(rsp),n=uke_devauth_u32(rsp+4);
        if(args[5].size<8 || status || n>4096 || n>*size || n>args[5].size-8) {
            IOLog("UKE KBD AUTH: TA cmd=%x status=%x length=%u\n",id,status,n);result=-23;
        } else {if(n)memcpy(out,rsp+8,n);*size=n;}
    }
    if(!gUncertain) {
        bzero(gWire.data,gWire.bytes);bzero(gInvoke.data,gInvoke.bytes);
        qcache(gWire,true);qcache(gInvoke,true);
    }
    return result;
}
