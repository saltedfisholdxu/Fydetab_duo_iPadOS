// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Rails for UniXNU-rk3588-common frequency management. Limits are the ones in
// rk3588s-12c-rk806-single.dtsi, which rk3588s-fydetab_duo.dts includes.
//   vdd_cpu_lit_s0   RK806 DCDC2 on SPI2   550..950 mV, ramp 12.5 mV/us   Cortex-A55
//   vdd_cpu_big0_s0  RK8602 0x42 on I2C0   550..1050 mV, ramp 2.3 mV/us    Cortex-A76 0,1
//   vdd_cpu_big1_s0  RK8603 0x43 on I2C0   550..1050 mV, ramp 2.3 mV/us    Cortex-A76 2,3
//   vdd_gpu_s0       RK806 DCDC1 on SPI2   550..950 mV, ramp 12.5 mV/us    Mali-G610
#include "Rk3588Dvfs.h"

extern "C" volatile uint32_t native_usb_hid_reports __attribute__((weak_import));
extern "C" volatile uint32_t native_touch_hid_reports __attribute__((weak_import));
extern "C" volatile uint32_t native_rotation_activity __attribute__((weak_import));

extern "C" {
const Rk3588DvfsRail rk3588_dvfs_rails[] = {
    {kRk3588ScmiClkCpuL, kRk3588DvfsRk806, 2, 0, 550000, 950000, 12500},
    {kRk3588ScmiClkCpuB01, kRk3588DvfsRk860x, 0, 0x42, 550000, 1050000, 2300},
    {kRk3588ScmiClkCpuB23, kRk3588DvfsRk860x, 0, 0x43, 550000, 1050000, 2300},
    {kRk3588ScmiClkGpu, kRk3588DvfsRk806, 1, 0, 550000, 950000, 12500},
};
const unsigned rk3588_dvfs_rail_count = sizeof rk3588_dvfs_rails / sizeof rk3588_dvfs_rails[0];

unsigned rk3588_dvfs_activity(void) {
    unsigned n = 0;
    if (&native_usb_hid_reports) n += native_usb_hid_reports;
    if (&native_touch_hid_reports) n += native_touch_hid_reports;
    // A rotation starts before the first swap. Continuous video and a
    // stationary accelerometer must still be allowed to idle.
    if (&native_rotation_activity) n += __atomic_load_n(&native_rotation_activity, __ATOMIC_RELAXED);
    return n;
}
}
