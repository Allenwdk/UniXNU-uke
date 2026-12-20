// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keyboard/consumer/digitizer reports through the selected IOHIDDevice interface.
// Source-interface compilation does not qualify a target family's binary ABI.
#if defined(__arm64e__) && !(defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API)
#error "The original HID ABI path is arm64 iOS 17 only; use the source API build for arm64e."
#endif
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
#include <IOKit/hid/IOHIDDevice.h>
#else
#include "OriginalHidDeviceABI.h"
#endif
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSIterator.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
#include <IOKit/IONotifier.h>
#endif
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
extern "C" void native_hid_input_observed(unsigned,int);
extern "C" void native_hid_live_checkpoint(IOService *);
extern "C" bool native_hid_input_requested(void);
extern "C" void native_touch_set_sink(void (*)(void *), void *) __attribute__((weak_import));
// Optional hardware buttons fed by the board button driver: a mask of report 2 bits, sent on every change.
extern "C" void native_buttons_set_sink(void (*)(void *, uint32_t), void *) __attribute__((weak_import));
// Optional touch digitizer fed by the board touch probe (kits/sheng/TouchProbe.cpp): finger set published with a seqlock.
extern "C" {
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}
// Keyboard Application collection ensures the original generic keyboard
// personality can match. Report 2 carries the Consumer buttons, bit 0 Menu (Home),
// bit 1 Power, bit 2 Volume Increment, bit 3 Volume Decrement. Report 1 is an
// ordinary boot keyboard report.
static const unsigned char descriptor[]={
    0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,
    0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x08,0x81,0x02,
    0x75,0x08,0x95,0x01,0x81,0x03,
    0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,
    0x75,0x08,0x95,0x06,0x81,0x00,
    0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Built-in PMIC buttons: a Consumer Control application, not a keyboard.
// Keep report 2 and its four data bits identical to the upstream producer.
static const unsigned char buttonDescriptor[]={
    0x05,0x0c,0x09,0x01,0xa1,0x01,0x85,0x02,
    0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Report 3: ten-finger Touch Screen collection (Tip Switch, Touch Valid, Contact Identifier, X, Y per finger, then Contact Count).
// Touch Valid (0x47) is the finger confidence: IOHIDEventDriver turns a finger transducer whose value is 0 into a hand (palm), which
// multi-finger and system edge gestures ignore, so every finger, down or lifting, sends 1.
// Coordinates are normalised to 0..32767 on both axes by the producer.
#define FINGER_DESC \
    0x09,0x22,0xa1,0x02, 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, 0x09,0x47,0x81,0x02, 0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, 0x09,0x31,0x81,0x02, 0x05,0x0d, 0xc0,
static const unsigned char touchDescriptor[]={
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x03,
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,0xc0
};
// Report 3 (macOS mode, touch-hid=2): Generic Desktop Absolute Pointer/Mouse.
// macOS WindowServer ignores Digitizer/Touch Screen (0x0D/0x04) reports but natively tracks
// absolute Mouse (0x01/0x02) X/Y (0..32767) + Left/Right buttons via AppleUserHIDEventDriver.
static const unsigned char touchMouseDescriptor[]={
    0x05,0x01,0x09,0x02,0xa1,0x01,0x09,0x01,0xa1,0x00,0x85,0x03,
    0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,0x95,0x03,0x75,0x01,0x81,0x02,
    0x95,0x01,0x75,0x05,0x81,0x03,
    0x05,0x01,0x09,0x30,0x09,0x31,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x02,0x81,0x02,
    0xc0,0xc0
};
// Built-in Digitizer / Pen, with pressure, tilt and discrete proximity Z.
static const unsigned char penDescriptor[]={
    0x05,0x0d,0x09,0x01,0xa1,0x01,0x09,0x20,0xa1,0x00,
    0x85,0x01,0x09,0x32,0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0x81,0x02,
    0x75,0x06,0x95,0x01,0x81,0x03,0x05,0x01,0x09,0x30,0x09,0x31,
    0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x02,0x81,0x02,
    0x05,0x0d,0x09,0x30,0x26,0xff,0x3f,0x95,0x01,0x81,0x02,
    0x09,0x3d,0x09,0x3e,0x15,0xc4,0x25,0x3c,0x35,0xc4,0x45,0x3c,
    0x65,0x14,0x75,0x10,0x95,0x02,0x81,0x02,
    0x05,0x01,0x09,0x32,0x15,0x00,0x25,0x01,0x35,0x00,0x45,0x01,
    0x65,0x00,0x75,0x08,0x95,0x01,0x81,0x02,0xc0,0xc0,
};
#define TOUCH_FINGERS 10
static constexpr int kDigitizerAxisMax=32767;
struct DigitizerPoint {int x,y;};
// BackBoard maps the native digitizer axes to the panel using display-rotation.
// Convert Uke's panel coordinates to those axes when packing the HID report.
static constexpr DigitizerPoint digitizerAxes(int x,int y,unsigned mounting,int maximum=kDigitizerAxisMax) {
    if(mounting==270)return {maximum-y,x};
    if(mounting==90)return {y,maximum-x};
    return {x,y};
}
// Edge contacts (int-163). A contact that starts within ~3 mm of a panel edge carries kIOHIDDigitizerEventFromEdgeTip (0x800) in its
// finger events' event mask for its whole life, as Apple's multitouch stack reports it (MultitouchHID). UIKit derives UITouch's edge
// type from that bit alone (_UIEventHIDTouchEdgeTypeForHIDEvent: 0x800/0x1000/0x2000/0x40000 -> 1..4), and every screen-edge
// recognizer of SpringBoard fails at once on edge type 0: int-162 logged edge=0 for touches starting 2 pt above the bottom edge and
// SBHomeGesturePanGestureRecognizer / SBFluidSwitcherScreenEdgePanGestureRecognizer going 0->5, so no home or switcher gesture.
// The original IOHIDEventDriver (IOHIDFamily-2031.120.4) never sets the bit. Its dispatchEvent (IOHIDEventService slot 198, the slot
// 37 of IOHIDFamily's indirect calls use) is wrapped for this device's driver only, in a copy of its vtable; the wrapper adds the bit
// to the finger children of each digitizer collection and calls the original. IOHIDEvent virtuals of that version: getType 18,
// getIntegerValue 23, setIntegerValue 24, getFixedValue 25 (setIntegerValue/getIntegerValue at +0xc0/+0xb8 in the driver's own
// calls); _children at +24 (IOHIDEvent.h; appendChild stores into it and free releases it). _parent is never set (appendChild only
// stores the child, int-163 skipped every finger by comparing it), so each child is an IOHIDEvent by its class instead.
namespace edge {
// UIKit on 24A446 divides native Pencil event pressure by 120.
static constexpr unsigned kPenPressureMax=120;
static constexpr unsigned kPenHoverHeight=1;
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API && !__has_feature(ptrauth_calls)
// Source-only bring-up without pointer authentication emits ordinary digitizer reports: a copied vtable of another family's ABI is never used.
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
extern "C" {volatile uint32_t native_touch_edge_stats[4];} // installed stays zero
static void install(IORegistryEntry *,bool) {}
#else
enum {kSlots=256,kDispatch=198,kGetType=18,kGetInteger=23,kSetInteger=24,kGetFixed=25,kContacts=256};
enum : uint32_t {kDigitizer=11,kX=0xB0000,kY=0xB0001,kIndex=0xB0005,kMask=0xB0007,kTouch=0xB0009,kMaskTouch=2,kFromEdgeTip=0x800};
// 48 panel pixels of 3048 x 2032 (the sweet reference uses 48 px), in the driver's normalised IOFixed coordinates.
static const int32_t kEdgeX=48*65536/3048,kEdgeY=48*65536/2032;
static bool touchAxesSwapped;
#if __has_feature(ptrauth_calls)
static bool penAxesSwapped;
using Dispatch=void (*)(IOService *,OSObject *,IOOptionBits);
static Dispatch originalDispatch;
static Dispatch originalPenDispatch;
#else
static uintptr_t originalDispatch;
#endif
static bool fromEdge[kContacts];
extern "C" {volatile uint32_t native_touch_edge_stats[4];}   // [0] installed, [1] contacts begun, [2] of them at an edge, [3] skipped events
// [0] reports with two or more fingers down, [1] the most fingers down in one report, [2] tip-up entries sent for vanished fingers
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
#if __has_feature(ptrauth_calls)
// arm64e (iPadOS 27): an object's vtable pointer is signed with the DA key (address of the object, discriminator 0xcda1 of OSMetaClassBase),
// each slot with the IA key (address of the slot, the discriminator of the virtual function). IOHIDFamily-2238.120.5 keeps the slot numbers
// above; the discriminators are those of 24A446's vtables.
enum : uint16_t {kDivDispatch=0x1134,kDivGetType=0x8758,kDivGetInteger=0x02c5,kDivSetInteger=0x130e,kDivGetFixed=0xf637,kVptrDiscriminator=0xcda1};
static void **vtableOf(void *object) {
    return reinterpret_cast<void **>(ptrauth_auth_data(*reinterpret_cast<void **>(object),ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(object,kVptrDiscriminator)));
}
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t diversity,A... args) {
    void **entry=vtableOf(object)+slot;
    void *function=ptrauth_auth_and_resign(*entry,ptrauth_key_function_pointer,ptrauth_blend_discriminator(entry,diversity),
        ptrauth_key_function_pointer,0);
    return reinterpret_cast<R (*)(void *,A...)>(function)(object,args...);
}
#else
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t,A... args) {
    return reinterpret_cast<R (*)(void *,A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object,args...);
}
enum : uint16_t {kDivDispatch=0,kDivGetType=0,kDivGetInteger=0,kDivSetInteger=0,kDivGetFixed=0};
#endif
static bool isPanelEdge(int32_t x,int32_t y,bool axesSwapped) {
    const int32_t xThreshold=axesSwapped?kEdgeY:kEdgeX;
    const int32_t yThreshold=axesSwapped?kEdgeX:kEdgeY;
    return x<xThreshold || x>65536-xThreshold || y<yThreshold || y>65536-yThreshold;
}
static void markEdgeTip(void *event,uint32_t mask) {
    call<void,uint32_t,int32_t,IOOptionBits>(event,kSetInteger,kDivSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
}
// One finger event; true when it now carries the bit.
static bool mark(void *child) {
    if(call<uint32_t,IOOptionBits>(child,kGetType,kDivGetType,0)!=kDigitizer)return false;   // the scan-time vendor child
    const uint32_t index=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kIndex,0);
    if(index>=kContacts) {native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;return false;}
    const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kMask,0);
    const bool touch=call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kTouch,0)!=0;
    if((mask&kMaskTouch) && touch) {   // the contact begins: its position now decides
        const int32_t x=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kX,0),y=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kY,0);
        fromEdge[index]=isPanelEdge(x,y,touchAxesSwapped);
        native_touch_edge_stats[1]=native_touch_edge_stats[1]+1;
        if(fromEdge[index])native_touch_edge_stats[2]=native_touch_edge_stats[2]+1;
    }
    const bool edged=fromEdge[index];
    if(edged)markEdgeTip(child,mask);
    if(!touch && (mask&kMaskTouch))fromEdge[index]=false;   // the lift keeps the bit; the next contact with this index starts fresh
    return edged;
}
static void dispatch(IOService *self,OSObject *event,IOOptionBits options) {
    if(event && call<uint32_t,IOOptionBits>(event,kGetType,kDivGetType,0)==kDigitizer) {
        OSArray *children=*reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event)+24);
        if(children && OSDynamicCast(OSArray,children) && children->getCount()) {
            // A collection (the driver's touch-screen dispatch): its mask is the union of its fingers', so it takes the bit as well.
            bool any=false;
            for(unsigned i=0;i<children->getCount();++i) {
                OSObject *child=children->getObject(i);
                if(child && child->metaCast("IOHIDEvent"))any|=mark(child);
                else native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;
            }
            if(any) {
                const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kMask,0);
                markEdgeTip(event,mask);
            }
        } else if(!children) mark(event);   // one transducer dispatched on its own
    }
#if __has_feature(ptrauth_calls)
    originalDispatch(self,event,options);
#else
    reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(originalDispatch)(self,event,options);
#endif
}
// This device's own event driver gets the wrapped copy; any other driver keeps the original table.
#if __has_feature(ptrauth_calls)
static void scalePenPressure(OSObject *event) {
    // 24A446's IOHIDEvent vtable puts setFixedValue after getFixedValue.
    constexpr unsigned setFixed=26;
    constexpr uint16_t divSetFixed=0x6e23;
    constexpr uint32_t pressureField=0xB000A;
    const int32_t pressure=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kDivGetFixed,pressureField,0);
    if(pressure<=0 || pressure>65536)return;
    const int32_t scaled=pressure*static_cast<int32_t>(kPenPressureMax);
    call<void,uint32_t,int32_t,IOOptionBits>(event,setFixed,divSetFixed,pressureField,scaled,0);
    static unsigned samples;
    if(__atomic_load_n(&samples,__ATOMIC_RELAXED)<8 &&
       __atomic_fetch_add(&samples,1,__ATOMIC_RELAXED)<8) {
        const int32_t written=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kDivGetFixed,pressureField,0);
        IOLog("UKE PEN event pressure fixed=%d scaled=%d readback=%d\n",pressure,scaled,written);
    }
}
static bool markPenEdge(OSObject *event) {
    // The built-in pen has one transducer on its input work loop. Remember
    // where this contact started through moves and the final tip-up.
    static bool wasDown, fromEdge;
    static uint64_t contactStart, nextTrace;
    static unsigned contactReports;
    static bool traceContact;
    static int32_t startX,startY;
    const bool down=call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kTouch,0)!=0;
    if(down && !wasDown) {
        const int32_t x=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kDivGetFixed,kX,0);
        const int32_t y=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kDivGetFixed,kY,0);
        fromEdge=isPanelEdge(x,y,penAxesSwapped);
        if(fromEdge) {
            const uint64_t now=mach_continuous_time();
            traceContact=now>=nextTrace;
            if(traceContact) {
                uint64_t interval;
                nanoseconds_to_absolutetime(125000000,&interval);
                nextTrace=now+interval;
                contactStart=now;
                contactReports=0;
                startX=x;startY=y;
            }
        }
    }
    const bool marked=fromEdge;
    if(marked) {
        const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kMask,0);
        markEdgeTip(event,mask);
        if(traceContact && down) {
            if(!contactReports) {
                const uint32_t readback=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kMask,0);
                IOLog("UKE PEN edge onset x_fixed=%d y_fixed=%d mask=%x\n",startX,startY,readback);
            }
            ++contactReports;
        }
        if(traceContact && !down) {
            uint64_t elapsed;
            absolutetime_to_nanoseconds(mach_continuous_time()-contactStart,&elapsed);
            const int32_t x=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kDivGetFixed,kX,0);
            const int32_t y=call<int32_t,IOOptionBits>(event,kGetFixed,kDivGetFixed,kY,0);
            IOLog("UKE PEN edge end x_fixed=%d y_fixed=%d reports=%u elapsed_us=%llu\n",
                  x,y,contactReports,(unsigned long long)(elapsed/1000));
        }
    }
    wasDown=down;
    if(!down) {fromEdge=false;traceContact=false;}
    return marked;
}
static void dispatchPen(IOService *self,OSObject *event,IOOptionBits options) {
    if(event && call<uint32_t,IOOptionBits>(event,kGetType,kDivGetType,0)==kDigitizer) {
        scalePenPressure(event);
        OSObject *tipEvent=nullptr;
        OSArray *children=*reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event)+24);
        if(children && OSDynamicCast(OSArray,children)) {
            for(unsigned i=0;i<children->getCount();++i) {
                OSObject *child=children->getObject(i);
                if(child && child->metaCast("IOHIDEvent") &&
                   call<uint32_t,IOOptionBits>(child,kGetType,kDivGetType,0)==kDigitizer) {
                    if(!tipEvent)tipEvent=child;
                    scalePenPressure(child);
                    const bool inRange=call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,0xB0008,0)!=0;
                    const bool tip=call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kTouch,0)!=0;
                    static unsigned hoverSamples;
                    if(inRange && !tip && __atomic_load_n(&hoverSamples,__ATOMIC_RELAXED)<8 &&
                       __atomic_fetch_add(&hoverSamples,1,__ATOMIC_RELAXED)<8) {
                        const unsigned height=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,0xB0002,0);
                        IOLog("UKE PEN event hover range=1 touch=0 z_fixed=%u\n",height);
                    }
                }
            }
        }
        const bool edged=markPenEdge(tipEvent?tipEvent:event);
        if(edged && tipEvent) {
            const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kMask,0);
            markEdgeTip(event,mask);
        }
    }
    originalPenDispatch(self,event,options);
}
// The copy's slots are signed for their new addresses, each with its own discriminator. Those are Apple's: the diversity of each slot's
// authenticated fixup in 24A446's kernelcache (IOHIDEventDriver's vtable, 220 slots, IOHIDFamily-2238.120.5; ipsw kernel cpp --methods).
// They are not searched for: a kernel pointer's PAC has about 24 bits, so among 65536 discriminators a slot often has a second one whose
// signature for the old address is the same, and the first match found was then wrong for the copy (slot 214, 0xcca1: a PAC failure in
// IOHIDFamily and dead touch, untagged-31ec7a92ba). Every slot is checked against the original table before the copy is used; a table that
// is not this one (another OS build) is left alone. [0] the outcome (1 another class, 2 a slot that did not check out, 3 installed), [1]
// the number of slots copied (0 = not installed), [2] the first slot that did not check out (kSlots: none).
extern "C" {volatile uint32_t native_touch_edge_install[3];}
static const uint16_t kSlotDiversity[]={
    0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
    0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
    0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
    0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
    0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
    0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
    0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
    0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
    0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
    0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
    0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
    0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
    0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
    0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
    0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
    0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
    0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
    0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
    0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots=sizeof(kSlotDiversity)/sizeof(kSlotDiversity[0]);
static_assert(kDriverSlots>kDispatch && kDriverSlots<=kSlots,"the dispatch slot lies in the table");
static bool installDispatch(IORegistryEntry *driver,bool pen,bool axesSwapped) {
    Dispatch &original=pen?originalPenDispatch:originalDispatch;
    if(original || !driver || kSlotDiversity[kDispatch]!=kDivDispatch)return false;
    // The table fits these classes only, each checked in 24A446's kernelcache to have exactly these 220 slots with these discriminators:
    // IOHIDEventDriver, and AppleUserHIDEventService, its subclass that drives this device (the user-space HID driver's service). Any
    // other subclass may have slots past the table, which a copy of this size would lose.
    const OSMetaClass *meta=driver->getMetaClass();
    const char *name=meta?meta->getClassName():nullptr;
    if(!name || (strcmp(name,"IOHIDEventDriver") && strcmp(name,"AppleUserHIDEventService"))) {
        if(!pen)native_touch_edge_install[0]=1;
        return false;
    }
    void **table=vtableOf(driver);
    void **copy=static_cast<void **>(IOMalloc(kDriverSlots*sizeof(void *)));
    if(!copy)return false;
    unsigned copied=0;
    if(!pen)native_touch_edge_install[2]=kSlots;
    for(unsigned i=0;i<kDriverSlots;++i) {
        void *entry=table[i];
        void *function=entry?ptrauth_strip(entry,ptrauth_key_function_pointer):nullptr;
        if(!entry || ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,
               ptrauth_blend_discriminator(&table[i],kSlotDiversity[i]))!=entry) {
            if(!pen)native_touch_edge_install[2]=i;
            copied=0;
            break;
        }
        if(i==kDispatch) {
            original=reinterpret_cast<Dispatch>(
                ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,0));
            function=ptrauth_strip(reinterpret_cast<void *>(pen?&dispatchPen:&dispatch),ptrauth_key_function_pointer);
        }
        copy[i]=ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,ptrauth_blend_discriminator(&copy[i],kSlotDiversity[i]));
        copied=i+1;
    }
    if(!pen)native_touch_edge_install[1]=copied;
    if(copied!=kDriverSlots || !original) {
        if(!pen)native_touch_edge_install[0]=2;
        original=nullptr;
        IOFree(copy,kDriverSlots*sizeof(void *));
        return false;
    }
    if(!pen)native_touch_edge_install[0]=3;
    (pen?penAxesSwapped:touchAxesSwapped)=axesSwapped;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<void **>(driver)=ptrauth_sign_unauthenticated(copy,ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(driver,kVptrDiscriminator));
    if(!pen)native_touch_edge_stats[0]=1;
    return true;
}
static void install(IORegistryEntry *driver,bool axesSwapped) {installDispatch(driver,false,axesSwapped);}
#else
static void install(IORegistryEntry *driver,bool axesSwapped) {
    if(originalDispatch || !driver)return;
    uintptr_t *table=*reinterpret_cast<uintptr_t **>(driver);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,table,kSlots*sizeof(uintptr_t));
    originalDispatch=copy[kDispatch];copy[kDispatch]=(uintptr_t)&dispatch;
    touchAxesSwapped=axesSwapped;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<uintptr_t **>(driver)=copy;
    native_touch_edge_stats[0]=1;
}
#endif
#endif
static bool installPen(IORegistryEntry *driver,bool axesSwapped) {
#if __has_feature(ptrauth_calls)
    return installDispatch(driver,true,axesSwapped);
#else
    (void)driver;
    (void)axesSwapped;
    return false;
#endif
}
}  // namespace edge
class NativeHidInput;
static NativeHidInput *gNativePen;
static NativeHidInput *gNativePenHaptics;
static uint64_t gNativePenSenderID;
static bool gNativePenInRange;
static uint64_t gNativePenHapticDeadline;
static uint64_t gLastNativePenHaptic;

static void queueNativePenHaptic() {
    const uint64_t now=mach_continuous_time();
    uint64_t minimum,lifetime;
    nanoseconds_to_absolutetime(60000000,&minimum);
    nanoseconds_to_absolutetime(125000000,&lifetime);
    uint64_t previous=__atomic_load_n(&gLastNativePenHaptic,__ATOMIC_ACQUIRE);
    if(previous && now-previous<minimum)return;
    if(__atomic_compare_exchange_n(&gLastNativePenHaptic,&previous,now,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        __atomic_store_n(&gNativePenHapticDeadline,now+lifetime,__ATOMIC_RELEASE);
}

class NativeHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(NativeHidInput)
    IOWorkLoop *inputLoop=nullptr;
    IOTimerEventSource *timer=nullptr;
    bool down=false;
    uint8_t buttons=0;   // report 2 bits held by the hardware buttons
    bool touchEnabled=false;
    bool touchMouseMode=false;
    bool mouseDown=false;
    int lastMouseX=0,lastMouseY=0;
    // The digitizer is a separate service from the keyboard: backboardd matches digitizers by primary usage page/usage
    // (Digitizer/Touch Screen) and the Built-In flag, which a combined keyboard-first descriptor would not provide.
    bool touchOnly=false;
    bool buttonsOnly=false;
    bool penOnly=false;
    uint32_t managementPage=0, managementUsage=0;
    bool penInRange=false;
    bool penTip=false;
    bool penPressureRangePublished=false;
    uint64_t lastPenReportTicks=0;
    unsigned penPressureMax=0;
    unsigned penX=0,penY=0,penReports=0;
    uint32_t displayMounting=0;
    bool buttonReportPending=false;
    bool eventDriverFound=false;
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
    IONotifier *penInterfacePublish=nullptr;
    IONotifier *penEventServicePublish=nullptr;

    static bool publishPrimaryStylusUsage(IOService *interface) {
        auto *property=interface->copyProperty(kIOHIDDeviceUsagePairsKey);
        auto *usages=OSDynamicCast(OSArray,property);
        bool published=false;
        for(unsigned i=0;usages && i<usages->getCount();++i) {
            auto *pair=OSDynamicCast(OSDictionary,usages->getObject(i));
            if(!pair)continue;
            auto *page=OSDynamicCast(OSNumber,pair->getObject(kIOHIDDeviceUsagePageKey));
            auto *usage=OSDynamicCast(OSNumber,pair->getObject(kIOHIDDeviceUsageKey));
            if(!page || !usage || page->unsigned32BitValue()!=kHIDPage_Digitizer ||
               usage->unsigned32BitValue()!=kHIDUsage_Dig_Stylus)continue;
            auto *ordered=OSArray::withArray(usages);
            if(ordered) {
                ordered->removeObject(i);
                published=ordered->setObject(0,pair) && interface->setProperty(kIOHIDDeviceUsagePairsKey,ordered) &&
                    interface->setProperty(kIOHIDPrimaryUsagePageKey,page) &&
                    interface->setProperty(kIOHIDPrimaryUsageKey,usage);
                ordered->release();
            }
            break;
        }
        OSSafeReleaseNULL(property);
        return published;
    }

    static bool penInterfacePublished(void *target,void *,IOService *interface,IONotifier *) {
        IORegistryEntry *provider=interface->copyParentEntry(gIOServicePlane);
        const bool belongsToPen=provider==target;
        OSSafeReleaseNULL(provider);
        if(belongsToPen && !publishPrimaryStylusUsage(interface))
            IOLog("UKE PEN failed to publish Stylus primary usage on the HID interface\n");
        return true;
    }

    static bool penEventServicePublished(void *target,void *,IOService *service,IONotifier *) {
        IORegistryEntry *interface=service->copyParentEntry(gIOServicePlane);
        IORegistryEntry *provider=interface && interface->metaCast("IOHIDInterface")?
            interface->copyParentEntry(gIOServicePlane):nullptr;
        const bool belongsToPen=provider==target;
        OSSafeReleaseNULL(provider);
        OSSafeReleaseNULL(interface);
        if(!belongsToPen)return true;
        // PencilKit caches a primary Stylus match and reads MaxHoverHeight from that event service.
        const auto *usage=OSDynamicCast(OSNumber,service->getProperty(kIOHIDPrimaryUsageKey));
        const auto *page=OSDynamicCast(OSNumber,service->getProperty(kIOHIDPrimaryUsagePageKey));
        const bool height=service->setProperty("MaxHoverHeight",edge::kPenHoverHeight,32);
        IOLog("UKE PEN hover service=%llu primary=%x/%x max_height=%u\n",service->getRegistryEntryID(),
              page?page->unsigned32BitValue():0,usage?usage->unsigned32BitValue():0,height?edge::kPenHoverHeight:0);
        return true;
    }

    static IONotifier *watchPenPublication(const char *className,IOServiceMatchingNotificationHandler handler,
                                           NativeHidInput *pen) {
        auto *matching=IOService::serviceMatching(className);
        if(!matching)return nullptr;
        auto *notifier=IOService::addMatchingNotification(gIOFirstPublishNotification,matching,handler,pen,nullptr,1000);
        matching->release();
        return notifier;
    }

    void stopWatchingPenPublication() {
        if(penInterfacePublish) {
            penInterfacePublish->remove();
            penInterfacePublish=nullptr;
        }
        if(penEventServicePublish) {
            penEventServicePublish->remove();
            penEventServicePublish=nullptr;
        }
    }
#endif
    bool digitizerAxesSwapped() const {return displayMounting==90 || displayMounting==270;}
    IOReturn submitReport(IOMemoryDescriptor *report,uint64_t sampleTicks=0) {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
        if(sampleTicks)return handleReportWithTime(sampleTicks,report,kIOHIDReportTypeInput,0);
        return handleReport(report,kIOHIDReportTypeInput,0);
#else
        (void)sampleTicks;
        return handleReport(report,0,0);
#endif
    }
    struct PenPosition {unsigned x,y,pressure;bool inRange,tipDown;int tiltX,tiltY;uint64_t sampleTicks;};
    static IOReturn penAction(OSObject *owner,void *position,void *,void *,void *) {
        auto *self=static_cast<NativeHidInput *>(owner);
        auto *sample=static_cast<PenPosition *>(position);
        return self->sendPen(sample->x,sample->y,sample->inRange,sample->tipDown,sample->pressure,
                             sample->tiltX,sample->tiltY,sample->sampleTicks);
    }
    IOReturn sendPen(unsigned x,unsigned y,bool inRange,bool tipDown,unsigned pressure,int tiltX=0,int tiltY=0,
                     uint64_t sampleTicks=0) {
        if(!inRange && !penInRange)return kIOReturnSuccess;
        if(inRange && !penPressureRangePublished) {
            if(auto *service=eventDriver(this,4,true)) {
                __atomic_store_n(&gNativePenSenderID,service->getRegistryEntryID(),__ATOMIC_RELEASE);
                service->setProperty("MaxHoverHeight",edge::kPenHoverHeight,32);
                if(!penPressureMax)
                    penPressureMax=edge::installPen(service,digitizerAxesSwapped())?edge::kPenPressureMax:1;
                penPressureRangePublished=publishPenPressureRange(service,penPressureMax);
                if(penPressureRangePublished)
                    IOLog("UKE PEN pressure range published service=%llu min=0 max=%u\n",
                          service->getRegistryEntryID(),penPressureMax);
            }
        }
        const auto point=digitizerAxes(static_cast<int>(x),static_cast<int>(y),displayMounting);
        const auto tilt=digitizerAxes(tiltX,tiltY,displayMounting,0);
        const unsigned char report[]={1,static_cast<uint8_t>(inRange|(tipDown?2:0)),static_cast<uint8_t>(point.x),
            static_cast<uint8_t>(point.x>>8),static_cast<uint8_t>(point.y),static_cast<uint8_t>(point.y>>8),
            static_cast<uint8_t>(pressure),static_cast<uint8_t>(pressure>>8),
            static_cast<uint8_t>(tilt.x),static_cast<uint8_t>(static_cast<uint16_t>(tilt.x)>>8),
            static_cast<uint8_t>(tilt.y),static_cast<uint8_t>(static_cast<uint16_t>(tilt.y)>>8),
            static_cast<uint8_t>(inRange && !tipDown)};
        auto *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        if(!sampleTicks || sampleTicks<=lastPenReportTicks) sampleTicks=mach_absolute_time();
        const IOReturn result=buffer?submitReport(buffer,sampleTicks):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        if(penReports++<8 || inRange!=penInRange || penTip!=tipDown)
            IOLog("UKE PEN built-in report rc=%x range=%d x=%u y=%u pressure=%u tip=%d\n",result,inRange,x,y,pressure,tipDown);
        if(!result){
            lastPenReportTicks=sampleTicks;
            penInRange=inRange;penTip=tipDown;penX=x;penY=y;
            __atomic_store_n(&gNativePenInRange,inRange,__ATOMIC_RELEASE);
        }
        // User space checks fresh panel contact at 150 ms and may hold the
        // existing contact up to 500 ms. The device timer is the fail-safe.
        if(penInRange)timer->setTimeoutMS(penTip?500:100);
        else timer->cancelTimeout();
        return result;
    }
    static bool publishPenPressureRange(IORegistryEntry *entry,unsigned maximum) {
        // BackBoard caches the event units on the service. The HID report
        // keeps the original P81c 14-bit pressure.
        return entry->setProperty("MinDigitizerPressureValue",0ull,32) &&
               entry->setProperty("MaxDigitizerPressureValue",maximum,32) &&
               entry->setProperty("AccurateMaxDigitizerPressureValue",maximum,32);
    }
    uint32_t lastSeq=0;
    // Fingers sent as down in the previous report; a vanished identifier gets one explicit tip-up report.
    int prevIds[TOUCH_FINGERS]={-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    int prevX[TOUCH_FINGERS]={},prevY[TOUCH_FINGERS]={};
    static int transformCoordinate(int value,int maximum) {
        if(value<0)value=0;if(value>=maximum)value=maximum-1;
        return static_cast<int>(static_cast<long long>(value)*kDigitizerAxisMax/(maximum-1));
    }
    // One finger set to the event driver. The touch thread (kits/sheng/TouchProbe.cpp) calls touchNotify after it publishes a frame; there is no timer
    // watching the seqlock any more (it woke the work loop every 8 ms for nothing).
    static void touchNotify(void *context) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::touchAction,self);
    }
    static IOReturn touchAction(OSObject *owner,void *,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->touchSend();
        return kIOReturnSuccess;
    }
    void touchSend() {
        NativeHidInput *self=this;
        if(!self->hasEventDriverCached())return;
        uint32_t before=native_touch_seq;
        if((before&1) || before==self->lastSeq)return;
        __asm__ volatile("dmb ish":::"memory");
        unsigned count=native_touch_count;if(count>TOUCH_FINGERS)count=TOUCH_FINGERS;
        int ids[TOUCH_FINGERS],xs[TOUCH_FINGERS],ys[TOUCH_FINGERS];
        for(unsigned i=0;i<count;++i){ids[i]=native_touch_ids[i];xs[i]=native_touch_xs[i];ys[i]=native_touch_ys[i];}
        __asm__ volatile("dmb ish":::"memory");
        if(native_touch_seq!=before)return;      // torn read: retry on the next tick
        self->lastSeq=before;
        if(self->touchMouseMode) {
            unsigned char mrep[6]={3,0,0,0,0,0};
            if(count>0) {
                const auto point=digitizerAxes(transformCoordinate(xs[0],30480),
                    transformCoordinate(ys[0],20320),self->displayMounting);
                self->lastMouseX=point.x;self->lastMouseY=point.y;self->mouseDown=true;
                mrep[1]=(count>=2)?0x02:0x01;
                mrep[2]=(unsigned char)point.x;mrep[3]=(unsigned char)(point.x>>8);
                mrep[4]=(unsigned char)point.y;mrep[5]=(unsigned char)(point.y>>8);
            } else if(self->mouseDown) {
                self->mouseDown=false;
                mrep[1]=0x00;
                mrep[2]=(unsigned char)self->lastMouseX;mrep[3]=(unsigned char)(self->lastMouseX>>8);
                mrep[4]=(unsigned char)self->lastMouseY;mrep[5]=(unsigned char)(self->lastMouseY>>8);
            } else {
                return;
            }
            IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(mrep,sizeof(mrep),kIODirectionNone);
            IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
            OSSafeReleaseNULL(buffer);
            native_hid_input_observed(6,result);
            native_touch_hid_reports=native_touch_hid_reports+1;
            return;
        }
        // Sizes follow the axis maxima of the touch core: 30480 long, 20320 short, mapped to the same 0..32767 range.
        unsigned char report[1+TOUCH_FINGERS*6+1]={3};
        unsigned slot=0;
        int nextIds[TOUCH_FINGERS],nextX[TOUCH_FINGERS],nextY[TOUCH_FINGERS];
        for(unsigned i=0;i<count && slot<TOUCH_FINGERS;++i,++slot) {
            const auto point=digitizerAxes(transformCoordinate(xs[i],30480),
                transformCoordinate(ys[i],20320),self->displayMounting);
            unsigned char *f=report+1+slot*6;
            f[0]=3;f[1]=(unsigned char)(ids[i]&0xff);f[2]=(unsigned char)point.x;f[3]=(unsigned char)(point.x>>8);
            f[4]=(unsigned char)point.y;f[5]=(unsigned char)(point.y>>8);   // tip, valid
            nextIds[slot]=ids[i];nextX[slot]=point.x;nextY[slot]=point.y;
        }
        const unsigned downCount=slot;
        if(downCount>=2)edge::native_touch_hid_multi[0]=edge::native_touch_hid_multi[0]+1;
        if(downCount>edge::native_touch_hid_multi[1])edge::native_touch_hid_multi[1]=downCount;
        // Identifiers that were down and are gone: tip up at the last known position. They are matched by identifier, not by slot:
        // the producer packs its fingers, so when one lifts the others move down a slot and a slot match would lift a finger still
        // down and leave the lifted one stuck.
        for(unsigned j=0;j<TOUCH_FINGERS;++j) {
            const int id=self->prevIds[j];
            if(id<0)continue;
            bool kept=false;
            for(unsigned i=0;i<downCount && !kept;++i)kept=(ids[i]&0xff)==(id&0xff);
            if(kept || slot>=TOUCH_FINGERS)continue;
            unsigned char *f=report+1+slot*6;
            f[0]=2;f[1]=(unsigned char)(id&0xff);   // tip up, valid
            f[2]=(unsigned char)self->prevX[j];f[3]=(unsigned char)(self->prevX[j]>>8);
            f[4]=(unsigned char)self->prevY[j];f[5]=(unsigned char)(self->prevY[j]>>8);
            ++slot;edge::native_touch_hid_multi[2]=edge::native_touch_hid_multi[2]+1;
        }
        for(unsigned j=0;j<TOUCH_FINGERS;++j) {
            self->prevIds[j]=j<downCount?nextIds[j]:-1;
            if(j<downCount){self->prevX[j]=nextX[j];self->prevY[j]=nextY[j];}
        }
        if(!slot)return;
        report[1+TOUCH_FINGERS*6]=(unsigned char)slot;
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(6,result);
        native_touch_hid_reports=native_touch_hid_reports+1;
    }
    // The button driver's thread calls buttonsNotify on every change of the pressed set.
    static void buttonsNotify(void *context,uint32_t mask) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::buttonsAction,self,reinterpret_cast<void *>(uintptr_t(mask)));
    }
    static IOReturn buttonsAction(OSObject *owner,void *mask,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->buttons=static_cast<uint8_t>(uintptr_t(mask)&0xe);
        if(self->buttonsOnly)self->buttonReportPending=true;
        self->sendButtons();
        return kIOReturnSuccess;
    }
    void sendButtons() {
        if(!hasEventDriverCached())return;
        unsigned char report[]={2,static_cast<unsigned char>((down?1:0)|buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        buttonReportPending=buttonsOnly && result!=kIOReturnSuccess;
        native_hid_input_observed(4,result);
    }
    bool hasEventDriverCached() {
        if(!eventDriverFound) {
            IORegistryEntry *driver=eventDriver(this,4,buttonsOnly);
            eventDriverFound=driver!=nullptr;
            if(driver && buttonsOnly)
                printf("UKE BTN: Consumer event service=%llu\n",driver->getRegistryEntryID());
            if(driver && (touchEnabled || touchOnly) && !touchMouseMode)edge::install(driver,digitizerAxesSwapped());
        }
        return eventDriverFound;
    }
    static bool hasEventDriver(IORegistryEntry *parent,unsigned depth) {return eventDriver(parent,depth)!=nullptr;}
    // The IOHIDEventDriver below this device, if one has attached.
    static IORegistryEntry *eventDriver(IORegistryEntry *parent,unsigned depth,bool consumer=false) {
        if(!depth)return nullptr;
        OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return nullptr;
        IORegistryEntry *found=nullptr;
        while(OSObject *child=it->getNextObject()) {
            IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
            if(!entry)continue;
            found=(entry->metaCast("IOHIDEventDriver") || (consumer && entry->metaCast("IOHIDEventService")))?
                entry:eventDriver(entry,depth-1,consumer);
            if(found)break;
        }
        it->release();return found;
    }
    static void tick(OSObject *owner,IOTimerEventSource *source) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return;
        if(self->penOnly){self->sendPen(self->penX,self->penY,false,false,0);return;}
        native_hid_live_checkpoint(self);
        if(self->touchOnly){source->setTimeoutMS(1000);return;}
        if(!self->down && !(self->buttonsOnly ? self->hasEventDriverCached() : hasEventDriver(self,4))) {
            native_hid_input_observed(3,0);
            source->setTimeoutMS(1000);
            return;
        }
        native_hid_input_observed(3,1);
        // Report the current state when a late event driver attaches, or when
        // the last report failed. Never replay edges from before attachment.
        if(self->buttonsOnly && self->buttonReportPending)self->sendButtons();
        if(!self->down && !native_hid_input_requested()) {source->setTimeoutMS(1000);return;}
        unsigned char report[]={2,static_cast<unsigned char>((self->down?0:1)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(self->down?5:4,result);
        // Always attempt release, even if down returned an error: input must
        // never be left pressed by an ambiguous report completion.
        if(!self->down) {self->down=true;source->setTimeoutMS(100);}
        else {self->down=false;source->setTimeoutMS(1000);}
    }
public:
    void setTouchOnly() {touchOnly=true;}
    void setButtonsOnly() {buttonsOnly=true;}
    void setPenOnly() {penOnly=true;}
    void setManagementUsage(uint32_t page, uint32_t usage) {managementPage=page; managementUsage=usage;}
    IOReturn reportPen(unsigned x,unsigned y,bool inRange,bool tipDown,unsigned pressure,int tiltX,int tiltY,uint64_t sampleTicks) {
        PenPosition position{x,y,pressure,inRange,tipDown,tiltX,tiltY,sampleTicks};
        return inputLoop->runAction(&NativeHidInput::penAction,this,&position);
    }
    uint64_t penSenderID() {
        if(auto *service=eventDriver(this,4,true)) {
            const uint64_t id=service->getRegistryEntryID();
            __atomic_store_n(&gNativePenSenderID,id,__ATOMIC_RELEASE);
            return id;
        }
        return 0;
    }
    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {return OSString::withCString(managementPage?"BluetoothLowEnergy":touchOnly||penOnly?"SPI":buttonsOnly?"SPMI":"Virtual");}
    OSString *newProductString() const override {return OSString::withCString(managementPage?"Apple Pencil Pro Management":penOnly?"Uke Pen Digitizer":touchOnly?"Offline touch digitizer":buttonsOnly?"Uke built-in buttons":"Offline HID input probe");}
    bool hapticsDisabled() {
        auto *service=eventDriver(this,4,true);
        OSObject *raw=service?service->copyProperty("HIDEventServiceProperties"):nullptr;
        auto *properties=OSDynamicCast(OSDictionary,raw);
        auto *disabled=properties?OSDynamicCast(OSBoolean,properties->getObject("HapticsDisabled")):nullptr;
        const bool result=disabled && disabled->isTrue();
        OSSafeReleaseNULL(raw);
        return result;
    }
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
    IOReturn setReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits options) override {
        if(managementPage!=0xff60 || managementUsage!=0x1005 || type!=kIOHIDReportTypeOutput)
            return IOHIDDevice::setReport(report,type,options);
        if(!report || !report->getLength() || report->getLength()>1024)return kIOReturnBadArgument;
        // AppleEmbeddedBluetoothHaptics has already applied its global
        // preference and passed a HapticsMessage through this interface.
        // Coalesce bursts into one P81c tick rather than replaying waveforms.
        queueNativePenHaptic();
        return kIOReturnSuccess;
    }
#endif
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        if(managementPage) {
            const unsigned char descriptor[] = {
                0x06, static_cast<unsigned char>(managementPage), static_cast<unsigned char>(managementPage >> 8),
                0x0a, static_cast<unsigned char>(managementUsage), static_cast<unsigned char>(managementUsage >> 8),
                0xa1, 0x01, 0x85, 0x01,
                0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x10,0x81,0x02,
                0x91,0x02,0xc0};
            *out=IOBufferMemoryDescriptor::withBytes(descriptor,sizeof(descriptor),kIODirectionNone);
            return *out?kIOReturnSuccess:kIOReturnNoMemory;
        }
        if(penOnly) {
            *out=IOBufferMemoryDescriptor::withBytes(penDescriptor,sizeof(penDescriptor),kIODirectionNone);
            return *out?kIOReturnSuccess:kIOReturnNoMemory;
        }
        if(buttonsOnly) {
            *out=IOBufferMemoryDescriptor::withBytes(buttonDescriptor,sizeof(buttonDescriptor),kIODirectionNone);
            return *out?kIOReturnSuccess:kIOReturnNoMemory;
        }
        const unsigned char *tdesc=touchMouseMode?touchMouseDescriptor:touchDescriptor;
        const size_t tsize=touchMouseMode?sizeof(touchMouseDescriptor):sizeof(touchDescriptor);
        unsigned char combined[sizeof(descriptor)+sizeof(touchDescriptor)];
        size_t size;
        if(touchOnly){size=tsize;memcpy(combined,tdesc,size);}
        else{
            size=sizeof(descriptor);memcpy(combined,descriptor,size);
            // Default: one device, keyboard collection first, digitizer/mouse second (the arrangement whose event driver
            // and user client attach on hardware); the separate digitizer device is the opt-in sheng-touch-split.
            if(touchEnabled){memcpy(combined+size,tdesc,tsize);size+=tsize;}
        }
        *out=IOBufferMemoryDescriptor::withBytes(combined,size,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        inputLoop=IOWorkLoop::workLoop();if(!inputLoop)return false;
        // Request the normal generic HID event personality for this owned
        // keyboard. This is a matching property, not a client entitlement.
        if(!setProperty("HIDDefaultBehavior",true))return false;
        if(penOnly || managementPage) {
            setProperty("VendorID", (unsigned long long)0x004c, 32);
            setProperty("VendorIDSource", (unsigned long long)1, 16);
            setProperty("ProductID", (unsigned long long)0x0452, 32);
            setProperty("VersionNumber", (unsigned long long)1, 32);
            setProperty("Manufacturer", "Apple");
        }
        if(managementPage) {
            // A management endpoint only owns its HID provider. The board
            // touch and button callbacks each have one hardware consumer.
            if(!IOHIDDevice::start(provider))return false;
            if(managementPage==0xff60 && managementUsage==0x1005)
                __atomic_store_n(&gNativePenHaptics,this,__ATOMIC_RELEASE);
            IOLog("UKE PEN management started registry=%llu usage=%x/%x\n",
                  getRegistryEntryID(),managementPage,managementUsage);
            return true;
        }
        unsigned touch=0,split=0;
        if(!PE_parse_boot_argn("touch-split",&split,sizeof(split)))
            PE_parse_boot_argn("sheng-touch-split",&split,sizeof(split));
        const bool haveTouchArg=!buttonsOnly && !penOnly &&
            (PE_parse_boot_argn("touch-hid",&touch,sizeof(touch)) ||
             PE_parse_boot_argn("sheng-touch-hid",&touch,sizeof(touch)));
        touchEnabled=haveTouchArg && (touch==1 || touch==2) && (touchOnly || split!=1);
        touchMouseMode=haveTouchArg && touch==2 && (touchOnly || split!=1);
        if(buttonsOnly){setProperty("Built-In",true);setProperty("UkePhysicalButtons",true);}
        // DigitizerCollectionDispatch: IOHIDEventDriver (setDigitizerProperties) reads it up the service plane and then sends each
        // report's fingers as one digitizer collection with a child per finger. Without it a touch screen gets one event per finger,
        // and backboardd takes each as the whole touch set, so no two fingers are ever down together for UIKit (no pinch, no
        // multi-finger or system gestures).
        // iPadOS's integrated dispatch expects the stylus transducer inside
        // its parent digitizer collection, as it does for touch contacts.
        if(touchOnly||touchEnabled||penOnly){
            IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
            OSData *mounting=chosen?OSDynamicCast(OSData,chosen->getProperty("display-rotation")):nullptr;
            if(mounting && mounting->getLength()==sizeof(displayMounting))
                memcpy(&displayMounting,mounting->getBytesNoCopy(),sizeof(displayMounting));
            OSSafeReleaseNULL(chosen);
            setProperty("Built-In",true);
            setProperty("DisplayIntegrated",true);
            if(!touchMouseMode && !setProperty("DigitizerCollectionDispatch",true) && penOnly)return false;
            if((touchOnly||touchEnabled) && !touchMouseMode) {
                // Match NativeLegacyDisplay::containerID() (FNV-1a of /chosen/unique-chip-id + "builtin-display-container")
                // so macOS WindowServer (WSHIDDisplayEventListener::handle_digitizer_added) binds this digitizer to the
                // built-in display via displayUUID / kUSBContainerID instead of ignoring touch-screen reports.
                uint64_t seed=0;
                if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
                    OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
                    if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
                    chosen->release();
                }
                static const char label[]="builtin-display-container";
                uint64_t h=0xcbf29ce484222325ull;
                for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
                uint8_t u[16];
                for(unsigned half=0;half<2;++half) {
                    for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
                    h=(h^half)*0x100000001b3ull;
                    for(unsigned i=0;i<8;++i)u[half*8+i]=(uint8_t)(h>>(8*i));
                }
                u[6]=(uint8_t)((u[6]&0x0f)|0x50);u[8]=(uint8_t)((u[8]&0x3f)|0x80);
                char uuidText[37];
                snprintf(uuidText,sizeof(uuidText),"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                         u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
                setProperty("displayUUID",uuidText);
                setProperty("kUSBContainerID",uuidText);
            }
        }
        if(penOnly) {
            publishPenPressureRange(this,1);
            setProperty("MaxHoverHeight",edge::kPenHoverHeight,32);
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
            // IOHIDEventService derives its primary usage from the interface's first usage pair.
            // Keep the Digitizer application and physical Stylus collections in the report descriptor.
            penInterfacePublish=watchPenPublication("IOHIDInterface",penInterfacePublished,this);
            penEventServicePublish=watchPenPublication("IOHIDEventService",penEventServicePublished,this);
            if(!penInterfacePublish || !penEventServicePublish)
                IOLog("UKE PEN incomplete hover publication notifications\n");
#endif
        }
        if(!IOHIDDevice::start(provider)) {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
            stopWatchingPenPublication();
#endif
            return false;
        }
        timer=IOTimerEventSource::timerEventSource(this,tick);
        if(!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(timer);
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
            stopWatchingPenPublication();
#endif
            IOHIDDevice::stop(provider);
            return false;
        }
        if(penOnly){
            __atomic_store_n(&gNativePenInRange,false,__ATOMIC_RELEASE);
            __atomic_store_n(&gNativePen,this,__ATOMIC_RELEASE);
            IOLog("UKE PEN built-in device started registry=%llu collection=1\n",getRegistryEntryID());
            return true;
        }
        if(touchOnly||touchEnabled) {
            if(&native_touch_set_sink){
                native_touch_set_sink(&NativeHidInput::touchNotify,this);
                IOLog("UKE INPUT touch callback owner=%llu\n",getRegistryEntryID());
            }
        }
        if(!touchOnly && &native_buttons_set_sink){
            native_buttons_set_sink(&NativeHidInput::buttonsNotify,this);
            IOLog("UKE INPUT button callback owner=%llu\n",getRegistryEntryID());
        }
        setProperty("OfflineInputProbe",true);
        native_hid_input_observed(2,0);
        timer->setTimeoutMS(1000);return true;
    }
    void stop(IOService *provider) override {
        if(managementPage){
            if(managementPage==0xff60 && managementUsage==0x1005){
                __atomic_store_n(&gNativePenHaptics,nullptr,__ATOMIC_RELEASE);
                __atomic_store_n(&gNativePenHapticDeadline,0,__ATOMIC_RELEASE);
            }
            IOHIDDevice::stop(provider);
            return;
        }
        if(penOnly){
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
            stopWatchingPenPublication();
#endif
            __atomic_store_n(&gNativePenSenderID,0,__ATOMIC_RELEASE);
            __atomic_store_n(&gNativePenInRange,false,__ATOMIC_RELEASE);
            __atomic_store_n(&gNativePen,nullptr,__ATOMIC_RELEASE);
        }
        if((touchOnly||touchEnabled) && &native_touch_set_sink)native_touch_set_sink(nullptr,nullptr);
        if(!touchOnly && !penOnly && &native_buttons_set_sink)native_buttons_set_sink(nullptr,nullptr);
        if(timer){timer->cancelTimeout();inputLoop->removeEventSource(timer);OSSafeReleaseNULL(timer);}
        IOHIDDevice::stop(provider);
    }
    void free() override {OSSafeReleaseNULL(inputLoop);IOHIDDevice::free();}
};
OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)
extern "C" IOService *native_hid_input_allocate(void) {return new NativeHidInput;}
extern "C" IOService *native_hid_touch_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setTouchOnly();return device;}
extern "C" IOService *native_hid_buttons_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setButtonsOnly();return device;}
extern "C" IOService *native_hid_pen_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setPenOnly();return device;}
extern "C" IOService *native_hid_pen_management_allocate(uint32_t page,uint32_t usage) {
    NativeHidInput *device=new NativeHidInput;
    if(device)device->setManagementUsage(page,usage);
    return device;
}
extern "C" int native_hid_pen_hover(unsigned x,unsigned y,bool inRange,bool tipDown,unsigned pressure,int tiltX,int tiltY,
                                   uint64_t sampleTicks) {
    auto *device=__atomic_load_n(&gNativePen,__ATOMIC_ACQUIRE);
    return device?device->reportPen(x,y,inRange,tipDown,pressure,tiltX,tiltY,sampleTicks):kIOReturnNotReady;
}
extern "C" uint64_t native_hid_pen_sender_id() {
    const uint64_t id=__atomic_load_n(&gNativePenSenderID,__ATOMIC_ACQUIRE);
    if(id)return id;
    auto *device=__atomic_load_n(&gNativePen,__ATOMIC_ACQUIRE);
    return device?device->penSenderID():0;
}
extern "C" bool native_hid_pen_in_range() {
    return __atomic_load_n(&gNativePenInRange,__ATOMIC_ACQUIRE);
}
extern "C" bool native_hid_pen_take_haptic() {
    const uint64_t deadline=__atomic_exchange_n(&gNativePenHapticDeadline,0,__ATOMIC_ACQ_REL);
    return deadline && mach_continuous_time()<deadline;
}
extern "C" void native_hid_pen_request_tap_haptic() {
    auto *device=__atomic_load_n(&gNativePenHaptics,__ATOMIC_ACQUIRE);
    if(device && !device->hapticsDisabled())queueNativePenHaptic();
}
