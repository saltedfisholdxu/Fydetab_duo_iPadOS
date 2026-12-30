"""Replay CoreBrightness requests through the driver with a fake PWM14 and timer."""
from pathlib import Path
import subprocess
import tempfile
import unittest


POWER = Path(__file__).resolve().parents[1] / "package/FydetabPower"


class BacklightPower(unittest.TestCase):
    def test_brightness_and_blanking(self):
        driver = (POWER / "FydetabPower.cpp").read_text()

        def section(begin, end):
            start = driver.index(begin)
            return driver[start:driver.index(end, start)]

        source = MOCK
        source += section("fydetab_backlight::PanelState gPanelState;", "bool gChargeLedsInit")
        source += section("static void pwm14Disable()", "// ---- CoreBrightness")
        source += SERVICE
        source += section("  fydetab_backlight::FadePlan fade_;", " public:")
        source += section("  void onFadeTick()", "  static void fadeTimerAction")
        source += section("  IOReturn setProperties(OSObject *properties) override",
                          "\n};\n\nOSDefineMetaClassAndStructors(FydetabBacklightBase").replace(" override", "")
        source += CASES
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "backlight"
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I", POWER, "-x", "c++", "-", "-o", exe],
                           input=source, text=True, check=True)
            for order in ("zero-first", "zero-last"):
                with self.subTest(order=order):
                    subprocess.run([exe, order], check=True, timeout=10)


MOCK = r"""
#include "BacklightCurve.h"
#include "PanelState.h"
#include <cassert>
#include <cstdio>
#include <cstring>

struct IOLock { bool held = false; };
void IOLockLock(IOLock *p) { assert(!p->held); p->held = true; }
void IOLockUnlock(IOLock *p) { assert(p->held); p->held = false; }
uint32_t pwm[16]{};
uint32_t *gPwm3 = pwm;
void *gGpio3 = nullptr, *gBusIoc = nullptr;
void setChargeLeds(bool, bool, bool) {}
bool padPwm = true, haltDuringWrite = false;
void backlightPadHoldLow() { padPwm = false; }
void backlightPadToPwm() { padPwm = true; }
extern "C" void fydetab_backlight_off();
void IODelay(unsigned) {
    if (haltDuringWrite) {
        haltDuringWrite = false;
        fydetab_backlight_off();
    }
}
uint32_t rd32(uint32_t *regs, unsigned off) { return regs[off/4]; }
void wr32(uint32_t *regs, unsigned off, uint32_t val) { regs[off/4] = val; }

struct OSObject { virtual ~OSObject() = default; };
struct OSNumber : OSObject {
    uint32_t value;
    OSNumber(uint32_t v) : value(v) {}
    uint64_t unsigned64BitValue() { return value; }
    uint32_t unsigned32BitValue() { return value; }
};
struct OSDictionary : OSObject {
    const char *key;
    OSObject *value;
    OSNumber fade;
    OSDictionary(const char *k, OSObject *v, uint32_t f = 0) : key(k), value(v), fade(f) {}
    OSObject *getObject(const char *s) {
        if (!strcmp(s, "FadePeriod")) return &fade;
        return !strcmp(s, key) ? value : nullptr;
    }
};
#define OSDynamicCast(t, p) dynamic_cast<t *>(p)
using IOReturn = int;
constexpr int kIOReturnBadArgument = -1, kIOReturnSuccess = 0;
struct Timer {
    bool armed = false;
    void cancelTimeout() { armed = false; }
    void setTimeoutMS(unsigned ms) { assert(ms == 16); armed = true; }
};
"""

SERVICE = r"""
struct Service {
    Timer timer;
    Timer *fadeTimer_ = &timer;
    uint32_t published = gBacklightLevel;
    void publishBrightnessProperty(uint32_t level) { assert(level > 0); published = level; }
"""

CASES = r"""
};
int main(int argc, char **argv) {
    assert(argc == 2);
    IOLock lock;
    gBacklightLock = &lock;
    pwm[9] = 600; pwm[10] = 480; pwm[11] = 11;
    snapshotPwm14Locked();
    Service s;
    auto set = [&](uint32_t level, uint32_t fade = 0, const char *key = "brightness") {
        OSNumber n(level);
        OSDictionary d(key, &n, fade);
        assert(s.setProperties(&d) == kIOReturnSuccess && !lock.held);
    };
    auto expect = [&](uint32_t duty, uint32_t level) {
        assert(!lock.held && pwm[9] == 600 && pwm[10] == duty);
        assert(padPwm == (duty != 0) && (pwm[11] & 1) == padPwm);
        assert(gBacklightBlanked == !padPwm);
        assert(gBacklightLevel == level && s.published == level);
    };
    // Boot 57 delivered zero before restoring brightness. Boots 59/60 reversed it.
    if (!strcmp(argv[1], "zero-first")) {
        set(0);
        expect(480, 804);
        set(512);
    } else {
        set(512);
        set(0);
    }
    expect(321, 512);
    fydetab_backlight_set_blank(true);
    set(0);
    expect(0, 512);
    fydetab_backlight_set_blank(false);
    expect(321, 512);

    // An ignored request must leave a positive fade scheduled.
    set(1, 65536);
    for (unsigned i = 0; i < 62; ++i) {
        assert(s.timer.armed);
        s.timer.armed = false;
        s.onFadeTick();
        if (i == 1) set(0, 65536);
    }
    assert(!s.timer.armed);
    expect(42, 1);

    updateBacklight(true, true);
    set(250u << 16, 0, "brightness-nits");
    set(0, 0, "brightness-nits");
    OSNumber zero(0);
    OSDictionary sub("brightness", &zero), nested("IODisplayParameters", &sub);
    assert(s.setProperties(&nested) == kIOReturnSuccess);
    fydetab_backlight_set_blank(false);
    expect(0, 512);
    fydetab_backlight_set_blank(true);
    updateBacklight(true, false);
    expect(0, 512);
    fydetab_backlight_set_blank(false);
    expect(321, 512);

    s.fadeTimer_ = nullptr;
    set(1024, 65536);
    set(0, 65536);
    expect(600, 1024);
    // Simulate a lock-free halt between the live duty and control writes.
    haltDuringWrite = true;
    set(240);
    assert(!haltDuringWrite && gShutdownInProgress);
    expect(0, 240);
    fydetab_backlight_set_blank(false);
    set(512);
    expect(0, 512);
}
"""
