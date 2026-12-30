// SPDX-License-Identifier: BSD-2-Clause-Patent
// Explicit offline keyboard/consumer input source. Uses the unchanged original
// HID parser and event dispatch; no user-client entitlement is substituted.
//
// NativeHidInput.cpp of ShengHidInput (BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors), for the RK3588 EVB10 (2026-10-28):
//  - the finger set comes from package/Evb10Touch, which already scales to panel pixels (0..1079 x 0..1919), so the two axis maxima
//    below are the panel's and the edge band is 24 panel pixels (12 pt at the 540 x 960 pt the display runs at);
//  - this board has no hardware buttons driver, so the weak button sink is gone (nothing else of the class or its vtable changed:
//    scripts/build-evb10-hid.py audits the same ten overridden slots).
#include "OriginalHidDeviceABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSSerialize.h>
extern "C" uint32_t evb10_fb_w,evb10_fb_h;   // the kernel's own frame buffer (0 without one), xnu-patches/userland-mounts
extern "C" void native_hid_input_observed(unsigned,int);
extern "C" void native_hid_live_checkpoint(IOService *);
extern "C" bool native_hid_input_requested(void);
extern "C" void native_touch_set_sink(void (*)(void *), void *);   // package/FydetabPower
extern "C" void native_buttons_set_sink(void (*)(void *, uint32_t), void *);   // package/FydetabPower (SARADC Vol+/Vol- + Hall lid)
extern "C" void native_accel_set_sink(void (*)(void *), void *);   // package/FydetabPower (I2C3 LIS2DW12)
extern "C" void fydetab_vop_console_toggle(void) __attribute__((weak_import));
extern "C" volatile uint32_t native_lid_closed __attribute__((weak_import));
// The touch digitizer & accelerometer fed by FydetabPower: published with seqlocks.
extern "C" {
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
extern volatile uint32_t native_accel_seq, native_accel_hid_reports;
extern volatile int16_t native_accel_x, native_accel_y, native_accel_z;
// package/Opi5Usb: boot-protocol HID mailbox (weak when USB is not linked).
extern volatile uint32_t native_usb_hid_reports __attribute__((weak_import));
extern volatile uint32_t native_usb_kbd_seq __attribute__((weak_import));
extern volatile uint8_t native_usb_kbd[8] __attribute__((weak_import));
extern volatile uint32_t native_usb_mouse_seq __attribute__((weak_import));
extern volatile uint8_t native_usb_mouse[4] __attribute__((weak_import));
extern volatile int32_t native_usb_mouse_dx __attribute__((weak_import));
extern volatile int32_t native_usb_mouse_dy __attribute__((weak_import));
extern volatile int32_t native_usb_mouse_wheel __attribute__((weak_import));
extern volatile uint32_t native_usb_consumer_seq __attribute__((weak_import));
extern volatile uint8_t native_usb_consumer_bits __attribute__((weak_import));
extern volatile uint32_t native_usb_mouse_head __attribute__((weak_import));
extern volatile uint32_t native_usb_mouse_tail __attribute__((weak_import));
extern volatile uint32_t native_usb_mouse_ring[64] __attribute__((weak_import));
extern volatile uint32_t native_usb_mouse_drops __attribute__((weak_import));
}
// Keyboard Application collection ensures the original generic keyboard
// personality can match. Report 2 carries the Consumer buttons:
//   bit 0 = Menu (Home, 0x0C:0x40)
//   bit 1 = Power (0x0C:0x30)
//   bit 2 = Volume Increment (0x0C:0xE9)
//   bit 3 = Volume Decrement (0x0C:0xEA)
//   bit 4 = Smart Cover Hall-Effect Sensor (0xFF09:0x0001, whitelisted via BlessedUsagePairs)
// Report 1 is an ordinary boot keyboard report.
static const unsigned char descriptor[]={
    0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,
    0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x08,0x81,0x02,
    0x75,0x08,0x95,0x01,0x81,0x03,
    0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,
    0x75,0x08,0x95,0x06,0x81,0x00,
    0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,
    0x06,0x09,0xff,0x09,0x01,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02,
    0x75,0x03,0x95,0x01,0x81,0x03,0xc0
};
// The USB mouse (package/Opi5Usb) is a device of its own, as it is on hardware: backboardd and the HID event system tell a pointing
// device by the primary usage of the service (Generic Desktop / Mouse), and a mouse collection behind the keyboard's would make the
// service a keyboard. Report 4: three buttons, X, Y, wheel (relative, one byte each), the layout of a boot mouse report plus the wheel.
//
// The original kernel has no event driver personality for a pointer: a Mouse collection matches only the DriverKit
// AppleUserHIDEventDriver (IOProbeScore 0x4b1, IOUserClass of AppleUserHIDDrivers.dext), which then waits 120 s for a dext process that
// driverkitd never starts ("DK: ... user server timeout"): the reports were accepted by handleReport and no event ever came out (board,
// 2026-11-05). evb10_hid_input_start adds a personality of the original IOHIDEventDriver (kernel) for USB pointers with a higher score.
static const unsigned char mouseDescriptor[]={
    0x05,0x01,0x09,0x02,0xa1,0x01,0x85,0x04,
    0x09,0x01,0xa1,0x00,
    0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,0x95,0x03,0x75,0x01,0x81,0x02,
    0x95,0x01,0x75,0x05,0x81,0x03,
    0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x03,0x81,0x06,
    0xc0,0xc0
};
// Report 3: ten-finger Touch Screen collection (Tip Switch, Touch Valid, Contact Identifier, X, Y per finger, then Contact Count).
// Touch Valid (0x47) is the finger confidence: IOHIDEventDriver turns a finger transducer whose value is 0 into a hand (palm), which
// multi-finger and system edge gestures ignore, so every finger, down or lifting, sends 1.
// Coordinates are normalised to 0..32767 on both axes here, from the panel pixels the producer publishes.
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
#define TOUCH_FINGERS 10
// Report 5: Built-in 3-Axis Accelerometer for locationd (CLAccelerometer -> CoreMotion -> CMDeviceOrientationManager)
// and backboardd (BKOrientationManager / BKAccelerometerInterface).
// Top-level Application Collection uses Apple Vendor Page 0xFF00 / Usage 0x0003 so IOHIDInterface/IOHIDEventDriver
// natively publish PrimaryUsagePage=0xFF00, PrimaryUsage=0x0003 for locationd & backboardd matching, while the three
// input elements use HID Sensor Page 0x20 usages 0x0453/0x0454/0x0455 which IOHIDEventDriver::parseAccelElements +
// handleAccelReport natively parse via getScaledFixedValue(kIOHIDValueScaleTypeExponent=2) into kIOHIDEventTypeAccelerometer (13).
// Logical/Physical [-20000..+20000] with UnitExponent -4 (0x0C) scales 10000 -> +0x00010000 (+1.0000 g IOFixed) bit-exact.
static const unsigned char accelDescriptor[]={
    0x06,0x00,0xff,          // Usage Page (Vendor Defined 0xFF00)
    0x09,0x03,               // Usage (0x03 = Built-in Accelerometer)
    0xa1,0x01,               // Collection (Application)
    0x85,0x05,               //   Report ID (5)
    0x05,0x20,               //   Usage Page (Sensors = 0x20)
    0x0a,0x53,0x04,          //   Usage (0x0453 = Acceleration Axis X)
    0x0a,0x54,0x04,          //   Usage (0x0454 = Acceleration Axis Y)
    0x0a,0x55,0x04,          //   Usage (0x0455 = Acceleration Axis Z)
    0x16,0xe0,0xb1,          //   Logical Minimum (-20000)
    0x26,0x20,0x4e,          //   Logical Maximum (+20000)
    0x36,0xe0,0xb1,          //   Physical Minimum (-20000)
    0x46,0x20,0x4e,          //   Physical Maximum (+20000)
    0x55,0x0c,               //   Unit Exponent (-4 -> divide by 10000)
    0x75,0x10,               //   Report Size (16)
    0x95,0x03,               //   Report Count (3)
    0x81,0x02,               //   Input (Data, Var, Abs)
    0xc0                     // End Collection
};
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
enum {kSlots=256,kDispatch=198,kGetType=18,kGetInteger=23,kSetInteger=24,kGetFixed=25,kContacts=256};
enum : uint32_t {kPointer=17,kPointerX=0x110000,kAccel=13,kAccelX=0xD0000,kDigitizer=11,kX=0xB0000,kY=0xB0001,kIndex=0xB0005,kMask=0xB0007,kTouch=0xB0009,kMaskTouch=2,kFromEdgeTip=0x800};
// 64 of the Fydetab Duo panel's 1600 x 2560 pixels (32 pt / ~6.5 mm strip on 12.35" 250 ppi glass), in normalised IOFixed coordinates.
static const int32_t kEdgeX=64*65536/1600,kEdgeY=64*65536/2560;
static uintptr_t originalDispatch;
static bool fromEdge[kContacts];
// Events the event drivers handed to dispatchEvent, by IOHIDEvent type (Keyboard 3, Digitizer 11, Accel 13, Pointer 17, Scroll 6, ...), all devices.
extern "C" {volatile uint32_t native_hid_dispatch_types[32];}
extern "C" {volatile uint32_t native_hid_pointer_samples;volatile int32_t native_hid_pointer_sample[8][4];}
extern "C" {volatile uint32_t native_hid_accel_samples;volatile int32_t native_hid_accel_sample[3];}
extern "C" {volatile uint32_t native_touch_edge_stats[4];}   // [0] installed, [1] contacts begun, [2] of them at an edge, [3] skipped events
// [0] reports with two or more fingers down, [1] the most fingers down in one report, [2] tip-up entries sent for vanished fingers
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
template <typename R,typename... A> static R call(void *object,unsigned slot,A... args) {
    return reinterpret_cast<R (*)(void *,A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object,args...);
}
// One finger event; true when it now carries the bit.
static bool mark(void *child) {
    if(call<uint32_t,IOOptionBits>(child,kGetType,0)!=kDigitizer)return false;   // the scan-time vendor child
    const uint32_t index=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kIndex,0);
    if(index>=kContacts) {native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;return false;}
    const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kMask,0);
    const bool touch=call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kTouch,0)!=0;
    if((mask&kMaskTouch) && touch) {   // the contact begins: its position now decides
        const int32_t x=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kX,0),y=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kY,0);
        fromEdge[index]=x<kEdgeX || x>65536-kEdgeX || y<kEdgeY || y>65536-kEdgeY;
        native_touch_edge_stats[1]=native_touch_edge_stats[1]+1;
        if(fromEdge[index])native_touch_edge_stats[2]=native_touch_edge_stats[2]+1;
    }
    const bool edged=fromEdge[index];
    if(edged)call<void,uint32_t,int32_t,IOOptionBits>(child,kSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
    if(!touch && (mask&kMaskTouch))fromEdge[index]=false;   // the lift keeps the bit; the next contact with this index starts fresh
    return edged;
}
static void dispatch(IOService *self,OSObject *event,IOOptionBits options) {
    if(event) {
        const uint32_t type=call<uint32_t,IOOptionBits>(event,kGetType,0);
        native_hid_dispatch_types[type&31]=native_hid_dispatch_types[type&31]+1;
        if(type==kPointer) {   // the latest Pointer events (a ring of eight): X, Y, Z (IOFixed) and the button mask
            const unsigned i=native_hid_pointer_samples&7;
            native_hid_pointer_sample[i][0]=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kPointerX,0);
            native_hid_pointer_sample[i][1]=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kPointerX+1,0);
            native_hid_pointer_sample[i][2]=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kPointerX+2,0);
            native_hid_pointer_sample[i][3]=call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kPointerX+3,0);
            native_hid_pointer_samples=native_hid_pointer_samples+1;
        } else if(type==kAccel) {   // latest Accelerometer event (IOFixed 16.16 in g's)
            native_hid_accel_sample[0]=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kAccelX,0);
            native_hid_accel_sample[1]=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kAccelX+1,0);
            native_hid_accel_sample[2]=call<int32_t,uint32_t,IOOptionBits>(event,kGetFixed,kAccelX+2,0);
            native_hid_accel_samples=native_hid_accel_samples+1;
        }
    }
    if(event && call<uint32_t,IOOptionBits>(event,kGetType,0)==kDigitizer) {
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
                const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kMask,0);
                call<void,uint32_t,int32_t,IOOptionBits>(event,kSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
            }
        } else if(!children) mark(event);   // one transducer dispatched on its own
    }
    reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(originalDispatch)(self,event,options);
}
// This device's own event driver gets the wrapped copy; any other driver keeps the original table.
static void install(IORegistryEntry *driver) {
    if(!driver)return;
    uintptr_t *table=*reinterpret_cast<uintptr_t **>(driver);
    if(table[kDispatch]==(uintptr_t)&dispatch)return;   // this object already has a copy
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,table,kSlots*sizeof(uintptr_t));
    if(!originalDispatch)originalDispatch=copy[kDispatch];   // one class for every event driver here: the first object's slot is everyone's
    copy[kDispatch]=(uintptr_t)&dispatch;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<uintptr_t **>(driver)=copy;
    native_touch_edge_stats[0]=1;
}
}  // namespace edge
class NativeHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(NativeHidInput)
    IOWorkLoop *inputLoop=nullptr;
    IOTimerEventSource *timer=nullptr;
    bool down=false;
    uint8_t buttons=0;   // report 2 bits held by the hardware buttons
    bool touchEnabled=false;
    // The digitizer is a separate service from the keyboard: backboardd matches digitizers by primary usage page/usage
    // (Digitizer/Touch Screen) and the Built-In flag, which a combined keyboard-first descriptor would not provide.
    bool touchOnly=false;
    bool mouseOnly=false;
    bool accelOnly=false;
    bool eventDriverFound=false;
    bool propertiesDumped=false;
    uint32_t ticks=0,mouseReports=0,mouseLogged=0;
    uint32_t lastAccelSeq=0,accelLogged=0;
    uint32_t accelLastChildren=0xffffffffu;
    // native_hid_live_checkpoint walks two levels of the service plane under the registry lock; the 8 ms keyboard/touch/mouse ticks
    // used to run it 375 times a second. Its work is one-shot property publishing, so once a second (its documented cadence) is enough.
    uint64_t checkpointAt=0;
    // opi5-mouse-demo=SECS: when the kernel has been up SECS seconds this device sends its own square walk (and opi5-mouse-click=1 a button press at each corner, 2 a long press after each lap, 3 a drag: the button held all the way round),
    // so a pointer can be looked for on the screen without a person at the mouse. 0 = off.
    uint32_t demoSecs=0,demoClick=0,demoWheel=0,demoStartTick=0,lastChildren=0xffffffff;
    bool demoStarted=false;   // opi5-mouse-wheel=1 (with the demo): no walk, a burst of 30 wheel counts every 2.5 s, four bursts one way then four the other; =2: a count every tick, 10 s one way, 10 s the other, the pointer jiggling; =3: the same with the pointer walking its square; =4: the pointer goes to the left edge and then +4 a tick for 100 ticks, the wheel from tick 300; =5: to the bottom left (the bottom edge takes iPadOS Home), up and right, a click, then the wheel in growing blocks.
    // These injected wheel counts become Scroll events (type 6, counted below) but moved nothing on the screen in the runs wh1..wh10 (2026-11-06); the person at the board said the real wheel works with this kernel, so the injected ones only show the kernel half of the path.
    IORegistryEntry *driverEntry=nullptr;
    uint32_t realReports=0,realMoves=0,sumDx=0,sumDy=0;   // what the USB mouse sent, as handed to the event driver
    unsigned char lastRaw[4]={};
    IOReturn lastMouseResult=0;
    uint32_t lastSeq=0;
    uint32_t lastUsbKbdSeq=0,lastUsbMouseSeq=0,lastUsbConsumerSeq=0;
    uint8_t lastConsumer=0;
    bool folioMuted=false;
    bool kbdHomeHeld=false;
    bool kbdConsoleKeyHeld=false;
    // Fingers sent as down in the previous report; a vanished identifier gets one explicit tip-up report.
    int prevIds[TOUCH_FINGERS]={-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    int prevX[TOUCH_FINGERS]={},prevY[TOUCH_FINGERS]={};
    static bool lidMuted() {
        return (&native_lid_closed != nullptr) && (__atomic_load_n(&native_lid_closed, __ATOMIC_ACQUIRE) != 0u);
    }
    void usbHidFlush() {
        if(mouseOnly){mouseFlush();return;}
        if(touchOnly || accelOnly)return;
        if(!hasEventDriverCached())return;
        const bool muted=lidMuted();
        bool consumerChanged=false;
        if(muted!=folioMuted) {
            folioMuted=muted;
            if(muted) {
                // A release under the cover is otherwise discarded, leaving
                // keys/modifiers held after opening.
                kbdHomeHeld=kbdConsoleKeyHeld=false;
                unsigned char release[9]={1};
                IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(release,sizeof(release),kIODirectionNone);
                if(buffer)handleReport(buffer,0,0);
                OSSafeReleaseNULL(buffer);
                consumerChanged=true;
            }
        }
        if(&native_usb_kbd_seq) {
            const uint32_t kseq=native_usb_kbd_seq;
            if(kseq!=lastUsbKbdSeq) {
                lastUsbKbdSeq=kseq;
                if(!muted) {
                    unsigned char report[9]={1};
                    const uint8_t mod=native_usb_kbd[0];
                    report[1]=mod;
                    report[2]=native_usb_kbd[1];
                    bool homeNow=false;
                    bool consoleKeyNow=false;
                    const bool guiHeld=(mod&0x88)!=0;
                    const bool ctrlHeld=(mod&0x11)!=0;
                    const bool altHeld=(mod&0x44)!=0;
                    unsigned outIdx=0;
                    for(unsigned i=2;i<8;++i) {
                        const uint8_t key=native_usb_kbd[i];
                        // Map F11 (physically labeled "home" on Fydetab Duo folio), HID Home (0x4A),
                        // or Cmd/Super+H to iPadOS hardware Consumer Menu (Home button, Report 2 bit 0).
                        if(key==0x44 || key==0x4a) {
                            homeNow=true;
                            continue;
                        }
                        // Map F12 (0x45), PrtScr (0x46), or Ctrl+Alt+L (0x0F) to live console overlay toggle (only active in GUI + Log mode).
                        if(key==0x45 || key==0x46 || (ctrlHeld && altHeld && key==0x0f)) {
                            consoleKeyNow=true;
                            continue;
                        }
                        if(guiHeld && key==0x0b) {
                            homeNow=true;
                        }
                        report[3+outIdx++]=key;
                    }
                    if(consoleKeyNow && !kbdConsoleKeyHeld) {
                        if(&fydetab_vop_console_toggle)fydetab_vop_console_toggle();
                    }
                    kbdConsoleKeyHeld=consoleKeyNow;
                    if(homeNow!=kbdHomeHeld) {
                        kbdHomeHeld=homeNow;
                        consumerChanged=true;
                    }
                    IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
                    IOReturn result=buffer?handleReport(buffer,0,0):kIOReturnNoMemory;
                    OSSafeReleaseNULL(buffer);
                    native_hid_input_observed(7,result);
                }
            }
        }
        uint8_t usbCons=0;
        if(&native_usb_consumer_seq && &native_usb_consumer_bits) {
            const uint32_t cseq=native_usb_consumer_seq;
            usbCons=muted?0u:(native_usb_consumer_bits&0x0f);
            if(cseq!=lastUsbConsumerSeq) {
                lastUsbConsumerSeq=cseq;
                if(!muted)consumerChanged=true;
            }
        }
        if(consumerChanged || (buttons != (lastConsumer & 0x1eu))) {
            emitConsumerReport(usbCons,false);
        }
    }
    IOReturn emitConsumerReport(uint8_t usbCons,bool fromButtons) {
        const uint8_t cbits=static_cast<uint8_t>((usbCons&0x0f)|((kbdHomeHeld && !lidMuted())?1u:0u)|(down?1u:0u)|buttons);
        if(cbits==lastConsumer)return kIOReturnSuccess;
        unsigned char crep[]={2,cbits};
        IOBufferMemoryDescriptor *cbuf=IOBufferMemoryDescriptor::withBytes(crep,sizeof(crep),kIODirectionNone);
        IOReturn cres=cbuf?handleReport(cbuf,0,0):kIOReturnNoMemory;
        OSSafeReleaseNULL(cbuf);
        if(cres==kIOReturnSuccess)lastConsumer=cbits;
        native_hid_input_observed(4,cres);
        if(fromButtons) {
            static unsigned btnLog=0;
            if(btnLog++<16)IOLog("fydetab: hid: buttons mask=0x%x cbits=0x%x res=0x%x\n",buttons,cbits,(unsigned)cres);
        }
        return cres;
    }
    // The mouse device: report 4 (buttons, dx, dy, wheel) for every report the USB driver published.
    void mouseFlush() {
        if(!&native_usb_mouse_seq || !hasEventDriverCached())return;
        // When auto-rotation is enabled (fydetab-accel=1, default), iPadOS rotates the UI to match the physical
        // orientation and backboardd already maps mouse (dx, dy) into the active UI orientation, so mouseRot=0.
        // Only when fydetab-accel=0 (portrait-locked) do we fall back to the legacy 90 deg rotation workaround.
        // Always overridable with boot-arg fydetab-mouse-rot=0|90|180|270.
        static int mouseRot=-1;
        if(mouseRot<0){
            unsigned accelOn=1;PE_parse_boot_argn("fydetab-accel",&accelOn,sizeof(accelOn));
            unsigned v=accelOn?0u:90u;
            PE_parse_boot_argn("fydetab-mouse-rot",&v,sizeof(v));
            mouseRot=int(v);
        }
        auto neg8=[](int v)->signed char {int r=-v;return (signed char)(r>127?127:(r<-127?-127:r));};
        const bool muted=lidMuted();
        auto emitOne=[&](uint8_t btn,signed char rawDx,signed char rawDy,signed char wheel) {
            if(muted) {
                if(!(lastRaw[0]&7u))return;
                btn=0;
                rawDx=rawDy=wheel=0;
            }
            signed char dx=rawDx,dy=rawDy;
            if(mouseRot==90){dx=neg8(rawDy);dy=rawDx;}
            else if(mouseRot==270){dx=rawDy;dy=neg8(rawDx);}
            else if(mouseRot==180){dx=neg8(rawDx);dy=neg8(rawDy);}
            unsigned char report[5]={4,btn,(unsigned char)dx,(unsigned char)dy,(unsigned char)wheel};
            ++realReports;if(dx||dy)++realMoves;
            sumDx+=dx<0?-dx:dx;sumDy+=dy<0?-dy:dy;
            lastRaw[0]=btn;lastRaw[1]=(unsigned char)rawDx;lastRaw[2]=(unsigned char)rawDy;lastRaw[3]=(unsigned char)wheel;
            IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
            lastMouseResult=buffer?handleReport(buffer,0,0):kIOReturnNoMemory;
            OSSafeReleaseNULL(buffer);
            ++mouseReports;
            native_hid_input_observed(7,lastMouseResult);
        };
        if(muted && !folioMuted)emitOne(0,0,0,0);
        folioMuted=muted;
        if(&native_usb_mouse_head && &native_usb_mouse_tail && &native_usb_mouse_ring) {
            // Drain the SPSC mouse event ring in FIFO order so fast click press/release edges within an
            // 8 ms tick are never coalesced or dropped.
            unsigned drained=0;
            while(drained<64) {
                const uint32_t tail=__atomic_load_n(&native_usb_mouse_tail,__ATOMIC_RELAXED);
                const uint32_t head=__atomic_load_n(&native_usb_mouse_head,__ATOMIC_ACQUIRE);
                if(tail==head)break;
                const uint32_t packed=native_usb_mouse_ring[tail&63u];
                __atomic_store_n(&native_usb_mouse_tail,tail+1u,__ATOMIC_RELEASE);
                const uint8_t btn=(uint8_t)(packed&0x07u);
                const signed char rawDx=(signed char)(uint8_t)((packed>>8)&0xffu);
                const signed char rawDy=(signed char)(uint8_t)((packed>>16)&0xffu);
                const signed char wheel=(signed char)(uint8_t)((packed>>24)&0xffu);
                emitOne(btn,rawDx,rawDy,wheel);
                ++drained;
            }
            if(drained) {
                lastUsbMouseSeq=native_usb_mouse_seq;
                __atomic_store_n(&native_usb_mouse_dx,0,__ATOMIC_RELAXED);
                __atomic_store_n(&native_usb_mouse_dy,0,__ATOMIC_RELAXED);
                __atomic_store_n(&native_usb_mouse_wheel,0,__ATOMIC_RELAXED);
            }
        } else {
            const uint32_t mseq=native_usb_mouse_seq;
            auto take=[](volatile int32_t *total)->signed char {
                const int32_t value=__atomic_load_n(total,__ATOMIC_RELAXED);
                const int32_t part=value>127?127:(value<-127?-127:value);
                if(part)__atomic_fetch_sub(total,part,__ATOMIC_RELAXED);
                return (signed char)part;
            };
            const signed char rawDx=take(&native_usb_mouse_dx),rawDy=take(&native_usb_mouse_dy),wheel=take(&native_usb_mouse_wheel);
            if(mseq!=lastUsbMouseSeq || rawDx || rawDy || wheel) {
                lastUsbMouseSeq=mseq;
                emitOne(native_usb_mouse[0],rawDx,rawDy,wheel);
            }
        }
        if(demoSecs && !demoStarted) {   // the demo starts when the kernel has been up demoSecs seconds (the ticks only begin when the event driver is found, which is later)
            uint64_t ns=0;
            absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
            if(ns>=(uint64_t)demoSecs*1000000000ull){demoStarted=true;demoStartTick=ticks;IOLog("opi5: hid: mouse: demo starts (up %llu s, wheel mode %u)\n",(unsigned long long)(ns/1000000000ull),demoWheel);}
        }
        if(demoStarted) {   // one 8 ms tick = one report; 80 ticks a side, 6 counts a tick
            const uint32_t t=ticks-demoStartTick;
            const signed char step=6;
            signed char dx=0,dy=0;
            // opi5-mouse-click=2: after every lap of the square the button is held down 150 ticks (1.2 s) without moving, a long press
            const uint32_t cycle=demoClick==2?470:320,c=t%cycle;
            unsigned char buttons=0;
            if(c<320){
                switch((c/80)&3){case 0:dx=step;break;case 1:dy=step;break;case 2:dx=-step;break;default:dy=-step;break;}
                buttons=demoClick==3?1:(demoClick==1 && (c%80)>=70)?1:0;   // 1: pressed for the last 80 ms of every side; 3: held down the whole walk (a drag)
            }else buttons=1;
            signed char wheel=0;
            if(demoWheel){   // 30 counts in 240 ms, then nothing for 2.26 s: four bursts one way (9.9 s), four the other
                // The pointer needs a position before a scroll goes anywhere (backboardd routes it by where the pointer is): a nudge of 2 counts before each burst, back after it.
                if(demoWheel!=3)dx=dy=0;
                buttons=0;
                if(demoWheel==4){   // 4: to the left edge (the screen clamps it; not the corner: the top left one opens the Notification Center), then 100 ticks of +4 to the right (about 450 px), and the wheel runs (10 s one way, 10 s the other)
                    if(t<60)dx=-127;
                    else if(t<160)dx=4;
                    if(t>=300)wheel=(((t-300)/1250)&1)?-1:1;
                }else if(demoWheel==5){   // 5: to the bottom left, then up and right (+4,-4) 85 ticks (about 390 px each way: the Notifications row of the Settings sidebar), a click of 80 ms there at tick 260,
                    // and from tick 300 the wheel in blocks of 500 ticks (4 s) that grow: +1, -2, +4, -8, +16, -32 counts a tick (a threshold or a rounding in the scroll path would show as the first block that scrolls)
                    if(t<60)dx=-127;
                    else if(t<120)dy=127;
                    else if(t<205){dx=4;dy=-4;}
                    if(t>=260 && t<270)buttons=1;
                    if(t>=300){const uint32_t b=(t-300)/500;if(b<6){const int m=1<<b;wheel=(signed char)((b&1)?-m:m);}}
                }else if(demoWheel==2 || demoWheel==3){   // continuous: one count a tick for 10 s one way, 10 s the other; 2: the pointer jiggles a count to and fro, 3: it walks the square
                    wheel=((t/1250)&1)?-1:1;
                    if(demoWheel==2)dx=(t&1)?1:-1;
                }else{
                    const uint32_t p=t%310;
                    if(p==0)dx=2;
                    else if(p==40)dx=-2;
                    if(p>=5 && p<35)wheel=((t/1240)&1)?-1:1;
                }
            }
            unsigned char report[5]={4,buttons,(unsigned char)dx,(unsigned char)dy,(unsigned char)wheel};
            IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
            lastMouseResult=buffer?handleReport(buffer,0,0):kIOReturnNoMemory;
            OSSafeReleaseNULL(buffer);
            ++mouseReports;
        }
        // About every five seconds while the mouse is moving: what became of the reports (a result that is not 0, and which events the
        // event driver dispatched: Pointer is 17, Scroll 6, Button 2).
        if(++ticks%625==0 && mouseReports!=mouseLogged) {
            mouseLogged=mouseReports;
            char types[160];unsigned n=0;
            for(unsigned t=0;t<32 && n<sizeof(types)-12;++t)if(edge::native_hid_dispatch_types[t])n+=snprintf(types+n,sizeof(types)-n," %u=%u",t,edge::native_hid_dispatch_types[t]);
            types[n]=0;
            IOLog("opi5: hid: mouse: %u reports to handleReport, last result 0x%x, dispatched events by type:%s\n",mouseReports,(unsigned)lastMouseResult,n?types:" none");
            IOLog("opi5: hid: mouse: USB reports handed on %u, with motion %u, sum |dx| %u |dy| %u, newest raw %02x %02x %02x %02x\n",
                  realReports,realMoves,sumDx,sumDy,lastRaw[0],lastRaw[1],lastRaw[2],lastRaw[3]);
            const uint32_t count=edge::native_hid_pointer_samples;
            for(unsigned k=0;k<3 && k<count;++k) {   // the newest three Pointer events: x y z (16.16) and the button mask
                const unsigned i=(count-1-k)&7;
                IOLog("opi5: hid: mouse: pointer event %u: x %d y %d z %d buttons 0x%x\n",count-1-k,(int)edge::native_hid_pointer_sample[i][0],
                      (int)edge::native_hid_pointer_sample[i][1],(int)edge::native_hid_pointer_sample[i][2],(unsigned)edge::native_hid_pointer_sample[i][3]);
            }
            if(driverEntry) {   // what is attached to the event service now (backboardd's user client appears only after it starts)
                uint32_t children=0;
                if(OSIterator *it=driverEntry->getChildIterator(gIOServicePlane)) {while(it->getNextObject())++children;it->release();}
                if(children!=lastChildren) {
                    lastChildren=children;
                    IOLog("opi5: hid: mouse: the event driver has %u child(ren) now\n",children);
                    describeTree(driverEntry,3);
                }
            }
        }
    }
    // What is under this device in the service plane, once: the class of every child down to depth 5 (and the class a DriverKit
    // personality names, IOUserClass), and the few properties of the event service that backboardd classifies it by.
    static void printValue(OSObject *value,char *out,size_t size) {
        out[0]=0;
        if(OSNumber *number=OSDynamicCast(OSNumber,value))snprintf(out,size,"0x%llx",(unsigned long long)number->unsigned64BitValue());
        else if(OSString *string=OSDynamicCast(OSString,value))snprintf(out,size,"%s",string->getCStringNoCopy());
        else if(OSBoolean *boolean=OSDynamicCast(OSBoolean,value))snprintf(out,size,"%s",boolean->isTrue()?"true":"false");
        else if(value)snprintf(out,size,"<%s>",value->getMetaClass()->getClassName());
        else snprintf(out,size,"-");
    }
    static void describe(const char *role,IORegistryEntry *entry,unsigned depth) {
        static const char *keys[]={"IOClass","IOUserClass","PrimaryUsagePage","PrimaryUsage","Built-In","Transport","IOProbeScore"};
        char line[300];unsigned n=0;
        n+=snprintf(line+n,sizeof(line)-n,"%s %p %s (%s)",role,static_cast<void *>(entry),entry->getName(),entry->getMetaClass()->getClassName());
        for(const char *key:keys) {
            OSObject *value=entry->copyProperty(key);
            if(!value)continue;
            char text[80];printValue(value,text,sizeof(text));value->release();
            n+=snprintf(line+n,sizeof(line)-n," %s=%s",key,text);
            if(n>=sizeof(line)-90)break;
        }
        IOLog("opi5: hid: tree: depth %u %s\n",depth,line);
    }
    static void describeTree(IORegistryEntry *parent,unsigned depth) {
        if(depth>5)return;
        OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return;
        while(OSObject *child=it->getNextObject()) {
            IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
            if(!entry)continue;
            describe("child",entry,depth);
            describeTree(entry,depth+1);
        }
        it->release();
    }
    void dumpProperties(IORegistryEntry *driver) {
        if(propertiesDumped)return;
        propertiesDumped=true;
        IOLog("opi5: hid: tree: %s device\n",mouseOnly?"mouse":(touchOnly?"touch":(accelOnly?"accel":"keyboard")));
        describe("device",this,0);
        describeTree(this,1);
        describe("event driver",driver,9);
        if(mouseOnly || accelOnly)dumpAll("event driver",driver);
    }
    // Every property of an entry, key=value, a few to a line: the pointer and scroll settings that the event system's filters read are among them.
    static void dumpAll(const char *role,IORegistryEntry *entry) {
        OSDictionary *props=entry->dictionaryWithProperties();
        if(!props)return;
        if(OSCollectionIterator *it=OSCollectionIterator::withCollection(props)) {
            char line[300];unsigned n=0;
            while(OSObject *k=it->getNextObject()) {
                OSSymbol *key=OSDynamicCast(OSSymbol,k);
                if(!key)continue;
                char text[200];
                OSObject *value=props->getObject(key);
                if(OSDictionary *inner=OSDynamicCast(OSDictionary,value)) {   // one level down: RelativePointer and Scroll hold what the driver made of the elements
                    unsigned m=snprintf(text,sizeof(text),"{");
                    if(OSCollectionIterator *ii=OSCollectionIterator::withCollection(inner)) {
                        while(OSObject *ik=ii->getNextObject()) {
                            OSSymbol *innerKey=OSDynamicCast(OSSymbol,ik);
                            if(!innerKey || m+40>sizeof(text))continue;
                            char one[60];printValue(inner->getObject(innerKey),one,sizeof(one));
                            m+=snprintf(text+m,sizeof(text)-m,"%s=%s,",innerKey->getCStringNoCopy(),one);
                        }
                        ii->release();
                    }
                    snprintf(text+m,sizeof(text)-m,"}");
                }else printValue(value,text,sizeof(text));
                if(n+strlen(key->getCStringNoCopy())+strlen(text)+4>sizeof(line)) {IOLog("opi5: hid: props: %s %s\n",role,line);n=0;}
                n+=snprintf(line+n,sizeof(line)-n,"%s=%s ",key->getCStringNoCopy(),text);
            }
            if(n)IOLog("opi5: hid: props: %s %s\n",role,line);
            it->release();
        }
        props->release();
    }
    static unsigned transformCoordinate(int value,int maximum) {
        if(value<0)value=0;if(value>=maximum)value=maximum-1;
        return (unsigned)((long long)value*32767/(maximum-1));
    }
    // The display window inside the 1080 x 1920 panel (the kernel's own frame buffer, evb10-fb-w/-h, is centred in it; zero while the
    // firmware's is in use): a panel pixel becomes a position of the window, which is what UIKit's screen is.
    static unsigned transformPanel(int value,int panel,unsigned window) {
        if(!window || window>=(unsigned)panel)return transformCoordinate(value,panel);
        const int origin=(panel-(int)window)/2;
        return transformCoordinate(value-origin,(int)window);
    }
    // One finger set to the event driver. The touch thread (package/Evb10Touch) calls touchNotify after it publishes a frame; there is no timer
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
        // The panel is 1080 x 1920 pixels, mapped to the 0..32767 range of the descriptor on both axes.
        unsigned char report[1+TOUCH_FINGERS*6+1]={3};
        unsigned slot=0;
        int nextIds[TOUCH_FINGERS],nextX[TOUCH_FINGERS],nextY[TOUCH_FINGERS];
        for(unsigned i=0;i<count && slot<TOUCH_FINGERS;++i,++slot) {
            unsigned x=transformPanel(xs[i],1600,evb10_fb_w),y=transformPanel(ys[i],2560,evb10_fb_h);
            unsigned char *f=report+1+slot*6;
            f[0]=3;f[1]=(unsigned char)(ids[i]&0xff);f[2]=(unsigned char)x;f[3]=(unsigned char)(x>>8);f[4]=(unsigned char)y;f[5]=(unsigned char)(y>>8);   // tip, valid
            nextIds[slot]=ids[i];nextX[slot]=(int)x;nextY[slot]=(int)y;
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
        IOReturn result=buffer?self->handleReport(buffer,0,0):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(6,result);
        const uint32_t repNum=native_touch_hid_reports+1;
        native_touch_hid_reports=repNum;
        if(repNum<=8) {
            IOLog("fydetab: hid: touch report #%u down=%u slots=%u res=0x%x\n",repNum,downCount,slot,(unsigned)result);
        }
    }
    // opi5-touch-script=SECS: taps and swipes from a script compiled in (opi5_touch_script.inc, next to this file, written by
    // scripts/gen-opi5-touch-script.py and git-ignored; without it the argument does nothing), for looking at what the GPU draws while a
    // finger opens things and nobody is at the board. Times are ms after SECS seconds from the device's first tick, positions permille of the display
    // (x across, y down; the digitizer is normalised to the panel, so 1000 is the last pixel). One contact per step: it lands at (x,y),
    // moves by (dx,dy) over hold_ms, lifts. Played from the 8 ms tick of the keyboard + digitizer device.
    struct ScriptStep {uint32_t t_ms;uint16_t x,y,hold_ms;int16_t dx,dy;};
    uint32_t scriptSecs=~0u,scriptAnnounced=~0u,scriptId=~0u;
    uint64_t scriptBase=0;
    bool scriptDown=false;
    void scriptPublish(unsigned count,int x,int y) {
        const uint32_t seq=native_touch_seq;
        native_touch_seq=seq+1;__asm__ volatile("dmb ish":::"memory");
        native_touch_count=count;native_touch_ids[0]=0;native_touch_xs[0]=x;native_touch_ys[0]=y;
        __asm__ volatile("dmb ish":::"memory");native_touch_seq=seq+2;
        touchSend();
    }
    void scriptTouch() {
        if(scriptSecs==~0u) {
            scriptSecs=0;PE_parse_boot_argn("opi5-touch-script",&scriptSecs,sizeof(scriptSecs));
            if(scriptSecs)IOLog("opi5: touch: script from %us of uptime\n",scriptSecs);
        }
        if(!scriptSecs || !hasEventDriverCached())return;
#if __has_include("opi5_touch_script.inc")
#include "opi5_touch_script.inc"
        if(scriptId==~0u) {
            scriptId=0;PE_parse_boot_argn("opi5-touch-id",&scriptId,sizeof(scriptId));
            if(scriptId>=sizeof(kScripts)/sizeof(kScripts[0]))scriptId=0;
        }
        const ScriptStep *const kScript=kScripts[scriptId].steps;const unsigned scriptCount=kScripts[scriptId].count;
        uint64_t count,freq;
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(count));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(freq));
        if(!scriptBase)scriptBase=count;   // the first tick of this device (about 20 s into the boot, when the HID tree is up)
        const int64_t t=(int64_t)((count-scriptBase)/(freq/1000))-(int64_t)scriptSecs*1000;
        if(t>=0) {
            for(unsigned i=0;i<scriptCount;++i) {
                const ScriptStep &s=kScript[i];
                // A finger that does not move still changes its last bit, as a real one does, and stays 60 ms after its nominal end; one that moves
                // lifts at full speed (a flick that stops before it lifts is an App Switcher gesture, not Home).
                // A finger that is going to move rests on its first point for 32 ms (four ticks) before it goes: the 8 ms tick runs at a phase of its own against
                // the step's time, and a first sample already 50 px up the flick missed the home gesture's strip at the screen's bottom edge (one flick in
                // four went Home).
                const int still=(s.dx==0 && s.dy==0)?1:0;
                const int lead=still?0:32;
                if(t<s.t_ms || t>=(int64_t)s.t_ms+lead+s.hold_ms+(still?60:0))continue;
                const int64_t into=t-s.t_ms;
                const int64_t moved=into>lead?into-lead:0;
                const int h=s.hold_ms?(int)(moved<s.hold_ms?moved:s.hold_ms):0;
                const int px=((int)s.x+(s.hold_ms?s.dx*h/(int)s.hold_ms:0))*1599/1000+(still?(int)((t/10)&1):0);
                const int py=((int)s.y+(s.hold_ms?s.dy*h/(int)s.hold_ms:0))*2559/1000+(still?(int)((t/20)&1):0);
                if(scriptAnnounced!=i){scriptAnnounced=i;IOLog("opi5: touch: script step %u at (%d,%d) panel px, t=%lld ms\n",i,px,py,(long long)t);}
                scriptDown=true;scriptPublish(1,px,py);return;
            }
        }
        if(scriptDown){scriptDown=false;scriptPublish(0,0,0);}
#endif
    }
    // One accelerometer sample to IOHIDEventDriver (Report ID 5, 3x int16_t LE in 0.1 mg units).
    static void accelNotify(void *context) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::accelAction,self);
    }
    static IOReturn accelAction(OSObject *owner,void *,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->accelSend();
        return kIOReturnSuccess;
    }
    void accelSend() {
        if(!eventDriverFound)native_hid_live_checkpoint(this);
        if(!hasEventDriverCached())return;
        const uint32_t before=native_accel_seq;
        if((before&1) || before==lastAccelSeq)return;
        __asm__ volatile("dmb ish":::"memory");
        const int16_t ax=native_accel_x,ay=native_accel_y,az=native_accel_z;
        __asm__ volatile("dmb ish":::"memory");
        if(native_accel_seq!=before)return;
        lastAccelSeq=before;
        const uint16_t ux=static_cast<uint16_t>(ax),uy=static_cast<uint16_t>(ay),uz=static_cast<uint16_t>(az);
        unsigned char report[7]={5,
            static_cast<unsigned char>(ux&0xffu),static_cast<unsigned char>(ux>>8),
            static_cast<unsigned char>(uy&0xffu),static_cast<unsigned char>(uy>>8),
            static_cast<unsigned char>(uz&0xffu),static_cast<unsigned char>(uz>>8)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        const IOReturn result=buffer?handleReport(buffer,0,0):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        const uint32_t repNum=native_accel_hid_reports+1;
        native_accel_hid_reports=repNum;
        if(repNum<=3) {
            IOLog("fydetab: hid: accel report #%u raw=(%d,%d,%d) res=0x%x disp13=%u fixed=(%d,%d,%d)\n",
                  repNum,(int)ax,(int)ay,(int)az,(unsigned)result,
                  (unsigned)edge::native_hid_dispatch_types[edge::kAccel],
                  (int)edge::native_hid_accel_sample[0],(int)edge::native_hid_accel_sample[1],(int)edge::native_hid_accel_sample[2]);
        }
    }
    // The button driver's thread calls buttonsNotify on every change of the pressed set.
    static void buttonsNotify(void *context,uint32_t mask) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::buttonsAction,self,reinterpret_cast<void *>(uintptr_t(mask)));
    }
    static IOReturn buttonsAction(OSObject *owner,void *mask,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->buttons=static_cast<uint8_t>(uintptr_t(mask)&0x1eu);
        if(!self->hasEventDriverCached())return kIOReturnSuccess;
        const uint8_t usbCons=(&native_usb_consumer_bits && !lidMuted())?static_cast<uint8_t>(native_usb_consumer_bits&0x0f):0u;
        return self->emitConsumerReport(usbCons,true);
    }
    bool hasEventDriverCached() {
        if(!eventDriverFound) {
            IORegistryEntry *driver=eventDriver(this,4);
            eventDriverFound=driver!=nullptr;
            driverEntry=driver;
            if(driver) {
                edge::install(driver);   // counts what the driver dispatches; marks edge contacts of digitizer events only
                dumpProperties(driver);
            }
        }
        return eventDriverFound;
    }
    static bool hasEventDriver(IORegistryEntry *parent,unsigned depth) {return eventDriver(parent,depth)!=nullptr;}
    // The IOHIDEventDriver below this device, if one has attached.
    static IORegistryEntry *eventDriver(IORegistryEntry *parent,unsigned depth) {
        if(!depth)return nullptr;
        OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return nullptr;
        IORegistryEntry *found=nullptr;
        while(OSObject *child=it->getNextObject()) {
            IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
            if(!entry)continue;
            found=entry->metaCast("IOHIDEventDriver")?entry:eventDriver(entry,depth-1);
            if(found)break;
        }
        it->release();return found;
    }
    static void tick(OSObject *owner,IOTimerEventSource *source) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return;
        {
            const uint64_t now=mach_absolute_time();
            if(now>=self->checkpointAt) {
                native_hid_live_checkpoint(self);
                uint64_t interval=0;nanoseconds_to_absolutetime(1000000000ull,&interval);
                self->checkpointAt=now+interval;
            }
        }
        if(self->accelOnly) {
            const bool ready=self->hasEventDriverCached();
            if(!ready) {source->setTimeoutMS(50);return;}
            if(self->driverEntry) {
                uint32_t children=0;
                if(OSIterator *it=self->driverEntry->getChildIterator(gIOServicePlane)) {while(it->getNextObject())++children;it->release();}
                if(children!=self->accelLastChildren) {
                    self->accelLastChildren=children;
                    IOLog("fydetab: hid: accel: event driver has %u child(ren), reports=%u disp13=%u fixed=(%d,%d,%d)\n",
                          children,(unsigned)native_accel_hid_reports,(unsigned)edge::native_hid_dispatch_types[edge::kAccel],
                          (int)edge::native_hid_accel_sample[0],(int)edge::native_hid_accel_sample[1],(int)edge::native_hid_accel_sample[2]);
                }
            }
            source->setTimeoutMS(1000);
            return;
        }
        if(self->touchEnabled && !self->touchOnly && !self->mouseOnly)self->scriptTouch();
        self->usbHidFlush();
        if(self->touchOnly){self->hasEventDriverCached();source->setTimeoutMS(8);return;}
        if(self->mouseOnly){source->setTimeoutMS(8);return;}
        // Prefer a short tick while USB HID may deliver reports; fall back to the
        // auto-Home probe when nothing is plugged in.
        if(&native_usb_kbd_seq || &native_usb_mouse_seq) {
            source->setTimeoutMS(8);
            if(!self->down && !native_hid_input_requested())return;
        }
        if(!self->down && !hasEventDriver(self,4)) {
            native_hid_input_observed(3,0);
            source->setTimeoutMS(1000);
            return;
        }
        native_hid_input_observed(3,1);
        if(!self->down && !native_hid_input_requested()) {source->setTimeoutMS(1000);return;}
        unsigned char report[]={2,static_cast<unsigned char>((self->down?0:1)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->handleReport(buffer,0,0):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(self->down?5:4,result);
        // Always attempt release, even if down returned an error: input must
        // never be left pressed by an ambiguous report completion.
        if(!self->down) {self->down=true;source->setTimeoutMS(100);}
        else {self->down=false;source->setTimeoutMS(1000);}
    }
public:
    void setTouchOnly() {touchOnly=true;}
    void setMouseOnly() {mouseOnly=true;}
    void setAccelOnly() {accelOnly=true;}
    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {return OSString::withCString(touchOnly?"SPI":(mouseOnly?"USB":(accelOnly?"I2C":"Virtual")));}
    OSString *newProductString() const override {return OSString::withCString(touchOnly?"Offline touch digitizer":(mouseOnly?"USB Mouse":(accelOnly?"LIS2DW12 Accelerometer":"Offline HID input probe")));}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        unsigned char combined[sizeof(descriptor)+sizeof(touchDescriptor)];
        size_t size;
        if(touchOnly){size=sizeof(touchDescriptor);memcpy(combined,touchDescriptor,size);}
        else if(mouseOnly){size=sizeof(mouseDescriptor);memcpy(combined,mouseDescriptor,size);}
        else if(accelOnly){size=sizeof(accelDescriptor);memcpy(combined,accelDescriptor,size);}
        else{
            size=sizeof(descriptor);memcpy(combined,descriptor,size);
            // Default: one device, keyboard collection first, digitizer second (the arrangement whose event driver
            // and user client attach on hardware); the separate digitizer device is the opt-in sheng-touch-split.
            if(touchEnabled){memcpy(combined+size,touchDescriptor,sizeof(touchDescriptor));size+=sizeof(touchDescriptor);}
        }
        *out=IOBufferMemoryDescriptor::withBytes(combined,size,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        inputLoop=IOWorkLoop::workLoop();if(!inputLoop)return false;
        // Request the normal generic HID event personality for this owned
        // keyboard. This is a matching property, not a client entitlement.
        if(!setProperty("HIDDefaultBehavior",true))return false;
        unsigned touch=0,split=1;
        PE_parse_boot_argn("sheng-touch-split",&split,sizeof(split));
        // Keep the keyboard+consumer service separate from the built-in touch digitizer when split=1 (default),
        // so backboardd never misclassifies the keyboard as a digitizer and drops key/Home events.
        touchEnabled=touchOnly || (!mouseOnly && !accelOnly && !split && PE_parse_boot_argn("sheng-touch-hid",&touch,sizeof(touch)) && touch==1);
        if(mouseOnly) {
            PE_parse_boot_argn("opi5-mouse-demo",&demoSecs,sizeof(demoSecs));
            PE_parse_boot_argn("opi5-mouse-click",&demoClick,sizeof(demoClick));
            PE_parse_boot_argn("opi5-mouse-wheel",&demoWheel,sizeof(demoWheel));
        }
        if(accelOnly) {
            setProperty("Built-In",true);
            setProperty("FydetabAccelSensor",true);
            unsigned intervalMs=50;
            PE_parse_boot_argn("fydetab-accel-ms",&intervalMs,sizeof(intervalMs));
            if(intervalMs<20 || intervalMs>200)intervalMs=50;
            setProperty("ReportInterval",intervalMs*1000ull,32);
        }
        // Whitelist Apple Smart Cover Hall-Effect Sensor (0xFF09:0x0001) on the primary keyboard/buttons device
        // BEFORE IOHIDDevice::start() so IOHIDEventDriver::handleStart/parseKeyboardElement parses Report 2 bit 4
        // and responds to backboardd BKSmartCoverHIDEventProcessor copyEvent queries.
        if(!touchOnly && !mouseOnly && !accelOnly) {
            setProperty("Built-In",true);
            OSArray *blessed=OSArray::withCapacity(1);
            OSDictionary *pair=OSDictionary::withCapacity(2);
            OSNumber *page=OSNumber::withNumber(0xff09ull,32);
            OSNumber *usage=OSNumber::withNumber(1ull,32);
            if(blessed && pair && page && usage &&
               pair->setObject("BlessedUsagePage",page) &&
               pair->setObject("BlessedUsage",usage) &&
               blessed->setObject(pair)) {
                setProperty("BlessedUsagePairs",blessed);
            }
            OSSafeReleaseNULL(usage);OSSafeReleaseNULL(page);OSSafeReleaseNULL(pair);OSSafeReleaseNULL(blessed);
        }
        // DigitizerCollectionDispatch: IOHIDEventDriver (setDigitizerProperties) reads it up the service plane and then sends each
        // report's fingers as one digitizer collection with a child per finger. Without it a touch screen gets one event per finger,
        // and backboardd takes each as the whole touch set, so no two fingers are ever down together for UIKit (no pinch, no
        // multi-finger or system gestures).
        if(touchOnly||touchEnabled){setProperty("Built-In",true);setProperty("DisplayIntegrated",true);setProperty("DigitizerCollectionDispatch",true);}
        if(!IOHIDDevice::start(provider))return false;
        timer=IOTimerEventSource::timerEventSource(this,tick);
        if(!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(timer);IOHIDDevice::stop(provider);return false;
        }
        if(touchOnly||touchEnabled) {
            native_touch_set_sink(&NativeHidInput::touchNotify,this);
        }
        if(accelOnly) {
            native_accel_set_sink(&NativeHidInput::accelNotify,this);
        }
        if(!touchOnly && !mouseOnly && !accelOnly) {
            native_buttons_set_sink(&NativeHidInput::buttonsNotify,this);
        }
        setProperty("OfflineInputProbe",true);
        native_hid_input_observed(2,0);
        timer->setTimeoutMS(accelOnly?50:1000);return true;
    }
    void stop(IOService *provider) override {
        if(touchOnly||touchEnabled)native_touch_set_sink(nullptr,nullptr);
        if(accelOnly)native_accel_set_sink(nullptr,nullptr);
        if(!touchOnly && !mouseOnly && !accelOnly)native_buttons_set_sink(nullptr,nullptr);
        if(timer){timer->cancelTimeout();inputLoop->removeEventSource(timer);OSSafeReleaseNULL(timer);}
        IOHIDDevice::stop(provider);
    }
    void free() override {OSSafeReleaseNULL(inputLoop);IOHIDDevice::free();}
};
OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)
extern "C" IOService *native_hid_input_allocate(void) {return new NativeHidInput;}
extern "C" IOService *native_hid_mouse_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setMouseOnly();return device;}
extern "C" IOService *native_hid_touch_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setTouchOnly();return device;}
extern "C" IOService *native_hid_accel_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setAccelOnly();return device;}
