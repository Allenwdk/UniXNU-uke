// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wire format recovered from the stock OS4.0.4.0 libmidevauth.so run_cmd.
#pragma once
#include <stdint.h>
#include <string.h>
enum {
    UkeDevauthBlock = 0x1040,
    UkeDevauthPayload = 4096,
    UkeDevauthNoFsStatus = 0xaa00000du,
    UkeRpmbServiceId = 0x2000u,
    UkeRpmbMaxDataLen = 20000u,
    UkeRpmbBufAlloc = 24576u,
    UkeRpmbBlkSize = 512u,
    UkeRpmbMaxSectors = UkeRpmbMaxDataLen / UkeRpmbBlkSize,
    UkeRpmbDevUfs = 9u,
    UkeRpmbCmdInit = 0x101u,
    UkeRpmbCmdRead = 0x102u,
    UkeRpmbCmdWrite = 0x103u,
    UkeRpmbCmdPartition = 0x104u,
};
struct UkeRpmbInitReq {
    uint32_t cmd_id;
    uint32_t version;
} __attribute__((packed));
struct UkeRpmbInitResV1 {
    uint32_t cmd_id;
    uint32_t version;
    int32_t status;
    uint32_t num_sectors;
    uint32_t rel_wr_count;
} __attribute__((packed));
struct UkeRpmbInitResV2 {
    uint32_t cmd_id;
    uint32_t version;
    int32_t status;
    uint32_t num_sectors;
    uint32_t rel_wr_count;
    uint32_t dev_type;
    uint32_t reserved[4];
} __attribute__((packed));
struct UkeRpmbRwReq {
    uint32_t cmd_id;
    uint32_t num_sectors;
    uint32_t req_buff_len;
    uint32_t req_buff_offset;
    uint32_t version;
    uint32_t rel_wr_count;
} __attribute__((packed));
struct UkeRpmbRwRes {
    uint32_t cmd_id;
    int32_t status;
    uint32_t res_buff_len;
    uint32_t res_buff_offset;
    uint32_t version;
} __attribute__((packed));
struct UkeRpmbPartReq {
    uint32_t cmd_id;
    uint32_t version;
    uint32_t dev_id;
} __attribute__((packed));
struct UkeRpmbPartRes {
    uint32_t cmd_id;
    int32_t status;
    uint32_t num_partitions;
    uint32_t rsp_buff_offset;
} __attribute__((packed));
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
static inline int uke_rpmb_ufs_params(const uint8_t *dev_desc, uint32_t dev_len,
                                      const uint8_t *geo_desc, uint32_t geo_len,
                                      const uint8_t *unit_desc, uint32_t unit_len,
                                      uint32_t *sectors_512, uint32_t *rel_wr_count) {
    if (!dev_desc || !geo_desc || !unit_desc || !sectors_512 || !rel_wr_count) return -1;
    if (dev_len < 18 || geo_len < 24 || unit_len < 20) return -1;
    const uint16_t spec_ver = static_cast<uint16_t>((uint16_t(dev_desc[16]) << 8) | dev_desc[17]);
    const uint32_t rel = geo_desc[23];
    if (!rel) return -1;
    const uint32_t blks = (uint32_t(unit_desc[15]) << 24) | (uint32_t(unit_desc[16]) << 16) |
                          (uint32_t(unit_desc[17]) << 8) | unit_desc[18];
    uint32_t secs = 0;
    if (spec_ver < 0x0300u) secs = blks / 2u;
    else {
        secs = uint32_t(unit_desc[19]) * 256u;
        if (!secs) secs = blks / 2u;
    }
    if (!secs) return -1;
    *sectors_512 = secs;
    *rel_wr_count = rel;
    return 0;
}
static inline void uke_rpmb_build_cdb(uint8_t cdb[12], uint8_t opcode, uint32_t xfer_bytes) {
    memset(cdb, 0, 12);
    cdb[0] = opcode;
    cdb[1] = 0xecu;
    cdb[2] = 0x00u;
    cdb[3] = 0x01u;
    cdb[6] = static_cast<uint8_t>(xfer_bytes >> 24);
    cdb[7] = static_cast<uint8_t>(xfer_bytes >> 16);
    cdb[8] = static_cast<uint8_t>(xfer_bytes >> 8);
    cdb[9] = static_cast<uint8_t>(xfer_bytes & 0xffu);
}
