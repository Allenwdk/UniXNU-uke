// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wire format recovered from the stock OS4.0.4.0 libmidevauth.so run_cmd.
#pragma once
#include <stdint.h>
#include <string.h>
enum {UkeDevauthBlock = 0x1040, UkeDevauthPayload = 4096};
static inline void uke_devauth_put32(uint8_t *p, uint32_t x) {
    for (unsigned i=0; i<4; ++i) p[i]=uint8_t(x>>(i*8));
}
static inline uint32_t uke_devauth_u32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1])<<8 | uint32_t(p[2])<<16 | uint32_t(p[3])<<24;
}
static inline void uke_devauth_hex(uint8_t *out, const uint8_t *in, unsigned n) {
    static const char hex[]="0123456789abcdef";
    for (unsigned i=0;i<n;++i) {out[2*i]=hex[in[i]>>4];out[2*i+1]=hex[in[i]&15];}
}
// The algorithm=1 API concatenates UID hex, key-meta hex, raw challenge,
// and (verify only) token hex into a zero-filled 4096-byte payload.
static inline void uke_devauth_payload(uint8_t out[4096], const uint8_t uid[16],
                                     const uint8_t meta[4], const uint8_t challenge[16], const uint8_t *token) {
    memset(out,0,4096); uke_devauth_hex(out,uid,16); uke_devauth_hex(out+32,meta,4);
    memcpy(out+40,challenge,16); if(token) uke_devauth_hex(out+56,token,16);
}
static inline bool uke_devauth_request(uint8_t *out, uint32_t command, const uint8_t *data, unsigned size) {
    if (size>4096 || (size&&!data)) return false;
    memset(out,0,UkeDevauthBlock); uke_devauth_put32(out,1);uke_devauth_put32(out+4,command);
    uke_devauth_put32(out+8,size); if(size)memcpy(out+12,data,size);return true;
}
