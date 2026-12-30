"""Exercise the board's actual completion and cancellation code with a mock 21H461 queue."""
from pathlib import Path
import subprocess
import tempfile
import unittest

DEVICE = Path(__file__).resolve().parents[1]


def method(text, signature, indent="    "):
    start = text.index("\n" + indent + signature) + 1
    end = text.index("\n" + indent + "}", start) + len(indent) + 2
    return text[start:end].replace(" override", "") + "\n"


class SwapRecovery(unittest.TestCase):
    def test_client_restarts(self):
        probe = (DEVICE / "package/LegacyDisplayProbe.cpp").read_text()
        start = probe.index("enum {kSeenClients=")
        end = probe.index("// The display object's state words", start)
        self.compile_and_run(CLIENT_MOCK + probe[start:end] + CLIENT_CASES)

    def test_queue_lifecycle(self):
        driver = (DEVICE / "package/FydetabDisplay/NativeLegacyDisplay.cpp").read_text()
        abi = (DEVICE / "scripts/build-native-legacy-display.py").read_text()
        self.assertNotIn("LEAF(345)", driver)
        self.assertIn("elif i==345:header+=' virtual bool timingsEnabled()=0;", abi)
        methods = method(abi, "const OriginalLegacySwapRequest *pendingSwapRequest(", " ")
        methods += method(abi, "bool activateOnlyPendingSwap(", " ")
        for name in ("bool isValidated(", "bool retirementEnabled(", "bool retireSwap(",
                     "void finishTransfer(", "void clear_up_swap_queue_gated(", "void finishGpuSwap(",
                     "void latchTick(", "void kickSwapQueue(", "void beginValidation(",
                     "FenceSnap *fenceSnapFor(", "bool endSupersededTransfer("):
            methods += method(driver, name)
        for name in ("void removeValidated(", "bool timingsEnabled("):
            methods += next(line for line in driver.splitlines() if name in line).replace(" override", "") + "\n"
        self.compile_and_run(MOCK + methods + CASES)

    def compile_and_run(self, source):
        with tempfile.TemporaryDirectory() as root:
            exe = Path(root) / "recovery"
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c++", "-", "-o", exe], input=source,
                           text=True, check=True)
            subprocess.run([exe], check=True, timeout=10)


CLIENT_MOCK = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
struct IOUserClient { uintptr_t *table; };
struct IOExternalMethodArguments {
    uint64_t *scalarInput, *scalarOutput;
    uint32_t scalarInputCount, scalarOutputCount;
};
struct IOExternalMethodDispatch {};
struct OSObject {};
struct IOLock {};
using IOReturn=int;
using mach_port_t=uintptr_t;
using UInt32=uint32_t;
static constexpr int kIOReturnSuccess=0, kIOReturnNotAttached=-1;
static unsigned char display[6200];
static uintptr_t native_legacy_object=(uintptr_t)display;
static unsigned allocations=0, power=0, changes=0;
static void *IOMalloc(size_t n) { ++allocations; return malloc(n); }
extern "C" void native_legacy_power_request(void *obj,uint32_t on) {
    assert(obj==display); power=on; ++changes;
}
"""

CLIENT_CASES = r"""
template<int N> static int original(IOUserClient *,uint32_t sel,IOExternalMethodArguments *,
                                    IOExternalMethodDispatch *,OSObject *,void *) { return N+sel; }
template<int N> static int reg(IOUserClient *,mach_port_t,UInt32,UInt32) { return N; }
int main() {
    (void)clientInstallLock;
    uintptr_t tables[3][kVtableSlots]{};
    tables[0][168]=(uintptr_t)&original<0>; tables[1][168]=(uintptr_t)&original<100>;
    tables[0][175]=(uintptr_t)&reg<0>; tables[1][175]=(uintptr_t)&reg<100>;
    IOUserClient c{};
    // Reuse the object address as backboardd reconnects. Two classes have
    // different forwarding targets, even after the diagnostic slots fill.
    for(unsigned i=0;i<26;++i) {
        unsigned kind=i%2;
        c.table=tables[kind];
        interpose(&c,50+i);
        auto *once=c.table;
        interpose(&c,50+i);
        assert(c.table==once && once!=tables[kind]);
        auto call=reinterpret_cast<ExternalFn>(c.table[168]);
        auto notify=reinterpret_cast<RegisterFn>(c.table[175]);
        assert(notify(&c,0,0,0)==int(100*kind));
        assert(call(&c,8,nullptr,nullptr,nullptr,nullptr)==int(8+100*kind));
        assert(call(&c,12,nullptr,nullptr,nullptr,nullptr)==int(12+100*kind));
        uint64_t input=kind, output=42;
        IOExternalMethodArguments args{&input,&output,1,1};
        assert(call(&c,12,&args,nullptr,nullptr,nullptr)==0 && !output);
        assert(changes==i+1 && power==kind);
        if(i>=kSeenClients)assert(once[175]==tables[kind][175]);
    }
    c.table=tables[2]; interpose(&c,100); assert(c.table==tables[2]);
    assert(seenClientCount==kSeenClients && allocations==kSeenClients);
    for(auto &s:seenClients) {
        assert(s.calls==3 && s.regs==1 && s.selector_calls[12]==2);
        free(s.instrumented);
    }
}
"""

MOCK = r"""
#include <cassert>
#include <initializer_list>
#include <cstdio>
#include <cstdint>
#include <cstring>
struct OriginalLegacySwapRequest { unsigned char bytes[2976]{}; };
using Req = OriginalLegacySwapRequest;
struct Timer {
    bool armed = true;
    void cancelTimeout() { armed = false; }
    void setTimeoutUS(unsigned) { armed = true; }
};
static unsigned enabled=1, completions=0;
static void PE_parse_boot_argn(const char *arg,unsigned *val,unsigned) {
    *val = !strcmp(arg,"offline-legacy-retire") ? enabled : 0;
}
static constexpr int kIOReturnSuccess = 0;
static void native_legacy_retirement_observed(void*) { ++completions; }
static void native_legacy_transfer_observed(int,const Req*,uint64_t) {}
static void native_legacy_gpu_fallback_observed(int) {}
static uint64_t mach_absolute_time() { return 1000; }
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *n) { *n=t; }
static bool evb10_vop_direct_latched() { return true; }
static uint64_t native_legacy_direct[16],native_legacy_early_failures;
struct IOMobileFramebufferLegacy {
    unsigned char bytes[0x18a0]{};
    unsigned clears=0;
    void clear_up_swap_queue_gated() {
        ++clears;
        memset(bytes+5472,0,24);
    }
    void completeCurrentSwap() {
        assert(current());
        memset(bytes+5472,0,8);
    }
    const Req *current() {
        const Req *p; memcpy(&p,bytes+5472,8); return p;
    }
};
struct Display : IOMobileFramebufferLegacy {
    Timer a,b,*latchTimer=&a,*fenceTimer=&b;
    const Req *validated[8]{}, *latchRequest=nullptr, *gpuRequest=nullptr, *fenceRequest=nullptr;
    struct FenceSnap { const Req *request=nullptr; } fenceSnaps[8];
    unsigned fenceSnapNext=0, fenceCount=0, orphanedTransfers=0, queueClears=0, kicks=0;
    int pendingSlot=-1, shownSlot=-1;
    uint64_t latchStart=0,latchLength=0,fenceStart=0,gpuLength=0;
    bool transferred=false,gpuDraining=false,gpuBypass=false,gpuRetired=false;
    bool clearingQueue=false,superseded=false,shadowValid=false,rekick=false,kicking=false;
    void armVsync() {}
    void kickOnce() { if(!transferred && pendingSwapRequest()) { assert(isValidated(pendingSwapRequest())); ++kicks; } }
    void head(Req &q) {
        const void *p=&q, *link=bytes+5480, *tail=q.bytes+2960;
        memcpy(bytes+5480,&p,8); memcpy(bytes+5488,&tail,8); memcpy(q.bytes+2968,&link,8);
    }
"""

CASES = r"""
};
int main() {
    Req next;
    // Lost client before latch completion. The stale pointer must never be dereferenced.
    Display d;
    Req *old=new Req;
    d.head(*old); d.validated[0]=old; d.latchRequest=old; d.transferred=true;
    d.head(next); d.validated[1]=&next; delete old;
    d.latchTick();
    assert(!d.transferred && !d.latchRequest && d.orphanedTransfers==1 && d.kicks==1);
    assert(!d.validated[0] && d.isValidated(&next) && d.pendingSwapRequest()==&next && !completions);
    d.transferred=true; d.finishTransfer(&next);
    assert(!d.transferred && !d.pendingSwapRequest() && !d.isValidated(&next) && completions==1);

    // No successor, or a corrupt link on the same head. No retry loop or fake completion.
    Display e;
    e.transferred=true; e.finishTransfer(&next);
    assert(!e.transferred && !e.kicks && completions==1);
    e.head(next); e.validated[0]=&next; e.transferred=true;
    memset(next.bytes+2968,0,8); e.finishTransfer(&next);
    assert(!e.transferred && !e.kicks && !e.validated[0] && e.pendingSwapRequest()==&next);
    // Intentional diagnostic hold is not a lost client.
    e.head(next); e.transferred=true; e.validated[0]=&next; enabled=0;
    e.finishTransfer(&next);
    assert(e.transferred && e.isValidated(&next) && !e.kicks && completions==1);
    enabled=1;

    // Timeout occurs before the family releases its queue. Both scanout mappings stay pinned.
    Display f;
    f.head(next); f.validated[0]=f.latchRequest=f.fenceRequest=f.fenceSnaps[2].request=&next;
    f.shownSlot=2; f.pendingSlot=3; f.transferred=f.shadowValid=true; f.fenceCount=3;
    assert(!f.timingsEnabled() && !f.clears && f.latchRequest && f.transferred && f.validated[0]);
    f.clear_up_swap_queue_gated(); f.clear_up_swap_queue_gated();
    f.latchTick();
    assert(!f.latchTimer->armed && !f.fenceTimer->armed && !f.transferred && !f.shadowValid);
    assert(!f.fenceCount && !f.fenceRequest && !f.fenceSnaps[2].request && !f.validated[0]);
    assert(f.shownSlot==2 && f.pendingSlot==3 && !f.pendingSwapRequest() && f.clears==2 && !f.kicks);
    assert(completions==1 && !f.current());
    // A new submission can even reuse the very same request storage.
    f.head(next); f.validated[0]=f.latchRequest=&next; f.transferred=true; f.pendingSlot=4;
    f.latchTick(); f.latchTick();
    assert(f.shownSlot==4 && !f.transferred && !f.pendingSwapRequest() && completions==2);

    // A cancelled asynchronous GPU offer can report success long after the new client submits.
    Display g;
    g.head(next); g.gpuRequest=&next; g.gpuRetired=true; g.transferred=true;
    g.clear_up_swap_queue_gated(); g.clear_up_swap_queue_gated();
    assert(g.gpuDraining && g.clears==2);
    g.head(next);
    g.validated[0]=g.latchRequest=&next; g.transferred=true;
    g.finishGpuSwap(0);
    assert(!g.gpuDraining && !g.gpuRequest && g.transferred && completions==2 && !g.kicks);
    g.latchTick(); assert(completions==3);

    // Address reused without slot 346: only the next latch may retire the new frame.
    for(bool gpu:{false,true}) {
        Display h;
        h.head(next); h.validated[0]=h.fenceRequest=h.fenceSnaps[0].request=&next;
        h.transferred=true; h.fenceCount=5;
        if(gpu)h.gpuRequest=&next;else h.latchRequest=&next;
        const unsigned done=completions;
        h.beginValidation(&next);
        assert(!h.fenceRequest && !h.fenceCount && !h.fenceSnaps[0].request && h.superseded);
        if(gpu)h.finishGpuSwap(0);else h.latchTick();
        assert(h.kicks==1 && !h.superseded && !h.transferred && h.validated[0]==&next);
        assert(h.pendingSwapRequest()==&next && completions==done);
        h.transferred=true; h.latchRequest=&next; h.latchTick(); assert(completions==done+1);
    }
    Display i;
    i.gpuDraining=true; i.head(next); i.validated[0]=&next; i.finishGpuSwap(0);
    assert(i.kicks==1 && i.pendingSwapRequest()==&next);
}
"""
