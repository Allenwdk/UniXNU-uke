// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../KeyboardAuth.h"
#include "../UkeDevauthProtocol.h"
#include <cassert>
#include <cstdio>
#include <vector>
#include <array>
struct IO {
    bool connected=true, sendOk=true, queued=false, mutual=true;
    uint64_t time=1; uint32_t gen=0; int answer=0; unsigned submitted=0;
    std::vector<std::vector<uint8_t>> sent;
    uint64_t now(){return time;} bool attached(){return connected;}
    bool send(uint8_t cmd,const uint8_t *p,unsigned n){
        uint8_t wire[67]={};assert(wn8030_auth_command(wire,cmd,p,n)==67);
        assert(wire[0]==0x4c&&wire[1]==0x32&&wire[3]==0x4f&&wire[4]==0x31&&wire[7]==cmd);
        uint8_t sum=0;for(unsigned i=3;i<9+n;++i)sum+=wire[i];assert(sum==wire[9+n]);
        sent.emplace_back(wire,wire+67);return sendOk;
    }
    bool random(uint8_t *p,unsigned n){assert(n==16);memset(p,0xa5,n);return true;}
    bool submit(uint32_t g,const uint8_t *uid,const uint8_t *meta,const uint8_t *challenge,
                const uint8_t *token,const uint8_t *peer){
        assert(uid[0]==0x11&&meta[3]==2&&challenge[0]==0xa5&&token[0]==0x22);
        gen=g;mutual=peer!=nullptr;queued=true;++submitted;return true;
    }
    int result(uint32_t g,uint8_t *out,bool *m){assert(g==gen);*m=mutual;if(answer>0)memset(out,0x33,16);return answer;}
    void status(unsigned,unsigned){}
};
static std::array<uint8_t,65> packet(uint8_t cmd,unsigned len) {
    std::array<uint8_t,65> p{};p[0]=0x24;p[2]=0x38;p[3]=0x80;p[4]=cmd;p[5]=len;return p;
}
static Wn8030Frame seal(std::array<uint8_t,65> &p) {
    uint8_t sum=0;for(unsigned i=0;i<6u+p[5];++i)sum+=p[i];p[6+p[5]]=sum;
    Wn8030Frame f{};f.record=p.data();f.wire_length=p.size();return f;
}
int main(){
    KeyboardAuth a;IO io;a.begin(io);assert(a.phase==KeyboardAuth::Init);
    assert(!memcmp(io.sent[0].data()+9,"MIAUTH",6));
    auto init=packet(0x31,26);init[8]=0x11;init[24]=0x40;init[27]=2;init[31]=2;
    auto f=seal(init);init[32]^=1;a.report(io,f);assert(a.phase==KeyboardAuth::Init&&io.sent.size()==1);
    f=seal(init);f.wire_length=32;a.report(io,f);assert(a.phase==KeyboardAuth::Init);
    f=seal(init);a.report(io,f);assert(a.phase==KeyboardAuth::Challenge&&io.sent.size()==2);
    auto rsp=packet(0x32,32);rsp[6]=0x22;rsp[22]=0x44;f=seal(rsp);
    a.report(io,f);assert(a.phase==KeyboardAuth::Crypto&&io.submitted==1);
    a.report(io,f);assert(io.submitted==1);a.step(io);assert(a.phase==KeyboardAuth::Crypto);
    io.answer=1;a.step(io);assert(a.phase==KeyboardAuth::Complete&&io.sent.size()==3);
    assert(io.sent.back()[7]==0x33&&io.sent.back()[9]==0x33);
    a.reset();assert(a.phase==KeyboardAuth::Idle&&a.generation!=io.gen&&!a.uid[0]);
    a.begin(io);f=seal(init);a.report(io,f);rsp[5]=16;f=seal(rsp);a.report(io,f);
    io.answer=-23;a.step(io);assert(a.phase==KeyboardAuth::Failed&&a.error==23&&io.sent.back()[7]!=0x33);
    io.time+=5000;a.step(io);assert(a.phase==KeyboardAuth::Init&&a.attempts==2);
    io.time+=5000;a.step(io);assert(a.phase==KeyboardAuth::Failed&&a.error==8);
    io.connected=false;io.time+=6000;auto n=io.sent.size();a.step(io);assert(io.sent.size()==n);
    // Independent stock TA wire layout: version, cmd, payload length, hex/raw mix.
    uint8_t payload[4096],wire[UkeDevauthBlock];uint8_t uid[16]={0x12,0xab},meta[4]={0,0,0,2},c[16]={0x87},t[16]={0xcd};
    uke_devauth_payload(payload,uid,meta,c,t);
    assert(!memcmp(payload,"12ab",4)&&!memcmp(payload+32,"00000002",8)&&payload[40]==0x87);
    assert(!memcmp(payload+56,"cd00",4)&&!payload[88]);
    assert(uke_devauth_request(wire,0x200b,payload,4096));
    assert(uke_devauth_u32(wire)==1&&uke_devauth_u32(wire+4)==0x200b&&uke_devauth_u32(wire+8)==4096);
    assert(!memcmp(wire+12,payload,4096));assert(!uke_devauth_request(wire,1,payload,4097));
    puts("PASS real auth routes/checksums, truncation, duplicate response, async verification, confirmation, failure/retry/detach, stock TA format");
}
