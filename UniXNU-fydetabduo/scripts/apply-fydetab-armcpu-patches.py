#!/usr/bin/env python3
"""Apply RK3588 fixes to the upstream ArmCpu driver (updated for ARMCPU_SMP_SLOTS=16).

Replaces UniXNU-rk3588-common's apply-armcpu-patches.py when upstream UniXNU ArmCpu has
already merged sep-asm and widened SMP arrays from 8 to ARMCPU_SMP_SLOTS (16).
"""
import subprocess
import sys
from pathlib import Path

tree = Path(__file__).resolve().parent.parent
driver = tree / 'drivers' / 'ArmCpu'
cpp = driver / 'ArmCpu.cpp'
if not cpp.is_file():
    sys.exit(f'apply-fydetab-armcpu-patches: {cpp} not found')

# Restore ArmCpu to clean pinned state first so reruns are deterministic.
restore = subprocess.run(['git', '-C', str(driver), 'checkout', '--', '.'], capture_output=True, text=True)
if restore.returncode:
    sys.exit(f'apply-fydetab-armcpu-patches: cannot restore {driver}: {restore.stderr}')

text = cpp.read_text()


def patch_once(old: str, new: str, label: str):
    global text
    count = text.count(old)
    if count != 1:
        sys.exit(f'apply-fydetab-armcpu-patches: anchor "{label}" matched {count} times (expected 1)')
    text = text.replace(old, new, 1)
    print(f'apply-fydetab-armcpu-patches: applied {label}')


# 1. Boot core need not be logical slot 0 (big A76 cores listed first in rk3588.dtsi).
patch_once(
    '  for (unsigned id = 1; id < ARMCPU_SMP_SLOTS; id++) {',
    '  // RK3588: slot 0 can be a secondary when A76 cores are listed before the A55 boot core.\n'
    '  for (unsigned id = 0; id < ARMCPU_SMP_SLOTS; id++) {',
    'boot-cpu-slot',
)

# 2. Declare cpu_ttep, sysreg_restore, rk3588_smp_trace for RK3588 secondary bring-up.
patch_once(
    'extern "C" kern_return_t thread_terminate (thread_t);',
    'extern "C" kern_return_t thread_terminate (thread_t);\n'
    'extern "C" uint64_t cpu_ttep;\n'
    'extern "C" char sysreg_restore[];\n'
    'extern "C" volatile uint64_t rk3588_smp_trace[];',
    'rk3588-externs',
)

# 3. Export armcpu_core_sgi_sent (expected by evb10-thread-sample.patch) and gMmioSgi fallback.
patch_once(
    'static bool gSelfIpi = false;               // boot-arg armcpu-self-ipi=1: every core sends itself SGI 0 from initCPU',
    'static bool gSelfIpi = false;               // boot-arg armcpu-self-ipi=1: every core sends itself SGI 0 from initCPU\n'
    'static bool gMmioSgi = false;\n'
    'volatile uint32_t armcpu_core_sgi_sent[ARMCPU_SMP_SLOTS];',
    'mmio-sgi-vars',
)

patch_once(
    '  gSpiIpi = spiIpi == 1;',
    '  gSpiIpi = spiIpi == 1;\n'
    '  unsigned mmioSgi = 0;\n'
    '  PE_parse_boot_argn ("armcpu-mmio-sgi", &mmioSgi, sizeof (mmioSgi));\n'
    '  gMmioSgi = mmioSgi == 1;',
    'mmio-sgi-bootarg',
)

patch_once(
    '  if (gSpiIpi) {\n'
    '    spiIpiSend (gDist, peer->logicalId & ARMCPU_SMP_SLOT_MASK);\n'
    '  } else {',
    '  __atomic_fetch_add (&armcpu_core_sgi_sent[peer->logicalId & ARMCPU_SMP_SLOT_MASK], 1U, __ATOMIC_RELAXED);\n'
    '  if (gMmioSgi && peer->redist != 0) {\n'
    '    __asm__ volatile ("dsb ishst" ::: "memory");\n'
    '    write32 (peer->redist + 0x10000, 0x200, 1U);\n'
    '    __asm__ volatile ("dsb sy" ::: "memory");\n'
    '  } else if (gSpiIpi) {\n'
    '    spiIpiSend (gDist, peer->logicalId & ARMCPU_SMP_SLOT_MASK);\n'
    '  } else {',
    'mmio-sgi-send',
)

# 4. Clean cpu_ttep and sysreg_restore to DRAM before PSCI CPU_ON (secondary starts with MMU/caches off).
patch_once(
    '  cleanToMemory (const_boot_args, 0x1000);\n'
    '  armcpu_smp_step[logicalId] = 4;',
    '  cleanToMemory (const_boot_args, 0x1000);\n'
    '  unsigned cleanData = 1;\n'
    '  PE_parse_boot_argn ("armcpu-clean-reset-data", &cleanData, sizeof (cleanData));\n'
    '  if (cleanData) {\n'
    '    cleanToMemory (&cpu_ttep, sizeof (cpu_ttep));\n'
    '    cleanToMemory (sysreg_restore, 64);\n'
    '  }\n'
    '  armcpu_smp_step[logicalId] = 4;',
    'startcpu-clean-reset-data',
)

cpp.write_text(text)
print('apply-fydetab-armcpu-patches: OK')
