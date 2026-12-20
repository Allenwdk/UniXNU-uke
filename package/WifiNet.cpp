// SPDX-License-Identifier: BSD-2-Clause-Patent
// The WiFi module's network side: the Ethernet interface the system routes through, the registry entries by which the wireless daemon and
// the network configuration find a wireless interface, and the Apple80211 requests (ioctls on that interface) the daemon uses to scan,
// join and read state. Nothing here talks to the radio: it calls the module's station interface (nw_abi.h) and turns what it answers into
// the structures the system's wireless framework reads.
//
// Layouts below are those the framework reads and writes; where a field's meaning is not known it is left zero. Every request is written
// to the log (type, direction, length) and a request that is not handled is refused, so which ones the framework needs shows in the log.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <sys/kern_event.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include <net/if_types.h>
#include <netinet/in.h>
#include <sys/kpi_mbuf.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/systm.h>
#include <stdarg.h>
#include "nw_abi.h"
#include "nw_control_endpoint.h"
#include "WifiScanResult.h"
#include "WifiScan.h"
#include "WifiScanPolicy.h"

extern "C" void native_wifi_logf(int level, const char *fmt, ...);
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size);
extern "C" void sheng_wifi_wake(void);   // WifiProbe.cpp: the WiFi thread sends the queued frame now
// macOS bridge (package/ShengEthernet.cpp): when ethernet=1 is active, en0 is owned by
// ShengEthernet/ShengWifiInterface (real IONetworkingFamily + ShengWifiUserClient for
// airportd/sharingd/wifivelocityd). Weak so iPadOS builds without ShengEthernet still link.
extern "C" bool sheng_ethernet_wifi_attach(int (*output)(mbuf_t), int (*request)(unsigned long, void *),
                                           int (*kernelRequest)(unsigned long, void *, void *, uint32_t)) __attribute__((weak_import));
extern "C" void sheng_ethernet_wifi_link(bool up) __attribute__((weak_import));
extern "C" ifnet_t sheng_ethernet_ifnet(void) __attribute__((weak_import));
extern "C" volatile int sheng_ethernet_state __attribute__((weak_import));

#define SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

// (the header declares it without C linkage; the symbol is the C one)
extern "C" int sheng_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
extern "C" int boot_kthread_report(const char *name, char *out, unsigned size);   // BootUiTraceProbe.c
extern "C" unsigned boot_cpu_kick(char *out, unsigned size);                      // BootUiTraceProbe.c

namespace {

struct apple80211req {
  char req_if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  user_addr_t req_data __attribute__((aligned(8)));
};

// request types
enum {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10, kScanResult = 11,
  kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19, kAssociate = 20, kAssociateResult = 21,
  kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51,
  kRadioInfo = 54, kMcs = 57, kScanReqMultiple = 86, kScanCacheClear = 90, kCurrentNetwork = 103, kChannelsInfo = 207, kHwSupportedChannels = 254,
  kRssiBounds = 106, kAbortScan = 382, kBeaconScanCache = 390, kVirtualIfState = 503, kDeviceTypeInDhcpAllow = 552, kProtocolCleanupComplete = 560, kConnectionId = 563,
};
// events
enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10, kEvDriverAvailable = 55 };
// results of an association, as the framework numbers them
enum { kAssocPending = 0, kAssocOk = 1, kAssocFailed = 2, kAssocTimeout = 9, kAssocBadKey = 21 };

// 26C5035r apple80211_join_status (548 bytes): ten 52-byte AP records, retVal/ieeeStatus/reason,
// result at 0x214, has_result at 0x218, and joined candidate MAC at 0x21c..0x221 (+2 B pad).
struct assoc_event27 {
  uint8_t attempts[10][52];
  uint32_t reserved[2], reason, result, has_result;
  uint8_t join_addr[6], join_pad[2];
};
static_assert(sizeof(assoc_event27) == 548 && __builtin_offsetof(assoc_event27, result) == 0x214 &&
              __builtin_offsetof(assoc_event27, has_result) == 0x218 &&
              __builtin_offsetof(assoc_event27, join_addr) == 0x21c, "26C5035r association event");

// 26C5035r APPLE80211_M_BSSID_CHANGED (28 bytes): CoreWiFi CWFXPCRequestProxy validates length == 28 and reads
// reason at offset 0x18 (2 = BSSID_CHANGE_REASON_LINK_DOWN, 3 = BSSID_CHANGE_REASON_LINK_UP_JOIN).
enum { kBssidChangeLinkDown = 2, kBssidChangeLinkUpJoin = 3 };
struct bssid_changed_event {
  uint32_t reserved[6];
  uint32_t reason;
};
static_assert(sizeof(bssid_changed_event) == 28 && __builtin_offsetof(bssid_changed_event, reason) == 0x18,
              "26C5035r bssid changed event");

// 26C5035r APPLE80211_M_DRIVER_AVAILABLE (0x37 / 55): airportd _bsd_80211_event_callback reads
// flags (+0x04), available (+0x08), reason (+0x10), subreason (+0x14), and reasonString (+0x1c).
struct driver_available_event {
  uint32_t version;
  uint32_t flags;
  uint32_t available;
  uint32_t event_id;
  uint32_t reason;
  uint32_t subreason;
  uint32_t minor_reason;
  char reason_string[64];
};
static_assert(__builtin_offsetof(driver_available_event, flags) == 0x04 &&
              __builtin_offsetof(driver_available_event, available) == 0x08 &&
              __builtin_offsetof(driver_available_event, reason) == 0x10 &&
              __builtin_offsetof(driver_available_event, subreason) == 0x14 &&
              __builtin_offsetof(driver_available_event, reason_string) == 0x1c,
              "26C5035r driver available event");

using channel = sheng_wifi_channel;
struct channels_list { uint32_t version, count; channel list[401]; uint32_t unused; };           // 4824 bytes
using scan_result = sheng_wifi_scan_result;
// 24A446 requests the complete record, including the continuous-clock timestamp.
constexpr unsigned kBeaconResultSize = SHENG_WIFI_SCAN_RESULT_BYTES;
static_assert(__builtin_offsetof(scan_result, age_ms) == 0x84 &&
              __builtin_offsetof(scan_result, elements_length) == 0x8a, "24A446 scan result prefix");
struct assoc_parameters {
  uint32_t ssid_length; uint8_t ssid[32]; uint8_t bssid[6], unused[2];
  uint32_t key_version, key_length, key_cipher; uint16_t key_flags, key_index; uint8_t key[64];
};
struct assoc_request {                                                                            // legacy: 592 bytes
  uint32_t version; uint16_t mode, auth_lower, auth_upper, unused;
  assoc_parameters network; uint8_t rest[0x250 - 0x88];
};
// 24A446 IO80211 __performAssociation uses 32-bit authentication fields. The network
// prefix moves by four bytes; the trailing fields also grow. Both requests use version 1.
struct assoc_request27 {                                                                          // 656 bytes
  uint32_t version; uint16_t mode, unused; uint32_t auth_lower, auth_upper;
  assoc_parameters network; uint8_t rest[0x290 - 0x8c];
};
struct link_event { uint8_t down, unused0[3]; int32_t rssi; uint16_t snr, noise; uint8_t unused1[4]; uint8_t involuntary, unused2[3]; uint32_t reason, subreason; uint8_t unused3[4]; };
static_assert(sizeof(scan_result) == SHENG_WIFI_SCAN_RESULT_BYTES && __builtin_offsetof(scan_result, ssid_length) == 0x60 && __builtin_offsetof(scan_result, age_ms) == 0x84 &&
              __builtin_offsetof(scan_result, elements) == SHENG_WIFI_SCAN_ELEMENTS &&
              __builtin_offsetof(scan_result, timestamp) == SHENG_WIFI_SCAN_TIMESTAMP, "scan result layout");
static_assert(sizeof(assoc_parameters) == 0x7c && __builtin_offsetof(assoc_parameters, key) == 0x3c &&
              __builtin_offsetof(assoc_parameters, key_length) == 0x30 &&
              __builtin_offsetof(assoc_parameters, key_cipher) == 0x34, "association network prefix");
static_assert(sizeof(assoc_request) == 592 && __builtin_offsetof(assoc_request, network) == 0x0c, "legacy association layout");
static_assert(sizeof(assoc_request27) == 656 && __builtin_offsetof(assoc_request27, network) == 0x10, "24A446 association layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");

ifnet_t gIf;
bool gUsingEthernet;
bool gStarted;
inline ifnet_t current_ifnet() {
  return gUsingEthernet && sheng_ethernet_ifnet ? sheng_ethernet_ifnet() : gIf;
}
uint8_t gMac[6];
lck_grp_t *gGrp;
lck_mtx_t *gLock;
bool gPower = true;
bool gLinkSuppressed;   // hide the old station snapshot while an explicit disconnect drains
bool gKeyed;   // the last join used a passphrase
uint32_t gRxFrames, gRxErrors; int gRxLastError;
uint32_t gRxNoBuffer, gRxChains, gRxLongest;   // frames dropped for want of a buffer, frames that took a chain, the longest frame
mbuf_t gRxHead, gRxTail;
mbuf_t gRxSpare;
uint32_t gRxBulkAllocations, gRxAllocRetries;
uint32_t gRxPendingPackets, gRxPendingBytes, gRxBatches, gRxLargestBatch;
struct { unsigned count, kicks, cleared, longest; bool kicked; } gStall;   // input thread stalls (check_input)   // frames handed to the stack, refused ones and the last refusal
int gAssocResult = kAssocPending;
uint32_t gConnectionId;
uint32_t gLastCleanedConnectionId;
bool gAssocModern;
bool gJoinPending;
unsigned gScanCursor, gBeaconScanCursor, gScanning;
uint64_t gCacheRefreshAfter;
sheng_wifi_air gAir;
uint64_t gLinkUpMs;
thread_call_t gCachedScan;
bool gSleepSavedPower;
bool gSleepWasAssociated;
bool gUserJoin;   // the wireless daemon joined, left or switched the radio itself: the unattended test join steps aside
uint32_t gLogged[256 / 32];

void log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log(int level, const char *fmt, ...) {
  char line[160]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
  native_wifi_logf(level, "%s", line);
}

// ---- events to the framework: class IEEE 802.11 (6), subclass 1, data starting with the interface name ----
void post_event(uint32_t code, const void *payload, size_t length) {
  char name[16] = "en0";
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = 6; msg.kev_subclass = 1; msg.event_code = code;
  msg.dv[0].data_length = sizeof name; msg.dv[0].data_ptr = name;
  msg.dv[1].data_length = static_cast<uint32_t>(length); msg.dv[1].data_ptr = const_cast<void *>(payload);
  const int error = sheng_kev_post(&msg);
  if (code != kEvScanDone || error) log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);
}
// link state for the network configuration: the interface's flags and the stack's own link events
void post_link(bool up) {
  if (gUsingEthernet && sheng_ethernet_wifi_link) { sheng_ethernet_wifi_link(up); return; }
  if (!gIf) return;
  ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
  struct { struct net_event_data data; } payload; memset(&payload, 0, sizeof payload);
  payload.data.if_family = IFNET_FAMILY_ETHERNET; payload.data.if_unit = 0; snprintf(payload.data.if_name, sizeof payload.data.if_name, "en");
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = KEV_NETWORK_CLASS; msg.kev_subclass = KEV_DL_SUBCLASS; msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
  msg.dv[0].data_length = sizeof payload; msg.dv[0].data_ptr = &payload;
  sheng_kev_post(&msg);
}

void post_driver_available(bool available, const char *reason_str) {
  driver_available_event ev{};
  ev.version = 1;
  ev.available = available ? 1u : 0u;
  if (reason_str && *reason_str) {
    strlcpy(ev.reason_string, reason_str, sizeof ev.reason_string);
  }
  post_event(kEvDriverAvailable, &ev, sizeof ev);
}
void post_link_down(bool involuntary, int reason) {
  post_link(false);
  link_event ev{}; ev.down = 1; ev.involuntary = involuntary; ev.reason = static_cast<uint32_t>(reason);
  post_event(kEvLinkChanged, &ev, sizeof ev);
  bssid_changed_event bev{}; bev.reason = kBssidChangeLinkDown;
  post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, &bev, sizeof bev);
}
void post_association_result() {
  if (gAssocModern) {
    assoc_event27 event{}; event.result = gAssocResult; event.has_result = 1;
    nw_wifi_status current; nw_wifi_status_get(&current);
    memcpy(event.attempts[0], current.bssid, 6);
    memcpy(event.join_addr, current.bssid, 6);
    post_event(kEvAssocDone, &event, sizeof event);
  } else post_event(kEvAssocDone, nullptr, 0);
}
void disconnect_user() {
  const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
  gUserJoin = true; gLinkSuppressed = true; gAssocResult = kAssocFailed;
  nw_wifi_disconnect();
  sheng_wifi_wake();
  // A requested disconnect suppresses the station's link_lost callback. Notify
  // both BSD and Apple80211 here, before asynchronous firmware teardown completes.
  log(6, "wifi-net: explicit link down");
  post_link_down(false, 0);
  if (pending) post_association_result();
}
int drain_disconnect() {
  disconnect_user(); sheng_wifi_wake();
  // Ioctls run on the requesting process, independently of the station worker.
  // Do not replace its one-slot DISCONNECT request with CONNECT before teardown.
  for (unsigned waited = 0; waited < 2000; waited += 10) {
    nw_wifi_status current; nw_wifi_status_get(&current);
    if (current.state < NW_STA_AUTH) return 0;
    IOSleep(10);
  }
  log(4, "wifi-net: disconnect did not drain within 2000 ms");
  return ETIMEDOUT;
}
void visible_status(nw_wifi_status &st) {
  nw_wifi_status_get(&st);
  if (gPower && gLinkSuppressed && st.state < NW_STA_AUTH && !nw_wifi_teardown_pending()) gLinkSuppressed = false;
  if (!gPower || gLinkSuppressed) {
    st.state = NW_STA_IDLE; st.ssid_len = 0; memset(st.ssid, 0, sizeof st.ssid);
    memset(st.bssid, 0, sizeof st.bssid); st.freq_mhz = 0; st.signal_dbm = 0;
  }
}

// ---- what the module tells us ----
uint64_t continuous_ms() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &ns); return ns / 1000000ULL; }
void on_scan_done() { gScanCursor = 0; __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); post_event(kEvScanDone, nullptr, 0); }
void cached_scan_done(thread_call_param_t, thread_call_param_t) { on_scan_done(); }
void on_connect_done(int result) {
  if (!gPower || gLinkSuppressed) {
    log(6, "wifi-net: ignore join completion after explicit disconnect: %d", result);
    return;
  }
  nw_wifi_status snapshot; nw_wifi_status_get(&snapshot);
  if (result == NW_RES_OK && snapshot.state != NW_STA_UP) {
    log(6, "wifi-net: ignore authorization without an active link"); return;
  }
  gAssocResult = result == NW_RES_OK ? kAssocOk : result == NW_RES_BAD_KEY ? kAssocBadKey : result == NW_RES_TIMEOUT ? kAssocTimeout : kAssocFailed;
  const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
  log(6, "wifi-net: join finished: module result %d", result);
  if (result == NW_RES_OK && ++gConnectionId == 0) gConnectionId = 1;
  post_link(result == NW_RES_OK);
  if (pending) post_association_result();
  if (result == NW_RES_OK) {
    bssid_changed_event bev{}; bev.reason = kBssidChangeLinkUpJoin;
    post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, &bev, sizeof bev);
    nw_wifi_status st; nw_wifi_status_get(&st);
    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = st.signal_dbm > -95 ? st.signal_dbm + 95 : 0;
    post_event(kEvLinkChanged, &ev, sizeof ev);
  }
}
void on_link_lost(int reason) {
  log(6, "wifi-net: link lost: reason %d", reason);
  gAssocResult = kAssocFailed;
  post_link_down(true, reason);
}
void on_link_update(const nw_wifi_status *status) {
  if (!gPower || gLinkSuppressed || status->state != NW_STA_UP || status->signal_dbm >= 0) return;
  link_event event{}; event.rssi = status->signal_dbm;
  event.noise = static_cast<uint16_t>(-95); event.snr = status->signal_dbm > -95 ? status->signal_dbm + 95 : 0;
  post_event(kEvLinkChanged, &event, sizeof event);
}
// What the address configuration exchanges, as it crosses the interface: DHCP messages (type, transaction, offered address) and ARP, the first
// ones of each direction, and per-kind counts for the traffic line.
struct Kinds { uint32_t arp, ip4, dhcp, ip6, other; } gKindsIn, gKindsOut;
void note_frame(const uint8_t *e, size_t n, bool out) {
  Kinds &k = out ? gKindsOut : gKindsIn; const unsigned type = n >= 14 ? (e[12] << 8 | e[13]) : 0; const char *dir = out ? "out" : "in";
  if (type == 0x0806) {
    k.arp++; static unsigned shown[2];
    if (n >= 42 && shown[out]++ < 12) log(6, "wifi-net: arp %s op %u %u.%u.%u.%u asks %u.%u.%u.%u", dir, e[21], e[28], e[29], e[30], e[31], e[38], e[39], e[40], e[41]);
    return; }
  if (type == 0x86dd) { k.ip6++; return; }
  if (type != 0x0800 || n < 34) { k.other++; return; }
  k.ip4++; const uint8_t *ip = e + 14; const unsigned ihl = (ip[0] & 15) * 4;
  if (ip[9] != 17 || n < 14 + ihl + 8) return;
  const uint8_t *udp = ip + ihl; const unsigned sp = udp[0] << 8 | udp[1], dp = udp[2] << 8 | udp[3];
  if (!((sp == 67 || sp == 68) && (dp == 67 || dp == 68))) return;
  k.dhcp++; const uint8_t *b = udp + 8; const size_t bl = n - (b - e); unsigned msg = 0;
  for (size_t o = 240; bl >= 240 && o + 2 <= bl && b[o] != 255; o += b[o] ? 2 + b[o + 1] : 1) if (b[o] == 53 && o + 2 < bl) { msg = b[o + 2]; break; }
  static unsigned shown[2]; if (shown[out]++ < 24 && bl >= 240)
    log(6, "wifi-net: dhcp %s type %u xid %02x%02x%02x%02x flags %02x%02x to %02x:%02x:%02x:%02x:%02x:%02x yiaddr %u.%u.%u.%u", dir, msg, b[4], b[5], b[6], b[7], b[10], b[11],
        e[0], e[1], e[2], e[3], e[4], e[5], b[16], b[17], b[18], b[19]);
  // An offer or acknowledgement: the network settings the server hands out (mask, router, name servers, lease), to tell a server that
  // gives no IPv4 name server from a client that drops one.
  if (out || (msg != 2 && msg != 5)) return;
  char opts[124]; int at = 0;   // fits the 160-byte log line
  for (size_t o = 240; o + 2 <= bl && b[o] != 255 && at >= 0 && at < static_cast<int>(sizeof opts) - 24; o += b[o] ? 2 + b[o + 1] : 1) {
    if (!b[o]) continue;
    const unsigned code = b[o], len = b[o + 1]; const uint8_t *v = b + o + 2;
    if (o + 2 + len > bl) break;
    if ((code == 1 || code == 3 || code == 6 || code == 54) && len >= 4)
      for (unsigned i = 0; i + 4 <= len && at < static_cast<int>(sizeof opts) - 24; i += 4)
        at += snprintf(opts + at, sizeof opts - at, " %u=%u.%u.%u.%u", code, v[i], v[i + 1], v[i + 2], v[i + 3]);
    else if (code == 51 && len == 4) at += snprintf(opts + at, sizeof opts - at, " 51=%u", v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3]);
    else at += snprintf(opts + at, sizeof opts - at, " %u", code);
  }
  log(6, "wifi-net: dhcp %s type %u options%s", dir, msg, opts);
}
void release_rx_spares() {
  while (gRxSpare) {
    mbuf_t packet = gRxSpare; gRxSpare = mbuf_nextpkt(packet);
    mbuf_setnextpkt(packet, nullptr); mbuf_freem(packet);
  }
}
void flush_rx() {
  // A NAPI batch owns at most 16 spare 2 KiB packets; none survives its flush.
  release_rx_spares();
  if (!gRxHead) return;
  mbuf_t packets = gRxHead; const uint32_t count = gRxPendingPackets, bytes = gRxPendingBytes;
  gRxHead = gRxTail = nullptr; gRxPendingPackets = gRxPendingBytes = 0;
  struct ifnet_stat_increment_param inc{}; inc.packets_in = count; inc.bytes_in = bytes;
  ifnet_t ifp = current_ifnet();
  if (!ifp) { mbuf_freem_list(packets); return; }
  const errno_t error = ifnet_input(ifp, packets, &inc);
  gRxBatches++; if (count > gRxLargestBatch) gRxLargestBatch = count;
  if (error) { gRxErrors += count; gRxLastError = error; } else gRxFrames += count;
}
mbuf_t allocate_rx(size_t length) {
  if (length <= 2048) {
    if (!gRxSpare) {
      unsigned chunks = 1;
      if (!mbuf_allocpacket_list(16, MBUF_DONTWAIT, 2048, &chunks, &gRxSpare)) gRxBulkAllocations++;
    }
    if (gRxSpare) {
      mbuf_t packet = gRxSpare; gRxSpare = mbuf_nextpkt(packet);
      mbuf_setnextpkt(packet, nullptr); return packet;
    }
  }
  mbuf_t packet = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length, nullptr, &packet)) return nullptr;
  return packet;
}
void note_packet(void *context, size_t length, nw_packet_reader reader, bool out) {
  uint8_t header[64]; const size_t peek = length < sizeof(header) ? length : sizeof(header);
  if (reader(context, 0, header, peek)) return;
  bool dhcp = false;
  if (peek >= 42 && header[12] == 8 && header[13] == 0 && header[23] == 17) {
    const unsigned offset = 14 + (header[14] & 15) * 4;
    if (offset + 4 <= peek) {
      const unsigned source = header[offset] << 8 | header[offset + 1], destination = header[offset + 2] << 8 | header[offset + 3];
      dhcp = (source == 67 || source == 68) && (destination == 67 || destination == 68);
    }
  }
  if (dhcp && length <= 2000) {
    uint8_t frame[2000]; if (!reader(context, 0, frame, length)) note_frame(frame, length, out);
  } else note_frame(header, peek, out);
}
void on_rx_packet(void *context, size_t length, nw_packet_reader reader) {
  ifnet_t ifp = current_ifnet();
  if (!ifp || length < 14) return;
  note_packet(context, length, reader, false);
  // Two bytes ahead of the Ethernet header put the IP header on a 4-byte boundary. The packet may come back as a chain (a frame larger
  // than one cluster, or no large cluster free): each buffer gets only what fits in it. Setting the whole length on the first one (as
  // before) let the stack read past that buffer's end (i469: a data abort in m_copydata reading across a page).
  enum : size_t { Align = 2 };
  mbuf_t m = allocate_rx(length + Align);
  if (!m && gRxHead) {
    // Hand already received packets to the input thread before retrying once.
    flush_rx(); gRxAllocRetries++; m = allocate_rx(length + Align);
  }
  if (!m) { gRxNoBuffer++; return; }
  if (length > gRxLongest) gRxLongest = static_cast<uint32_t>(length);
  if (mbuf_next(m)) gRxChains++;
  size_t done = 0; bool first = true;
  for (mbuf_t n = m; n; n = mbuf_next(n)) {
    size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
    if (first) { if (room < Align + 14) break; mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + Align, 0); room -= Align; }
    const size_t take = length - done < room ? length - done : room;
    if (reader(context, done, mbuf_data(n), take)) { done = 0; break; }
    mbuf_setlen(n, take); done += take; first = false;
  }
  if (done != length) { gRxNoBuffer++; mbuf_freem(m); return; }
  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, ifp);
  // BPF registration alone does not deliver input. IPConfiguration's router
  // resolver reads ARP on BPF; tap the complete Ethernet frame before adj.
  bpf_tap_in(ifp, DLT_EN10MB, m, nullptr, 0);
  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload
  mbuf_setnextpkt(m, nullptr);
  if (gRxTail) mbuf_setnextpkt(gRxTail, m); else gRxHead = m;
  gRxTail = m; gRxPendingPackets++; gRxPendingBytes += static_cast<uint32_t>(length);
  if (gRxPendingPackets >= 64) flush_rx();
}
int flat_read(void *context, size_t offset, void *destination, size_t length) { memcpy(destination, static_cast<uint8_t *>(context) + offset, length); return 0; }
void on_rx(const uint8_t *eth, size_t length) { on_rx_packet(const_cast<uint8_t *>(eth), length, flat_read); }
const struct nw_wifi_events gEvents = { on_scan_done, on_connect_done, on_link_lost, on_rx, flush_rx, on_rx_packet, on_link_update, nullptr };

// ---- the interface ----
int mbuf_read(void *context, size_t offset, void *destination, size_t length) { return mbuf_copydata(static_cast<mbuf_t>(context), offset, length, destination); }
void mbuf_release(void *context) { mbuf_freem(static_cast<mbuf_t>(context)); }
errno_t if_output(ifnet_t ifp, mbuf_t m) {
  if (!ifp) ifp = current_ifnet();
  size_t length = mbuf_pkthdr_len(m);
  if (length >= 14 && length <= 2000) {
    note_packet(m, length, mbuf_read, true);
    if (ifp) bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
    if (nw_wifi_tx_packet(m, length, mbuf_read, mbuf_release)) log(6, "wifi-net: a frame was dropped (queue full)");
    else {if (ifp) ifnet_stat_increment_out(ifp, 1, static_cast<uint32_t>(length), 0); sheng_wifi_wake(); return 0;}
  }
  mbuf_freem(m);
  return 0;
}
void if_event_stub(ifnet_t, const struct kev_msg *) {}

// ---- Apple80211 ----
void fill_channel(channel &c, uint32_t mhz) {
  c.version = 1;
  if (mhz >= 4900) { c.channel = (mhz - 5000) / 5; c.flags = 0x2 | 0x10; } else { c.channel = mhz == 2484 ? 14 : (mhz - 2407) / 5; c.flags = 0x2 | 0x8; }
}
void fill_result(scan_result &r, const nw_bss_info &b, uint32_t requestBytes) {
  memset(&r, 0, sizeof r); r.version = 1; fill_channel(r.ch, b.freq_mhz); r.noise_known = 1; r.noise = -95; r.rssi = b.signal_dbm; r.snr = b.signal_dbm + 95;
  r.beacon_interval = b.beacon_int; r.capability = b.caps; memcpy(r.bssid, b.bssid, 6); r.ssid_length = b.ssid_len; memcpy(r.ssid, b.ssid, 32);
  uint64_t now = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &now);
  sheng_wifi_scan_result_stamp(&r, b.ie, b.ie_len, b.age_ms, now, requestBytes);
  r.rate_count = 0;
}
int copy_out(const apple80211req &rq, const void *src, size_t size, bool kernelBuf = false) {
  if (rq.req_len == 0 || !rq.req_data) return EINVAL;
  const size_t n = rq.req_len < size ? rq.req_len : size;
  if (kernelBuf) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
  return copyout(src, rq.req_data, n);
}
// A get that gives no buffer takes a single value in req_val; one with a buffer gets {version, value}.
int answer_value(apple80211req &rq, uint32_t value, bool kernelBuf = false) {
  if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(value); return 0; }
  const uint32_t w[2] = { 1, value };
  const size_t n = rq.req_len < sizeof w ? rq.req_len : sizeof w;
  if (kernelBuf) { memcpy(reinterpret_cast<void *>(rq.req_data), w, n); return 0; }
  return copyout(w, rq.req_data, n);
}
// The raw bytes, their length in req_len.
int answer_bytes(apple80211req &rq, const void *src, uint32_t size, bool kernelBuf = false) {
  if (!rq.req_data) return EINVAL;
  const uint32_t n = rq.req_len < size ? rq.req_len : size; rq.req_len = size;
  if (kernelBuf) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
  return copyout(src, rq.req_data, n);
}
int copy_in(const apple80211req &rq, void *dst, size_t size, bool kernelBuf = false) {
  if (!rq.req_data) return EINVAL;
  memset(dst, 0, size);
  const size_t n = rq.req_len < size ? rq.req_len : size;
  if (kernelBuf) { memcpy(dst, reinterpret_cast<const void *>(rq.req_data), n); return 0; }
  return copyin(rq.req_data, dst, n);
}
int copy_association(const apple80211req &rq, assoc_parameters &out, bool kernelBuf = false) {
  // Select only an observed wire layout, never infer it from credential contents.
  if (rq.req_len != sizeof(assoc_request) && rq.req_len != sizeof(assoc_request27)) {
    log(4, "wifi-net: unsupported association layout: %u bytes", rq.req_len);
    return EINVAL;
  }
  union { assoc_request legacy; assoc_request27 current; } wire;
  int error = copy_in(rq, &wire, sizeof wire, kernelBuf);
  if (!error) {
    if (rq.req_len == sizeof(assoc_request27)) {
      if (wire.current.version != 1) error = EINVAL;
      else { out = wire.current.network; log(6, "wifi-net: join auth lower %x upper %x", wire.current.auth_lower, wire.current.auth_upper); }
    } else {
      if (wire.legacy.version != 1) error = EINVAL;
      else { out = wire.legacy.network; log(6, "wifi-net: join auth lower %x upper %x", wire.legacy.auth_lower, wire.legacy.auth_upper); }
    }
  }
  memset(&wire, 0, sizeof wire);
  return error;
}
unsigned gResultsShown;
// The regulatory country as the access points announce it (802.11d: the Country element, id 7, of the strongest network that has one), else "XX".
void country(char cc[3]) {
  cc[0] = 'X'; cc[1] = 'X'; cc[2] = 0; int best = -200; nw_bss_info b;
  for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
    if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best) continue;
    for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1])
      if (b.ie[o] == 7 && b.ie[o + 1] >= 2 && b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' && b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
        cc[0] = static_cast<char>(b.ie[o + 2]); cc[1] = static_cast<char>(b.ie[o + 3]); best = b.signal_dbm; break; }
  }
}
int map_state(unsigned s) { switch (s) { case NW_STA_SCANNING: return 1; case NW_STA_AUTH: return 2; case NW_STA_ASSOC: case NW_STA_KEYS: return 3; case NW_STA_UP: return 4; default: return 0; } }

int wait_teardown() {
  sheng_wifi_wake();
  // Ioctls run on the requesting process, independently of the station worker.
  // Wake the worker and wait for any pending DISCONNECT/teardown to drain before JOIN.
  for (unsigned waited = 0; waited < 2000; waited += 10) {
    nw_wifi_status current; nw_wifi_status_get(&current);
    if (current.state < NW_STA_AUTH && !nw_wifi_teardown_pending()) { gLinkSuppressed = false; return 0; }
    sheng_wifi_wake();
    IOSleep(10);
  }
  log(4, "wifi-net: teardown did not drain within 2000 ms");
  return ETIMEDOUT;
}
int request_scan(const nw_wifi_status &st, const uint8_t *ssid, unsigned length,
                 const uint32_t *mhz, uint32_t frequencies, bool refresh_cache) {
  if (!gPower) return ENETDOWN;
  if (gLinkSuppressed) {
    nw_wifi_status current; nw_wifi_status_get(&current);
    if (current.state >= NW_STA_AUTH || nw_wifi_teardown_pending()) return EBUSY; // preserve pending teardown
    gLinkSuppressed = false;
  }
  const uint64_t now = continuous_ms();
  if (st.state != NW_STA_UP) gLinkUpMs = 0; else if (!gLinkUpMs) gLinkUpMs = now;
  const sheng_wifi_link link = st.state == NW_STA_UP ? ShengWifiLinkUp :
                               (__atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE) || st.state >= NW_STA_AUTH) ? ShengWifiLinkJoining : ShengWifiLinkNone;
  if (refresh_cache && mach_absolute_time() < __atomic_load_n(&gCacheRefreshAfter, __ATOMIC_ACQUIRE)) return 0;
  if (!sheng_wifi_scan_on_air(&gAir, link, now - gLinkUpMs, nw_wifi_bss_count() > 0, mhz, frequencies, now)) {
    if (refresh_cache) return 0;
    if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
    gScanning = 1; gScanCursor = 0; gResultsShown = 24;
    uint64_t at; clock_interval_to_deadline(200, kMillisecondScale, &at);
    thread_call_enter_delayed(gCachedScan, at);
    return 0;
  }
  const bool merged = __atomic_exchange_n(&gScanning, 1u, __ATOMIC_ACQ_REL) != 0;
  gScanCursor = 0; gResultsShown = link == ShengWifiLinkNone ? 0 : 24;
  int result = nw_wifi_scan_frequencies(length ? ssid : nullptr, length, frequencies ? mhz : nullptr, frequencies);
  if (result) { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); return result == -EBUSY ? EBUSY : ENETDOWN; }
  if (!merged) sheng_wifi_air_mark(&gAir, mhz, frequencies, now);
  uint64_t after; clock_interval_to_deadline(15000, kMillisecondScale, &after);
  __atomic_store_n(&gCacheRefreshAfter, after, __ATOMIC_RELEASE);
  log(6, "wifi-net: scan queued source %s freqs %u state %u", refresh_cache ? "beacon-cache" : "scan-request", frequencies, st.state);
  sheng_wifi_wake();
  return 0;
}

int apple80211(bool set, apple80211req &rq, bool kernelBuf = false) {
  nw_wifi_status st; visible_status(st);
  const int type = rq.req_type;
  // (not on the stack: the largest answer is 4824 bytes)
  union Out { uint8_t raw[5120]; channels_list chans; scan_result res; };
  Out *outp = static_cast<Out *>(IOMallocData(sizeof(Out)));
  if (!outp) return ENOMEM;
  memset(outp, 0, sizeof(Out));
  struct Free { Out *p; ~Free() { IOFreeData(p, sizeof(Out)); } } freeOut{outp};
  Out &out = *outp;
  uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);
  if (set) {
    switch (type) {
    case kPower: { uint32_t in[6]; if (copy_in(rq, in, sizeof in, kernelBuf)) return EFAULT; gUserJoin = true; gPower = in[2] != 0; log(6, "wifi-net: power set %u", in[2]); if (!gPower) disconnect_user(); nw_wifi_power(gPower); sheng_wifi_wake(); post_event(kEvPowerChanged, nullptr, 0); return 0; }
    case kScanReq: case kScanReqMultiple: {
      uint32_t ssidLength = 0, scanType = 0, frequencies = 0, mhz[SHENG_WIFI_SCAN_FREQUENCIES];
      const uint8_t *ssid = nullptr;
      static_assert(0x900 >= SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY &&
                    0x900 + sizeof(sheng_wifi_scan_multiple) <= sizeof(Out), "parsed names fit behind the request");
      if (type == kScanReq) {
        const uint32_t copied = SHENG_WIFI_SCAN_ONE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        if (copy_in(rq, out.raw, copied, kernelBuf)) return EFAULT;
        memcpy(&ssidLength, out.raw + 16, 4); ssid = out.raw + 20;
        memcpy(&scanType, out.raw + 0x34, 4);
        frequencies = sheng_wifi_scan_frequencies(out.raw, rq.req_len < copied ? rq.req_len : copied,
                                                  SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT, SHENG_WIFI_SCAN_ONE_CHANNELS, mhz);
      } else {
        const uint32_t copied = SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        if (copy_in(rq, out.raw, copied, kernelBuf)) return EFAULT;
        sheng_wifi_scan_multiple *names = reinterpret_cast<sheng_wifi_scan_multiple *>(out.raw + 0x900);
        const uint32_t held = rq.req_len < copied ? rq.req_len : copied;
        if (sheng_wifi_scan_multiple_parse(out.raw, held, names)) return EINVAL;
        frequencies = sheng_wifi_scan_frequencies(out.raw, held,
                                                  SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, SHENG_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
        scanType = names->scan_type;
        sheng_wifi_scan_multiple_target(names, &ssid, &ssidLength);
      }
      if (scanType == SHENG_WIFI_SCAN_TYPE_CACHED && nw_wifi_bss_count() > 0) {
        gScanCursor = 0; gResultsShown = 24;
        return 0;
      }
      return request_scan(st, ssid, ssidLength <= 32 ? ssidLength : 0, mhz, frequencies, false); }
    case kAssociate: {
      assoc_parameters a{};
      struct Clear { assoc_parameters &p; ~Clear() { memset(&p, 0, sizeof p); } } clear{a};
      int error = copy_association(rq, a, kernelBuf); if (error) return error;
      if (!a.ssid_length || a.ssid_length > 32 || a.key_length > 64) return EINVAL;
      // The station accepts open networks, WPA passphrases and a 32-byte PMK.
      // Do not silently interpret an unknown cipher as a password or an open network.
      if (a.key_length && !((a.key_cipher == 6 && a.key_length == 32) ||
                            (a.key_cipher == 10 && a.key_length >= 8 && a.key_length <= 63))) return EINVAL;
      const bool hasBssid = (a.bssid[0] | a.bssid[1] | a.bssid[2] | a.bssid[3] | a.bssid[4] | a.bssid[5]) != 0;
      const bool hasKey = a.key_length != 0 && a.key_length <= 64;
      if (!gPower) return ENETDOWN;
      // Consult the physical snapshot too: a just-requested disconnect may not
      // have drained yet, even though getters already report the link as down.
      nw_wifi_status current; nw_wifi_status_get(&current);
      if (current.state >= NW_STA_AUTH) {
        // A matching name does not authenticate the supplied credential.
        // Each explicit request must obtain its own authorization result.
        log(6, "wifi-net: switching network: draining state %u", current.state);
        int error = drain_disconnect(); if (error) return error;
        if (!gPower) return ENETDOWN;
      } else if (nw_wifi_teardown_pending()) {
        log(6, "wifi-net: waiting for pending teardown before join");
        int error = wait_teardown(); if (error) return error;
        if (!gPower) return ENETDOWN;
      }
      char pass[65]; memset(pass, 0, sizeof pass); if (hasKey) memcpy(pass, a.key, a.key_length);
      // cipher 6: the daemon already derived the pairwise master key (32 bytes); the module takes it as 64 hex digits
      unsigned keyLength = a.key_length;
      if (hasKey && a.key_cipher == 6 && a.key_length == 32) { static const char hex[] = "0123456789abcdef"; for (int i = 0; i < 32; i++) { pass[2 * i] = hex[a.key[i] >> 4]; pass[2 * i + 1] = hex[a.key[i] & 15]; } keyLength = 64; }
      gAssocResult = kAssocPending; gAssocModern = rq.req_len == sizeof(assoc_request27);
      gUserJoin = true; gLinkSuppressed = false;
      __atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);
      log(6, "wifi-net: join: layout %u, ssid length %u, bssid given %d, key length %u cipher %u", rq.req_len, a.ssid_length, hasBssid, a.key_length, a.key_cipher);
      gKeyed = hasKey; int r = nw_wifi_connect(a.ssid, a.ssid_length, hasBssid ? a.bssid : nullptr, hasKey ? pass : nullptr, hasKey ? keyLength : 0);
      if (!r) sheng_wifi_wake();
      else { gAssocResult = kAssocFailed; __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE); }
      memset(pass, 0, sizeof pass); memset(&a, 0, sizeof a);
      return r ? EINVAL : 0; }
    case kDisassociate: case kDeauth: log(6, "wifi-net: leave"); disconnect_user(); return 0;
    case kScanCacheClear: case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: case kAbortScan: case kVirtualIfState: return 0;
    case kProtocolCleanupComplete: {
      uint32_t id = 0;
      if (rq.req_len >= sizeof id && rq.req_data) {
        if (copy_in(rq, &id, sizeof id, kernelBuf)) return EFAULT;
      } else id = static_cast<uint32_t>(rq.req_val);
      gLastCleanedConnectionId = id;
      return 0; }
    default: return EOPNOTSUPP;
    }
  }
  switch (type) {
  case kPower: w[0] = 1; w[1] = 1; w[2] = gPower && st.state != NW_STA_OFF ? 1 : 0; return copy_out(rq, w, 24, kernelBuf);
  case kState: return answer_value(rq, static_cast<uint32_t>(gPower ? map_state(st.state) : 0), kernelBuf);
  case kOpMode: return answer_value(rq, 1, kernelBuf);   // station
  case kAuthType: w[0] = 1; w[1] = 1; w[2] = gKeyed ? 0x10 : 0; w[3] = 0; return copy_out(rq, w, 16, kernelBuf);   // {version, lower: open system, upper: WPA2 personal, extension}
  case kPowerSave: return answer_value(rq, 0, kernelBuf);
  case kCardCaps: {   // a bitmap, bit n in byte n / 8: AES, AES-CCM, power management, short slot and preamble, WPA2, WME, short guard interval at 20 MHz, named scan (22), scan-done event (46)
    static const uint8_t has[] = { 2, 3, 6, 9, 10, 14, 17, 19, SHENG_WIFI_CAP_NAMED_SCAN, SHENG_WIFI_CAP_SCAN_DONE_EVENT };
    for (uint8_t b : has) out.raw[b / 8] |= static_cast<uint8_t>(1u << (b % 8));
    return answer_bytes(rq, out.raw, SHENG_WIFI_CAPS_BYTES, kernelBuf); }
  case kPhyMode: w[0] = 1; w[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40; w[2] = st.state == NW_STA_UP ? 0x8 : 0; return copy_out(rq, w, 12, kernelBuf);
  case kSsid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.ssid, st.ssid_len, kernelBuf);
  case kBssid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.bssid, 6, kernelBuf);
  case kChannel: if (st.state < NW_STA_AUTH) return ENOENT; w[0] = 1; fill_channel(*reinterpret_cast<channel *>(out.raw + 4), st.freq_mhz); return copy_out(rq, w, 16, kernelBuf);
  // 24A446 uses these signed dBm limits for auto-join. If absent, wifid
  // retains its legacy positive threshold (7), rejecting every dBm result.
  case kRssiBounds: {
    if (rq.req_len < 16) return EINVAL;
    const int32_t bounds[4] = { 1, -127, 0, -80 };
    return copy_out(rq, bounds, sizeof bounds, kernelBuf); }
  case kRssi: case kNoise: {   // {version, radios, unit (0: dBm), per chain[4], aggregate, extension per chain[4], its aggregate}
    if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
    const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
    w[0] = 1; w[1] = 1; w[2] = 0; for (int i = 3; i < 13; i++) w[i] = v; return copy_out(rq, w, 13 * 4, kernelBuf); }
  case kRate: return answer_value(rq, st.state == NW_STA_UP ? st.tx_rate_100kbps / 10 : 0, kernelBuf);
  case kMcs: return answer_value(rq, st.state == NW_STA_UP ? st.mcs : 0, kernelBuf);
  case kTxPower: return answer_value(rq, 15, kernelBuf);
  case kDriverVersion: case kHardwareVersion: { const char *v = type == kDriverVersion ? "nativewifi 1" : "WCN6750"; strlcpy(reinterpret_cast<char *>(out.raw), v, 256); return copy_out(rq, out.raw, 256, kernelBuf); }
  case kCountryCode: { char cc[3]; country(cc); return answer_bytes(rq, cc, 3, kernelBuf); }   // the two letters and a NUL (the daemon asks with a 3-byte buffer)
  case kAssociateResult: return answer_value(rq, static_cast<uint32_t>(gAssocResult), kernelBuf);
  case kChannelsInfo: {
    const uint32_t hdr[4] = { 1, 0, 0, 0 };
    return copy_out(rq, hdr, sizeof hdr, kernelBuf); }
  case kDeviceTypeInDhcpAllow: {
    if (rq.req_len == 0 || !rq.req_data) { rq.req_val = 0; return 0; }
    const uint32_t allow = 0;
    return copy_out(rq, &allow, sizeof allow, kernelBuf); }
  case kConnectionId: {
    const uint32_t id = st.state == NW_STA_UP ? gConnectionId : 0;
    if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(id); return 0; }
    return copy_out(rq, &id, sizeof id, kernelBuf); }
  case kSupportedChannels: case kHwSupportedChannels: {
    out.chans.version = 1; unsigned n = 0;
    static const uint16_t known[] = { 2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825 };
    for (uint16_t f : known) { fill_channel(*reinterpret_cast<channel *>(&out.chans.list[n]), f); out.chans.list[n].flags |= 0x80; n++; }
    out.chans.count = n; return copy_out(rq, &out.chans, sizeof out.chans, kernelBuf); }
  case kScanResult: case kBeaconScanCache: {
    const bool beacon = type == kBeaconScanCache;
    if (beacon && (rq.req_len != kBeaconResultSize || !rq.req_data)) return EINVAL;
    if (!gPower) return ENETDOWN;
    unsigned &cursor = beacon ? gBeaconScanCursor : gScanCursor;
    // Settings may query only the beacon cache on later visits. Serve the
    // current snapshot and queue at most one background refresh per 15 s.
    if (beacon && !cursor) request_scan(st, nullptr, 0, nullptr, 0, true);
    nw_bss_info b; const unsigned count = nw_wifi_bss_count();
    while (cursor < count) {
      if (nw_wifi_bss_get(static_cast<int>(cursor++), &b)) break;
      if (sheng_wifi_held_stale(b.age_ms)) continue;
      fill_result(out.res, b, rq.req_len);
      if (!beacon && gResultsShown < 24) {
        ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm", cursor, b.freq_mhz, b.signal_dbm);
      }
      return copy_out(rq, &out.res, sizeof out.res, kernelBuf);
    }
    cursor = 0;
    return EIO; } // end of this result walk
  case kCurrentNetwork: {
    if (st.state < NW_STA_ASSOC) return ENOENT;
    nw_bss_info b; const int count = nw_wifi_bss_count();
    for (int i = 0; i < count; i++) if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) {
      fill_result(out.res, b, rq.req_len); out.res.rssi = st.signal_dbm;
      out.res.snr = st.signal_dbm > -95 && st.signal_dbm < 0 ? st.signal_dbm + 95 : 0;
      return copy_out(rq, &out.res, sizeof out.res, kernelBuf);
    }
    return ENOENT; }
  default: return EOPNOTSUPP;
  }
}

errno_t if_ioctl(ifnet_t, unsigned long cmd, void *data) {
  switch (cmd) {
  case SIOCGA80211: case SIOCSA80211: {
    apple80211req *rq = static_cast<apple80211req *>(data);
    const uint32_t len = rq->req_len; const int32_t val = rq->req_val;
    int e = apple80211(cmd == SIOCSA80211, *rq);
    // every request with its answer, for the first few hundred; then a type's first one only
    static unsigned shown; const int type = rq->req_type; const bool first = type >= 0 && type < 256 && !(gLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 256) gLogged[type / 32] |= 1u << (type % 32);
    const bool joinState = type == kAssociate || type == kAssociateResult || type == kAuthType || type == kState || type == kDisassociate;
    if (joinState) {
      nw_wifi_status current; visible_status(current);
      log(6, "wifi-net: state op %d %c ret %d sta %u pending %u res %d rssi %d", type,
          cmd == SIOCSA80211 ? 'S' : 'G', e, current.state,
          __atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE), gAssocResult, current.signal_dbm);
    }
    if (shown < 300 || first || joinState) { ++shown; log(6, "wifi-net: request %u: type %d %s len %u val %d -> %d (len %u val %d)", shown, type, cmd == SIOCSA80211 ? "set" : "get", len, val, e, rq->req_len, rq->req_val); }
    return e;
  }
  case SIOCGIFMEDIA: {
    struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
    nw_wifi_status st; visible_status(st);
    // the framework lists wireless interfaces by this media type
    m->ifm_current = IFM_IEEE80211 | IFM_AUTO; m->ifm_mask = 0; m->ifm_status = IFM_AVALID | (st.state == NW_STA_UP ? IFM_ACTIVE : 0);
    m->ifm_active = IFM_IEEE80211 | IFM_AUTO; m->ifm_count = 1;
    return 0;
  }
  case SIOCSIFFLAGS: case SIOCSIFMTU: case SIOCADDMULTI: case SIOCDELMULTI: case SIOCSIFADDR: case SIOCSIFMEDIA: return 0;
  default: { static unsigned said; if (said++ < 16) log(6, "wifi-net: interface request %lx not handled", cmd); return EOPNOTSUPP; }
  }
}

// ---- registry entries (see the top of the file in the build: the classes are registered late) ----
}  // namespace

class IO80211Controller : public IOService { OSDeclareDefaultStructors(IO80211Controller); };
OSDefineMetaClassAndStructors(IO80211Controller, IOService);
class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface); };
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);
// The system's network configuration and wireless daemon tell a wireless interface by its class name.
class IO80211Interface : public IONetworkInterface {
  OSDeclareDefaultStructors(IO80211Interface);
 public:
  IOReturn newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE {
    static unsigned said; if (said++ < 4) log(6, "wifi-net: a user client of type %u was asked for: none offered (ioctl path)", static_cast<unsigned>(type));
    return kIOReturnUnsupported;
  }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

// The network configuration's interface namer waits for a service of this class, opens it and only then publishes that IOKit is quiet;
// everything that lists interfaces (the wireless daemon among them) waits for that. Interfaces here are named when they are made, so the
// commands it sends (as properties of its connection) are only logged.
class IONetworkStackUserClient : public IOUserClient {
  OSDeclareDefaultStructors(IONetworkStackUserClient);
 public:
  IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE {
    static unsigned said;
    if (said++ < 16) {
      char text[200] = "?";
      if (OSSerialize *s = OSSerialize::withCapacity(512)) { if (properties && properties->serialize(s)) strlcpy(text, s->text(), sizeof text); s->release(); }
      log(6, "wifi-net: network stack command %s", text);
    }
    return kIOReturnSuccess;
  }
  IOReturn clientClose() APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);
class IONetworkStack : public IOService {
  OSDeclareDefaultStructors(IONetworkStack);
 public:
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
    IONetworkStackUserClient *client = OSTypeAlloc(IONetworkStackUserClient);
    if (!client || !client->initWithTask(task, security, type)) { OSSafeReleaseNULL(client); return kIOReturnNoMemory; }
    if (!client->attach(this)) { client->release(); return kIOReturnError; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
    log(6, "wifi-net: the network stack was opened (type %u)", static_cast<unsigned>(type));
    *handler = client; return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

namespace {

IOService *publish(IOService *service, IOService *provider, const char *name) {
  if (!service || !service->attach(provider)) { OSSafeReleaseNULL(service); return nullptr; }
  service->setName(name);
  if (!service->start(provider)) { service->detach(provider); service->release(); return nullptr; }
  service->registerService();
  return service;
}
void publish_registry(const char *ifname) {
  IOService *platform = IOService::getPlatform();
  if (IONetworkStack *stack = OSTypeAlloc(IONetworkStack)) {
    if (!stack->init() || !publish(stack, platform, "IONetworkStack")) log(3, "wifi-net: the network stack service did not start"); else stack->release(); }
  IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
  IO80211Interface *wlan = OSTypeAlloc(IO80211Interface);
  if (!platform || !controller || !wlan || !controller->init() || !wlan->init()) { OSSafeReleaseNULL(controller); OSSafeReleaseNULL(wlan); log(3, "wifi-net: registry objects not made"); return; }
  if (OSData *mac = OSData::withBytes(gMac, 6)) { controller->setProperty("IOMACAddress", mac); mac->release(); }
  controller->setProperty("IOBuiltin", true);
  controller = static_cast<IO80211Controller *>(publish(controller, platform, "ShengWLANController"));
  if (!controller) { wlan->release(); log(3, "wifi-net: the controller did not start"); return; }
  wlan->setProperty("IOInterfaceName", ifname); wlan->setProperty("BSD Name", ifname); wlan->setProperty("IOInterfaceNamePrefix", "en");
  if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) { wlan->setProperty("IOInterfaceType", n); n->release(); }
  if (OSNumber *n = OSNumber::withNumber(0ULL, 32)) { wlan->setProperty("IOInterfaceUnit", n); n->release(); }
  wlan->setProperty("IOBuiltin", true); wlan->setProperty("IOPrimaryInterface", true); wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
  if (!publish(wlan, controller, "ShengWLAN")) log(3, "wifi-net: the interface service did not start"); else wlan->release();
  controller->release();
}

// en0's IPv4 addresses and packet counts, for the log.
// Callbacks passed to ShengEthernet (macOS 27.3): TX frames, userspace ioctl, and ShengWifiUserClient kernel-buffer requests.
int wifi_eth_output(mbuf_t m) { return if_output(current_ifnet(), m); }
int wifi_eth_request(unsigned long cmd, void *data) { return if_ioctl(current_ifnet(), cmd, data); }
int wifi_eth_kernel_request(unsigned long cmd, void *req, void *kdata, uint32_t klen) {
  if (!req || (cmd != SIOCGA80211 && cmd != SIOCSA80211)) return EINVAL;
  apple80211req rq{};
  memcpy(&rq, req, sizeof rq);
  const uint32_t origLen = klen;
  const int32_t origVal = rq.req_val;
  rq.req_len = klen;
  rq.req_data = reinterpret_cast<user_addr_t>(kdata);
  const bool set = cmd == SIOCSA80211;
  int e = apple80211(set, rq, true);
  memcpy(static_cast<uint8_t *>(req) + 20, &rq.req_val, 4);
  memcpy(static_cast<uint8_t *>(req) + 24, &rq.req_len, 4);
  static unsigned shown; const int type = rq.req_type;
  const bool first = type >= 0 && type < 256 && !(gLogged[type / 32] & (1u << (type % 32)));
  if (type >= 0 && type < 256) gLogged[type / 32] |= 1u << (type % 32);
  const bool joinState = type == kAssociate || type == kAssociateResult || type == kAuthType || type == kState || type == kDisassociate;
  bool repeat = false;
  if (joinState) {
    nw_wifi_status current; visible_status(current);
    const unsigned pending = __atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE);
    static uint64_t lastSig, lastMs; static unsigned same;
    const uint64_t sig = (uint64_t)(uint8_t)type | (uint64_t)set << 8 | (uint64_t)(uint8_t)e << 9 |
                         (uint64_t)(uint8_t)current.state << 17 | (uint64_t)(pending & 0xff) << 25 |
                         (uint64_t)(uint8_t)gAssocResult << 33 | (uint64_t)(uint32_t)rq.req_val << 41;
    const uint64_t now = continuous_ms();
    if (sig == lastSig && now - lastMs < 2000) { ++same; repeat = true; }
    else { lastSig = sig; lastMs = now; same = 0; }
  }
  if (!repeat && (shown < 300 || first || joinState)) {
    ++shown;
    log(6, "wifi-net: uc-req %u: type %d %s len %u val %d -> %d (len %u val %d)", shown, type, set ? "set" : "get", origLen, origVal, e, rq.req_len, rq.req_val);
  }
  return e;
}

void log_traffic() {
  ifnet_t ifp = current_ifnet();
  if (!ifp) return;
  char text[64] = "none"; ifaddr_t *list = nullptr;
  if (!ifnet_get_address_list_family(ifp, &list, AF_INET) && list) {
    if (list[0]) { struct sockaddr_in a; memset(&a, 0, sizeof a);
      if (!ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&a), sizeof a)) { const uint8_t *b = reinterpret_cast<const uint8_t *>(&a.sin_addr); snprintf(text, sizeof text, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); } }
    ifnet_free_address_list(list); }
  struct ifnet_stats_param stats; memset(&stats, 0, sizeof stats); ifnet_stat(ifp, &stats);
  char tx[160]; nw_wifi_tx_reasons(tx, sizeof tx);
  log(6, "wifi-net: en0 address %s, packets in %llu out %llu; frames to the stack %u, refused %u (last %d)", text, static_cast<unsigned long long>(stats.packets_in),
      static_cast<unsigned long long>(stats.packets_out), gRxFrames, gRxErrors, gRxLastError);
  log(6, "wifi-net: tx %s", tx);
  log(6, "wifi-net: in arp %u ip4 %u dhcp %u ip6 %u other %u", gKindsIn.arp, gKindsIn.ip4, gKindsIn.dhcp, gKindsIn.ip6, gKindsIn.other);
  log(6, "wifi-net: out arp %u ip4 %u dhcp %u ip6 %u other %u", gKindsOut.arp, gKindsOut.ip4, gKindsOut.dhcp, gKindsOut.ip6, gKindsOut.other);
  log(6, "wifi-net: input stalls %u, kicks %u, cleared after a kick %u, longest %u s", gStall.count, gStall.kicks, gStall.cleared, gStall.longest);
  log(6, "wifi-net: rx no buffer %u, chained %u, longest frame %u", gRxNoBuffer, gRxChains, gRxLongest);
  log(6, "wifi-net: rx batches %u largest %u", gRxBatches, gRxLargestBatch);
  nw_buffer_stats buffers{}; nw_wifi_buffer_stats_get(&buffers);
  log(6, "wifi-net: buffers live %llu peak %llu dma-alloc %llu failed %llu",
      static_cast<unsigned long long>(buffers.live_dma), static_cast<unsigned long long>(buffers.peak_dma),
      static_cast<unsigned long long>(buffers.dma_allocations), static_cast<unsigned long long>(buffers.allocation_failures));
  log(6, "wifi-net: buffers clones %llu cow %llu expand %llu copied-bytes %llu",
      static_cast<unsigned long long>(buffers.clones), static_cast<unsigned long long>(buffers.cow),
      static_cast<unsigned long long>(buffers.expansions), static_cast<unsigned long long>(buffers.copied_bytes));
  log(6, "wifi-net: dma pool hits %llu misses %llu cached %llu bytes in %llu blocks",
      static_cast<unsigned long long>(buffers.pool_hits), static_cast<unsigned long long>(buffers.pool_misses),
      static_cast<unsigned long long>(buffers.pool_cached_bytes), static_cast<unsigned long long>(buffers.pool_cached_blocks));
  log(6, "wifi-net: rx bulk allocations %u pressure retries %u", gRxBulkAllocations, gRxAllocRetries);
}

// The interface's input thread made runnable and then never run while frames kept coming (i468: from 231 s on, a priority 81 thread with no
// stack, so the DHCP answers never reached the client and the lease was lost). Checked every second: on a stall where that thread is, and
// every processor asked to check its ASTs again, which is what a preemption signal that never arrived would have done.
void check_input() {
  ifnet_t ifp = current_ifnet();
  if (!ifp) return;
  static uint64_t lastIn; static uint32_t lastFrames; static unsigned stalled;
  struct ifnet_stats_param stats; memset(&stats, 0, sizeof stats); ifnet_stat(ifp, &stats);
  const bool moving = stats.packets_in != lastIn, offered = gRxFrames != lastFrames;
  lastIn = stats.packets_in; lastFrames = gRxFrames;
  if (moving) {
    if (stalled) { if (gStall.kicked) gStall.cleared++; log(6, "wifi-net: input moves again after %u s%s", stalled, gStall.kicked ? " and a kick" : ""); }
    stalled = 0; gStall.kicked = false; return;
  }
  if (!offered) return;   // nothing new handed over: an idle link, not a stall
  if (++stalled > gStall.longest) gStall.longest = stalled;
  if (stalled == 1) gStall.count++;
  if (stalled > 3) return;   // reported and kicked twice; the per-ten-seconds line keeps the counts
  char where[240];
  if (boot_kthread_report("dlil_input_en0", where, sizeof where)) log(6, "wifi-net: input thread not found");
  else for (size_t at = 0, n = strlen(where); at < n; at += 90) log(6, "wifi-net: input thread %u: %.90s", static_cast<unsigned>(at / 90), where + at);
  if (stalled < 2) return;   // one quiet second can be a slow thread
  char cpus[240]; const unsigned sent = boot_cpu_kick(cpus, sizeof cpus); gStall.kicks++; gStall.kicked = true;
  for (size_t at = 0, n = strlen(cpus); at < n; at += 90) log(6, "wifi-net: kick %u (%u sent) %u: %.90s", gStall.kicks, sent, static_cast<unsigned>(at / 90), cpus + at);
}

// IOKit's busy services: the network configuration waits for IOKit to be quiet before it names interfaces, and the wireless daemon waits
// for that. Logged each round until the registry is quiet once; leaves first (a busy service whose children are all quiet).
void log_busy() {
  static bool quietSeen; if (quietSeen) return;
  IOService *root = IOService::getServiceRoot(); if (!root) return;
  const UInt32 busy = root->getBusyState();
  if (!busy) { quietSeen = true; log(6, "wifi-net: IOKit is quiet"); return; }
  char line[110]; int at = snprintf(line, sizeof line, "wifi-net: IOKit busy %u:", static_cast<unsigned>(busy)); unsigned shown = 0;
  if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
    while (OSObject *o = it->getNextObject()) {
      IOService *svc = OSDynamicCast(IOService, o); if (!svc || !svc->getBusyState()) continue;
      bool busyChild = false;
      if (OSIterator *ch = svc->getChildIterator(gIOServicePlane)) { while (OSObject *c = ch->getNextObject()) { IOService *cs = OSDynamicCast(IOService, c); if (cs && cs->getBusyState()) { busyChild = true; break; } } ch->release(); }
      if (busyChild) continue;
      if (at < static_cast<int>(sizeof line) - 2) at += snprintf(line + at, sizeof line - at, " %s(%s)", svc->getName(), svc->getMetaClass()->getClassName());
      if (++shown >= 6) break;
    }
    it->release();
  }
  log(6, "%s", line);
}

// While joined, every 10 s: the address, the packet counts and the kinds of traffic (whoever made the join).
void trafficLog(void *, wait_result_t) {
  uint32_t diagnostics = 0; PE_parse_boot_argn("log-wifi", &diagnostics, sizeof diagnostics);
  for (unsigned second = 1;; ++second) {
    IOSleep(1000); nw_wifi_status st; nw_wifi_status_get(&st);
    if ((second == 1 || second == 3) && gPower) {
      // If WifiNet attached after airportd started, interfaceAdded initializes
      // node->isDriverAvailable=0; posting DRIVER_AVAILABLE(1) after airportd opens
      // its kern_event socket flips it to 1 (idempotent no-op if already 1).
      post_driver_available(true, "ready");
    }
    if (diagnostics && second % 10 == 0) {
      nw_control_stats control{}; nw_wifi_control_stats_get(&control);
      log(6, "wifi-net: control session %llu opened %llu closed %llu", static_cast<unsigned long long>(control.active_session),
          static_cast<unsigned long long>(control.connections), static_cast<unsigned long long>(control.disconnections));
      log(6, "wifi-net: control rx %u tx %u accepted %llu dispatched %llu last %u status %u", control.rx_items, control.tx_items,
          static_cast<unsigned long long>(control.accepted), static_cast<unsigned long long>(control.dispatched), control.last_operation, control.last_status);
      // Where queued replies go: enqueue outcomes and flush outcomes. A zero-TX
      // transport is explained by these counters without changing the path.
      log(6, "wifi-net: control enq ok %llu nobound %llu noclient %llu flush %llu sent %llu closed %llu noitem %llu notready %llu again %llu",
          static_cast<unsigned long long>(control.enqueue_ok), static_cast<unsigned long long>(control.enqueue_no_bound),
          static_cast<unsigned long long>(control.enqueue_no_client), static_cast<unsigned long long>(control.flush_calls),
          static_cast<unsigned long long>(control.flush_sent), static_cast<unsigned long long>(control.flush_closed),
          static_cast<unsigned long long>(control.flush_no_item), static_cast<unsigned long long>(control.flush_tx_not_ready),
          static_cast<unsigned long long>(control.flush_again));
    }
    if (st.state != NW_STA_UP) continue;
    check_input(); if (diagnostics && second % 10 == 0) log_traffic();
  }
}

// Unattended testing: when the firmware container holds a file named join.txt (the network name on the first line, the key on the second) the
// board joins that network by itself once a scan has found it, with the call the wireless daemon's join makes. Without the file nothing happens.
void autoJoin(void *, wait_result_t) {
  char ssid[33] = {}, psk[65] = {};
  const uint8_t *file = nullptr; size_t length = 0;
  if (sheng_wifi_file("join.txt", &file, &length) || !file || !length) { thread_terminate(current_thread()); return; }
  { size_t i = 0, o = 0; while (i < length && file[i] != '\n' && o < 32) ssid[o++] = static_cast<char>(file[i++]);
    while (i < length && file[i] != '\n') ++i; ++i; o = 0;
    while (i < length && file[i] != '\n' && o < 64) psk[o++] = static_cast<char>(file[i++]); }
  const bool hasPsk = psk[0] != 0; const size_t sl = strlen(ssid), pl = strlen(psk);
  log(6, "wifi-net: auto join of a network with a %zu byte name and a %zu byte key", sl, pl);
  for (unsigned round = 0; round < 40; ++round) {
    IOSleep(3000);
    log_busy();
    if (gUserJoin) { log(6, "wifi-net: auto join stops: the wireless daemon took over"); break; }
    nw_wifi_status st; nw_wifi_status_get(&st);
    if (st.state == NW_STA_UP) continue;   // the traffic thread logs the address and the packets
    if (st.state >= NW_STA_AUTH) continue;
    bool found = false; nw_bss_info b;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i)
      if (!nw_wifi_bss_get(i, &b) && b.ssid_len == sl && !memcmp(b.ssid, ssid, sl)) { found = true; break; }
    log(6, "wifi-net: auto join round %u: %d networks seen, wanted one %s", round, nw_wifi_bss_count(), found ? "found" : "not found");
    if (found) { gKeyed = hasPsk; const int r = nw_wifi_connect(reinterpret_cast<const uint8_t *>(ssid), sl, nullptr, hasPsk ? psk : nullptr, hasPsk ? pl : 0); log(6, "wifi-net: auto join requested: %d", r); }
    else nw_wifi_scan(nullptr, 0);
  }
  memset(psk, 0, sizeof psk);
  thread_terminate(current_thread());
}

}  // namespace

// Called once the module has a station interface and a hardware address.
extern "C" void sheng_wifi_net_start(const uint8_t mac[6]) {
  if (gStarted) return;
  gStarted = true;
  memcpy(gMac, mac, 6);
  gGrp = lck_grp_alloc_init("sheng-wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);
  // macOS path: when ShengEthernet (ethernet=1) is active, attach our TX/ioctl/UserClient
  // handlers to its en0 IOEthernetController instead of allocating a conflicting second en0.
  if (sheng_ethernet_wifi_attach) {
    unsigned ethEnabled = 0;
    PE_parse_boot_argn("ethernet", &ethEnabled, sizeof ethEnabled);
    if (ethEnabled == 1) {
      for (unsigned waited = 0; waited < 30000 && &sheng_ethernet_state && sheng_ethernet_state == 0; waited += 10)
        IOSleep(10);
      if (sheng_ethernet_wifi_attach(wifi_eth_output, wifi_eth_request, wifi_eth_kernel_request)) {
        gUsingEthernet = true;
        nw_wifi_set_events(&gEvents);
        post_driver_available(true, "attach");
        { uint32_t aj = 0; PE_parse_boot_argn("sheng-wifi-aj", &aj, sizeof aj);
          thread_t t = nullptr; if (aj && kernel_thread_start(autoJoin, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
          t = nullptr; if (kernel_thread_start(trafficLog, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t); }
        log(6, "wifi-net: attached to ShengEthernet en0, mac %02x:%02x:%02x:%02x:%02x:%02x",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return;
      }
      log(4, "wifi-net: ShengEthernet attach failed (state %d), falling back to standalone en0",
          &sheng_ethernet_state ? sheng_ethernet_state : -99);
    }
  }
  struct ifnet_init_eparams p; memset(&p, 0, sizeof p);
  p.ver = IFNET_INIT_CURRENT_VERSION; p.len = sizeof p; p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO; p.name = "en"; p.unit = 0; p.family = IFNET_FAMILY_ETHERNET; p.subfamily = IFNET_SUBFAMILY_WIFI; p.type = IFT_ETHER;
  p.output = if_output; p.demux = ether_demux; p.add_proto = ether_add_proto; p.del_proto = ether_del_proto; p.check_multi = ether_check_multi; p.framer = ether_frameout;
  p.ioctl = if_ioctl; p.event = if_event_stub; static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }; p.broadcast_addr = bcast; p.broadcast_len = 6;
  // Without NX_NOAUTO the stack puts a compatibility nexus in front of a Wi-Fi "en" interface, and its input no longer goes through the
  // interface's own input thread.
  ifnet_t ifp = nullptr; errno_t e = ifnet_allocate_extended(&p, &ifp);
  if (e || !ifp) { log(3, "wifi-net: ifnet allocation failed: %d", e); return; }
  ifnet_set_mtu(ifp, 1500); ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff); ifnet_set_baudrate(ifp, 54000000ULL);
  ifnet_set_hdrlen(ifp, 14); ifnet_set_addrlen(ifp, 6); ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
  e = ifnet_attach(ifp, nullptr);
  if (e) { log(3, "wifi-net: ifnet attach failed: %d", e); ifnet_release(ifp); return; }
  ifnet_set_lladdr(ifp, mac, 6);
  // A driver of its own interface attaches the packet filter itself: the DHCP client sends through it while the interface has no address.
  e = bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr); if (e) log(3, "wifi-net: packet filter attach failed: %d", e);
  gIf = ifp; ifnet_set_flags(ifp, IFF_UP, IFF_UP);
  nw_wifi_set_events(&gEvents);
  publish_registry("en0");
  // Unattended test credentials are used only with an explicit opt-in.
  { uint32_t aj = 0; PE_parse_boot_argn("sheng-wifi-aj", &aj, sizeof aj);
    thread_t t = nullptr; if (aj && kernel_thread_start(autoJoin, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    t = nullptr; if (kernel_thread_start(trafficLog, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t); }
  log(6, "wifi-net: en0 is up, hardware address %02x:%02x:%02x:%02x:%02x:%02x, capabilities 0x%x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
      ifnet_capabilities_enabled(ifp));
}

extern "C" void uke_wifi_net_sleep(void) {
  if (!gPower) return;
  nw_wifi_status st{};
  nw_wifi_status_get(&st);
  const bool wasAssociated = st.state >= NW_STA_AUTH;
  __atomic_store_n(&gSleepWasAssociated, wasAssociated, __ATOMIC_RELEASE);
  __atomic_store_n(&gSleepSavedPower, true, __ATOMIC_RELEASE);
  if (wasAssociated) {
    gAssocResult = kAssocFailed;
    post_link(false);
  }
  nw_wifi_power(0);
  sheng_wifi_wake();
  // Wait for dev_close() on the WPSS worker before suspending CPUs.
  unsigned waited = 0;
  for (; waited < 1500; waited += 10) {
    if (!nw_wifi_teardown_pending()) break;
    sheng_wifi_wake();
    IOSleep(10);
  }
  IOSleep(50);
  log(6, "wifi-net: sleep radio off settled (waited=%ums pending=%d assoc=%u)",
      waited, nw_wifi_teardown_pending(), wasAssociated);
}

extern "C" void uke_wifi_net_resume(void) {
  __atomic_store_n(&gCacheRefreshAfter, 0u, __ATOMIC_RELEASE);
  gScanCursor = 0;
  gBeaconScanCursor = 0;
  if (__atomic_exchange_n(&gScanning, 0u, __ATOMIC_ACQ_REL)) {
    log(6, "wifi-net: clearing stale scan flag after sleep");
    post_event(kEvScanDone, nullptr, 0);
  }
  if (__atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL)) {
    gAssocResult = kAssocFailed;
    post_association_result();
  }
  const bool hadSaved = __atomic_exchange_n(&gSleepSavedPower, false, __ATOMIC_ACQ_REL);
  const bool wasAssociated = __atomic_exchange_n(&gSleepWasAssociated, false, __ATOMIC_ACQ_REL);
  nw_wifi_status st{};
  nw_wifi_status_get(&st);
  if ((hadSaved || st.state == NW_STA_OFF) && gPower) {
    log(6, "wifi-net: restoring radio after sleep (saved=%u state=%u assoc=%u)", hadSaved, st.state, wasAssociated);
    gLinkSuppressed = false;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
      if (attempt > 0) {
        log(4, "wifi-net: radio still OFF after wake (attempt %u), retrying power on", attempt);
        IOSleep(150);
      }
      nw_wifi_power(1);
      sheng_wifi_wake();
      unsigned waited = 0;
      for (; waited < 1000; waited += 20) {
        IOSleep(20);
        if (!nw_wifi_teardown_pending()) break;
        sheng_wifi_wake();
      }
      nw_wifi_status_get(&st);
      log(6, "wifi-net: radio restore attempt=%u waited=%ums pending=%d state=%u",
          attempt, waited, nw_wifi_teardown_pending(), st.state);
      if (!nw_wifi_teardown_pending() && st.state != NW_STA_OFF) break;
    }
    post_driver_available(true, "wake");
    if (wasAssociated && st.state < NW_STA_AUTH) {
      log(6, "wifi-net: posting involuntary link down after sleep to trigger AutoJoin");
      gAssocResult = kAssocFailed;
      post_link_down(true, 3);
    }
    post_event(kEvPowerChanged, nullptr, 0);
  }
  sheng_wifi_wake();
}
