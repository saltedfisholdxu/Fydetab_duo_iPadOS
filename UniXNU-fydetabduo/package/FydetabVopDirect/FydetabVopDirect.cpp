// SPDX-License-Identifier: BSD-2-Clause-Patent
// RK3588 VOP2 zero-copy scanout for Fyde Innovations Fydetab Duo (1600x2560 MIPI DSI0 + DSC0).
// Derived from UniXNU-rk3588-common Rk3588VopDirect.cpp with two Fydetab Duo upgrades:
//   1. 32 MiB IOVA slots (8 x 32 MiB = 0xF0000000..0xFFFFFFFF) so 1600x2560x4 (15.625 MiB + any GPU alignment) fits with headroom.
//   2. Automatic Esmart0..3 + VP2/VP3 detection from live UEFI VOP2 registers (MST == video.v_baseAddr, DSP_IF_EN bit 20 MIPI0_MUX),
//      overridable via rk3588-vop-esmart / rk3588-vop-vp.
#include "FydetabVopDirect.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <mach/vm_param.h>
extern "C" void pmap_set_cache_attributes(unsigned int pn, unsigned int attributes);

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" unsigned int ml_phys_read_word(vm_offset_t paddr);
extern "C" void flush_dcache64(unsigned long long addr, unsigned count, int phys);
extern "C" bool mali_clean_caches(void);
extern "C" uint64_t evb10_fb_base;
extern "C" uint32_t evb10_fb_row;
extern "C" int (*evb10_direct_pixel_hook)(uint64_t byteOffset, uint32_t *value);

namespace {

constexpr uint64_t kVopPhys = 0xfdd90000ULL;
constexpr uint32_t kVopSize = 0x10000, kMmuBank[2] = {0x7e00, 0x7f00};
// 960 x 4 MiB = 0x00000000..0xEFFFFFFF identity map (covers UEFI GOP at 0xE6C20000).
// Remaining 64 DTEs (0xF0000000..0xFFFFFFFF) = 8 slots x 32 MiB (8192 pages/slot).
constexpr uint32_t kIovaSlotBase = 0xf0000000U, kIovaSlotBytes = 0x02000000U, kIovaSlots = 8;
constexpr uint32_t kIdentityTables = 960;
// VOP2 registers: CFG_DONE @ 0x000, DSP_IF_EN @ 0x028 (MIPI0_EN=bit 6, MIPI0_MUX=bit 20: 0=VP2, 1=VP3).
// Esmart0 REGION0 CTRL @ 0x1810, YRGB_MST @ 0x1814, VIR @ 0x181c; each Esmart is +0x200.
constexpr uint32_t kVopCfgDone = 0x000;
constexpr uint32_t kVopDspIfEn = 0x028;
constexpr uint32_t kEsmart0Ctrl = 0x1810, kEsmart0Mst = 0x1814, kEsmart0Vir = 0x181c;

volatile uint8_t *vopRegs;
IOBufferMemoryDescriptor *vopTables;
uint32_t *vopDt, *vopPt;
uint64_t vopTablesPhys;
bool vopDirectReady, vopDirectTried;
uint32_t vopWinMst, vopWinVir, vopCommit;
uint32_t vopFlipIova, vopFlipStride, vopShownIova, vopShownStride;
volatile bool vopConsoleView = false;
bool vopConsoleToggleAllowed = false;
uint32_t vopSavedGuiIova = 0, vopSavedGuiStride = 0;
uint64_t vopSlotPages[kIovaSlots][kIovaSlotBytes / 4096];
uint32_t vopSlotCount[kIovaSlots];

inline uint32_t vopRead(uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(vopRegs + off); }
inline void vopWrite(uint32_t off, uint32_t value) { *reinterpret_cast<volatile uint32_t *>(vopRegs + off) = value; }
inline uint32_t mmuRead(unsigned bank, uint32_t off) { return vopRead(kMmuBank[bank] + off); }
inline void mmuWrite(unsigned bank, uint32_t off, uint32_t value) { vopWrite(kMmuBank[bank] + off, value); }
void mmuCommand(uint32_t command) { for (unsigned b = 0; b < 2; ++b) mmuWrite(b, 0x08, command); }

bool mmuWait(uint32_t mask, uint32_t value) {
	for (unsigned i = 0; i < 10000; ++i) {
		if ((mmuRead(0, 0x04) & mask) == value && (mmuRead(1, 0x04) & mask) == value) return true;
		IODelay(10);
	}
	return false;
}

inline uint32_t mmuEntry(uint64_t pa, uint32_t flags) {
	uint64_t v = (pa & 0xfffff000ULL) | ((pa & 0xf00000000ULL) >> 24) | ((pa & 0xf000000000ULL) >> 32);
	return uint32_t(v & 0xfffffff0ULL) | flags;
}
inline uint64_t tablePhys(uint32_t index) { return vopTablesPhys + 4096ULL * (1 + index); }

// CFG_DONE_EN | BIT(vp) | (BIT(vp) << 16)
inline uint32_t cfgDoneForVp(unsigned vp) {
	return 0x8000U | (1U << vp) | (1U << (vp + 16));
}

void selectWindow(void) {
	PE_Video video = {};
	const uint32_t gopBase = (!PE_current_console(&video) && video.v_baseAddr) ? uint32_t(video.v_baseAddr) : 0;
	const uint32_t ifEn = vopRead(kVopDspIfEn);

	unsigned autoEsmart = 2;
	bool foundExact = false, foundEnabled = false;
	for (unsigned e = 0; e < 4; ++e) {
		const uint32_t ctrl = vopRead(kEsmart0Ctrl + e * 0x200);
		const uint32_t mst = vopRead(kEsmart0Mst + e * 0x200);
		const uint32_t vir = vopRead(kEsmart0Vir + e * 0x200);
		printf("fydetab: vop-direct: Esmart%u ctrl=%08x mst=%08x vir=%08x\n", e, ctrl, mst, vir);
		if ((ctrl & 1U) && gopBase && mst == gopBase) {
			autoEsmart = e;
			foundExact = true;
		} else if (!foundExact && !foundEnabled && (ctrl & 1U) && mst != 0) {
			autoEsmart = e;
			foundEnabled = true;
		}
	}
	// RK3588 DSP_IF_EN (0x028): MIPI0_EN = bit 6, MIPI0_MUX = bit 20 (0 -> VP2, 1 -> VP3)
	unsigned autoVp = 2;
	if (ifEn & (1U << 6)) {
		autoVp = ((ifEn >> 20) & 1U) ? 3U : 2U;
	}

	unsigned esmart = autoEsmart, vp = autoVp;
	const bool forcedEsmart = PE_parse_boot_argn("rk3588-vop-esmart", &esmart, sizeof(esmart));
	const bool forcedVp = PE_parse_boot_argn("rk3588-vop-vp", &vp, sizeof(vp));
	if (esmart > 3) esmart = autoEsmart;
	if (vp > 3) vp = autoVp;
	vopWinMst = kEsmart0Mst + esmart * 0x200;
	vopWinVir = kEsmart0Vir + esmart * 0x200;
	vopCommit = cfgDoneForVp(vp);
	printf("fydetab: vop-direct: IF_EN=%08x gop=%08x -> Esmart%u(%s) MST %#x VIR %#x VP%u(%s) cfg_done %#x\n",
		ifEn, gopBase, esmart, forcedEsmart ? "arg" : (foundExact ? "match" : "auto"),
		vopWinMst, vopWinVir, vp, forcedVp ? "arg" : "auto", vopCommit);
}

static int vopDirectPixel(uint64_t byteOffset, uint32_t *value);

} // namespace

volatile uint32_t evb10_vop_direct_stats[8];
volatile uint32_t evb10_vop_check[8];
volatile uint64_t evb10_vop_check_at;

extern "C" bool evb10_vop_direct_init(void) {
	if (vopDirectReady) return true;
	if (vopDirectTried) return false;
	vopDirectTried = true;
	vopRegs = reinterpret_cast<volatile uint8_t *>(ml_io_map(kVopPhys, kVopSize));
	if (!vopRegs) {
		evb10_vop_direct_stats[0] = 2;
		printf("fydetab: vop-direct: no mapping of the VOP\n");
		return false;
	}
	selectWindow();
	const uint32_t before[2] = {mmuRead(0, 0x04), mmuRead(1, 0x04)};
	const uint64_t bytes = 4096ULL * (1 + 1024);
	vopTables = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) |
			kIOMemoryPhysicallyContiguous | kIOMapInhibitCache,
		bytes, 0x000000ffffffffffULL & ~0xfffULL);
	if (!vopTables) {
		vopTables = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) |
				kIOMemoryPhysicallyContiguous | kIOMapInhibitCache,
			bytes, 0x00000000fffff000ULL);
	}
	if (!vopTables) {
		evb10_vop_direct_stats[0] = 2;
		printf("fydetab: vop-direct: no %llu contiguous bytes for the page tables\n", bytes);
		return false;
	}
	IOByteCount length = 0;
	if (vopTables->prepare() != kIOReturnSuccess) {
		evb10_vop_direct_stats[0] = 2;
		printf("fydetab: vop-direct: the page tables could not be wired\n");
		return false;
	}
	vopTablesPhys = vopTables->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
	vopDt = static_cast<uint32_t *>(vopTables->getBytesNoCopy());
	if (!vopDt || !vopTablesPhys || length < bytes || (vopTablesPhys & 0xfff) || vopTablesPhys + bytes > (1ULL << 40)) {
		evb10_vop_direct_stats[0] = 2;
		printf("fydetab: vop-direct: tables at %#llx, %llu contiguous bytes of %llu: not usable\n",
			vopTablesPhys, (uint64_t)length, bytes);
		return false;
	}
	vopPt = vopDt + 1024;
	for (uint64_t i = 0; i < bytes >> PAGE_SHIFT; ++i)
		pmap_set_cache_attributes((unsigned int)((vopTablesPhys >> PAGE_SHIFT) + i), 0x6U);
	for (uint32_t d = 0; d < 1024; ++d) {
		vopDt[d] = mmuEntry(tablePhys(d), 1);
		uint32_t *pt = vopPt + 1024ULL * d;
		for (uint32_t i = 0; i < 1024; ++i)
			pt[i] = d < kIdentityTables ? mmuEntry((uint64_t(d) << 22) | (uint64_t(i) << 12), 3) : 0;
	}
	__asm__ volatile("dsb sy\n\tisb" ::: "memory");
	if ((before[0] & 1) && (before[1] & 1)) {
		mmuCommand(2);
		if (!mmuWait(0x4, 0x4)) {
			printf("fydetab: vop-direct: stall timed out (status %08x %08x)\n", mmuRead(0, 0x04), mmuRead(1, 0x04));
			evb10_vop_direct_stats[0] = 2;
			return false;
		}
	}
	mmuCommand(6);
	IODelay(100);
	for (unsigned b = 0; b < 2; ++b) {
		mmuWrite(b, 0x00, mmuEntry(vopTablesPhys, 1));
		mmuWrite(b, 0x08, 4);
		mmuWrite(b, 0x1c, 0);
		mmuWrite(b, 0x24, mmuRead(b, 0x24) | 0x80000000U);
	}
	mmuCommand(0);
	const bool paging = mmuWait(0x1, 0x1);
	for (unsigned b = 0; b < 2; ++b)
		if (mmuRead(b, 0x04) & 0x4) mmuWrite(b, 0x08, 3);
	mmuWait(0x4, 0);
	evb10_vop_direct_stats[1] = mmuRead(0, 0x04);
	evb10_vop_direct_stats[2] = mmuRead(1, 0x04);
	printf("fydetab: vop-direct: IOMMU status %08x %08x -> %08x %08x (paging %s), tables %#llx, win %08x vir %08x\n",
		before[0], before[1], mmuRead(0, 0x04), mmuRead(1, 0x04), paging ? "on" : "NOT ON", vopTablesPhys,
		vopRead(vopWinMst), vopRead(vopWinVir));
	if (!paging) {
		evb10_vop_direct_stats[0] = 2;
		return false;
	}
	vopDirectReady = true;
	evb10_vop_direct_stats[0] = 1;
	evb10_direct_pixel_hook = &vopDirectPixel;
	unsigned keep = 0;
	if (!PE_parse_boot_argn("fydetab-vc-keep", &keep, sizeof(keep)) || !keep)
		PE_parse_boot_argn("opi5-vc-keep", &keep, sizeof(keep));
	vopConsoleToggleAllowed = (keep != 0);
	if (vopConsoleToggleAllowed)
		printf("fydetab: vop-direct: press PrtScr/F12 anytime to toggle live console log\n");
	return true;
}

extern "C" void evb10_vop_direct_boot(uint32_t *iova, uint32_t *stride) {
	if (evb10_fb_base && evb10_fb_row) {
		*iova = uint32_t(evb10_fb_base);
		*stride = evb10_fb_row;
		return;
	}
	PE_Video video = {};
	if (!PE_current_console(&video) && video.v_baseAddr && video.v_rowBytes) {
		*iova = uint32_t(video.v_baseAddr);
		*stride = uint32_t(video.v_rowBytes);
		return;
	}
	*iova = 0;
	*stride = 0;
}

extern "C" uint32_t evb10_vop_direct_map(unsigned slot, const uint64_t *pages, unsigned count) {
	if (!vopDirectReady || slot >= kIovaSlots || !count || count > kIovaSlotBytes / 4096) return 0;
	const uint32_t iova = kIovaSlotBase + slot * kIovaSlotBytes;
	uint32_t *pt = vopPt + 1024ULL * (iova >> 22);
	for (unsigned i = 0; i < kIovaSlotBytes / 4096; ++i)
		pt[i] = i < count ? mmuEntry(pages[i], 3) : 0;
	for (unsigned i = 0; i < count; ++i) vopSlotPages[slot][i] = pages[i];
	vopSlotCount[slot] = count;
	__asm__ volatile("dsb sy" ::: "memory");
	mmuCommand(2);
	if (!mmuWait(0x4, 0x4)) evb10_vop_direct_stats[4] = evb10_vop_direct_stats[4] + 1;
	mmuCommand(4);
	mmuCommand(3);
	evb10_vop_direct_stats[3] = evb10_vop_direct_stats[3] + 1;
	return iova;
}

extern "C" void evb10_vop_direct_flip(uint32_t iova, uint32_t stride) {
	if (iova >= kIovaSlotBase) {
		vopSavedGuiIova = iova;
		vopSavedGuiStride = stride;
	}
	if (vopConsoleView) {
		vopFlipIova = iova;
		vopFlipStride = stride;
		return;
	}
	vopWrite(vopWinMst, iova);
	vopWrite(vopWinVir, stride / 4);
	__asm__ volatile("dsb sy" ::: "memory");
	vopFlipIova = iova;
	vopFlipStride = stride;
	if (iova < kIovaSlotBase) vopShownIova = iova;
	vopWrite(kVopCfgDone, vopCommit);
	__asm__ volatile("dsb sy" ::: "memory");
}

extern "C" bool evb10_vop_direct_latched(void) {
	if (vopConsoleView) {
		vopShownStride = vopFlipStride;
		vopShownIova = vopFlipIova;
		return true;
	}
	const bool latched = vopRead(vopWinMst) == vopFlipIova;
	if (latched) {
		vopShownStride = vopFlipStride;
		vopShownIova = vopFlipIova;
	}
	return latched;
}

extern "C" void fydetab_vop_console_toggle(void) {
	if (!vopDirectReady || !vopConsoleToggleAllowed) return;
	const bool show = !vopConsoleView;
	vopConsoleView = show;
	__asm__ volatile("dmb ish" ::: "memory");
	uint32_t targetIova = 0, targetStride = 0;
	if (show) {
		evb10_vop_direct_boot(&targetIova, &targetStride);
	} else if (vopSavedGuiIova && vopSavedGuiStride) {
		targetIova = vopSavedGuiIova;
		targetStride = vopSavedGuiStride;
	} else {
		evb10_vop_direct_boot(&targetIova, &targetStride);
	}
	if (!targetIova || !targetStride) return;
	vopWrite(vopWinMst, targetIova);
	vopWrite(vopWinVir, targetStride / 4);
	__asm__ volatile("dsb sy" ::: "memory");
	vopWrite(kVopCfgDone, vopCommit);
	__asm__ volatile("dsb sy" ::: "memory");
}

namespace {
static int vopDirectPixel(uint64_t byteOffset, uint32_t *value) {
	const uint32_t iova = vopShownIova, rowBytes = evb10_fb_row ? evb10_fb_row : vopShownStride;
	if (iova < kIovaSlotBase || !rowBytes || !vopShownStride) return 0;
	const uint32_t slot = (iova - kIovaSlotBase) / kIovaSlotBytes;
	if (slot >= kIovaSlots) return 0;
	const uint64_t at = uint64_t(iova - kIovaSlotBase - slot * kIovaSlotBytes) +
		(byteOffset / rowBytes) * vopShownStride + byteOffset % rowBytes;
	if ((at >> 12) >= vopSlotCount[slot]) return 0;
	*value = ml_phys_read_word(vm_offset_t(vopSlotPages[slot][at >> 12] + (at & 0xfff)));
	return 1;
}
} // namespace

extern "C" void evb10_vop_direct_check(uint32_t iova) {
	if (!vopDirectReady || iova < kIovaSlotBase) return;
	const uint32_t slot = (iova - kIovaSlotBase) / kIovaSlotBytes;
	if (slot >= kIovaSlots || !vopSlotCount[slot]) return;
	constexpr unsigned kSamples = 512;
	static uint32_t before[kSamples];
	static uint64_t where[kSamples];
	const uint64_t bytes = uint64_t(vopSlotCount[slot]) * 4096;
	const uint64_t step = (bytes / kSamples) & ~uint64_t(3);
	const uint64_t shift = (uint64_t(evb10_vop_check[0]) * 52) & 0x3f;
	for (unsigned i = 0; i < kSamples; ++i) {
		const uint64_t at = ((uint64_t(i) * step + shift) % bytes) & ~uint64_t(3);
		const uint64_t pa = vopSlotPages[slot][at >> 12] + (at & 0xfff);
		where[i] = pa;
		flush_dcache64(pa & ~63ULL, 64, 1);
		before[i] = ml_phys_read_word(vm_offset_t(pa));
	}
	const bool cleaned = mali_clean_caches();
	uint32_t changed = 0;
	for (unsigned i = 0; i < kSamples; ++i) {
		flush_dcache64(where[i] & ~63ULL, 64, 1);
		const uint32_t after = ml_phys_read_word(vm_offset_t(where[i]));
		if (after != before[i]) {
			if (!changed && !evb10_vop_check[2]) {
				evb10_vop_check[3] = before[i];
				evb10_vop_check[4] = after;
				evb10_vop_check_at = where[i];
			}
			++changed;
		}
	}
	evb10_vop_check[0] = evb10_vop_check[0] + 1;
	evb10_vop_check[1] = evb10_vop_check[1] + kSamples;
	evb10_vop_check[2] = evb10_vop_check[2] + changed;
	if (!cleaned) evb10_vop_check[5] = evb10_vop_check[5] + 1;
}
