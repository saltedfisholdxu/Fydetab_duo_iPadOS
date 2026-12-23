## @file
#
#  UniXNU hosted in upstream edk2-rk3588 firmware for Fydetab Duo (RK3588S).
#
#  Key differences from upstream Platform/FydeInnovations/FydetabDuo/FydetabDuo.dsc:
#    1. ArmPlatformLib -> UniXNUPlatformLib (EL2 -> EL1 drop in SEC for DarwinBoot);
#    2. PcdDisplayRotationDefault = 0 (exposes linear BGRX 1600x2560 GOP framebuffer;
#       upstream's 90 forces PixelBltOnly which DarwinBoot rejects);
#    3. PcdImageLargeAddressLoad = FALSE + ACPI --sort-section=name (keeps the 4 GiB
#       bank above 0x100000000 intact and PPTT/DSDT valid under CLANGDWARF);
#    4. RockchipPlatformLib enables POGO_EN_SOC (GPIO0_D0) in UsbPortPowerEnable() so
#       the magnetic folio keyboard (1c4f:007c via GL852G Hub) works in the UEFI menu;
#    5. Adds UniXNU boot manager, UniXNUDxe, DarwinBoot and UniXNUMemMapDxe (with
#       optional ESP boot-diag.txt capture for serial-less bring-up).
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#
##

[Defines]
  PLATFORM_NAME                  = UniXNUFydetabDuo
  PLATFORM_VENDOR                = FydeInnovations
  PLATFORM_GUID                  = de3232fb-1716-4f63-a8fe-67a623ae5297
  PLATFORM_VERSION               = 0.2
  DSC_SPECIFICATION              = 0x00010019
  OUTPUT_DIRECTORY               = Build/$(PLATFORM_NAME)
  VENDOR_DIRECTORY               = Platform/$(PLATFORM_VENDOR)
  PLATFORM_DIRECTORY             = $(PLATFORM_NAME)
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = Silicon/Rockchip/RK3588/RK3588.fdf
  RK_PLATFORM_FVMAIN_MODULES     = UniXNUFydetabDuo.Modules.fdf.inc

  # Fydetab Duo has no GMAC, no HDMI, no AHCI SATA, and no SPI NOR flash.
  # Zero-Brick eMMC Redline: disable RK_EMMC_ENABLE so UEFI ConnectAll never touches
  # internal eMMC (/dev/mmcblk0, 0xfe2e0000) or mounts FydeOS's 12 eMMC partitions.
  DEFINE RK3588_GMAC_ENABLE      = FALSE
  DEFINE RK_RTC8563_ENABLE       = TRUE
  DEFINE RK_DW_HDMI_QP_ENABLE    = FALSE
  DEFINE RK_NOR_FLASH_ENABLE     = FALSE
  DEFINE RK_EMMC_ENABLE          = FALSE
  DEFINE RK_AHCI_ENABLE          = FALSE
  DEFINE RK_AMD_GOP_ENABLE       = FALSE
  DEFINE RK_X86_EMULATOR_ENABLE  = FALSE
  DEFINE NETWORK_ENABLE          = FALSE

  # Default GPU rail at 0.75 V (Rockchip OPP up to 800 MHz); override via -D GPU_RAIL_UV=...
  DEFINE GPU_RAIL_UV             = 750000

  # Optional unattended hardware watchdog (disabled by default on a tablet with physical power button)
!ifndef ENABLE_BOOT_WDT
  DEFINE ENABLE_BOOT_WDT         = FALSE
!endif

  # Phase 1 MEMMAP/boot-diag.txt timer logger (disabled by default in Phase 3 so TPL_CALLBACK
  # timers never collide with FatDxe/UsbBusDxe during UniXNUConnectAll/ConfigLoad)
!ifndef ENABLE_MEMMAP_DIAG
  DEFINE ENABLE_MEMMAP_DIAG      = FALSE
!endif

!include Silicon/Rockchip/RK3588/RK3588SPlatform.dsc.inc

[LibraryClasses.common]
  RockchipPlatformLib|$(PLATFORM_DIRECTORY)/Library/RockchipPlatformLib/RockchipPlatformLib.inf
  ArmPlatformLib|$(PLATFORM_DIRECTORY)/Library/UniXNUPlatformLib/UniXNUPlatformLib.inf
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf

[BuildOptions]
  *_CLANGDWARF_*_CC_FLAGS = -Wno-error=tautological-constant-out-of-range-compare -Wno-error=sometimes-uninitialized -Wno-error=non-literal-null-conversion -Wno-error=c23-extensions -Wno-error=shift-negative-value -DGPU_RAIL_UV=$(GPU_RAIL_UV)

[PcdsFixedAtBuild.common]
  # SMBIOS platform config
  gRockchipTokenSpaceGuid.PcdPlatformName|"Fydetab Duo (UniXNU)"
  gRockchipTokenSpaceGuid.PcdPlatformVendorName|"Fyde Innovations"
  gRockchipTokenSpaceGuid.PcdFamilyName|"Fydetab"
  gRockchipTokenSpaceGuid.PcdProductUrl|"https://fydetabduo.com/"
  gRockchipTokenSpaceGuid.PcdDeviceTreeName|"rk3588s-fydetab-duo"

  # Keep the 4 GiB RAM bank at 0x100000000 contiguous (prevents high-linked drivers splitting it)
  gEfiMdeModulePkgTokenSpaceGuid.PcdImageLargeAddressLoad|FALSE

  # I2C (identical to upstream FydetabDuo.dsc)
  gRockchipTokenSpaceGuid.PcdI2cSlaveAddresses|{ 0x42, 0x43, 0x50, 0x51, 0x11 }
  gRockchipTokenSpaceGuid.PcdI2cSlaveBuses|{ 0x0, 0x0, 0x6, 0x6, 0x7 }
  gRockchipTokenSpaceGuid.PcdI2cSlaveBusesRuntimeSupport|{ FALSE, FALSE, FALSE, TRUE, FALSE }
  gRockchipTokenSpaceGuid.PcdRk860xRegulatorAddresses|{ 0x42, 0x43 }
  gRockchipTokenSpaceGuid.PcdRk860xRegulatorBuses|{ 0x0, 0x0 }
  gRockchipTokenSpaceGuid.PcdRk860xRegulatorTags|{ $(SCMI_CLK_CPUB01), $(SCMI_CLK_CPUB23) }
  gPcf8563RealTimeClockLibTokenSpaceGuid.PcdI2cSlaveAddress|0x51
  gRockchipTokenSpaceGuid.PcdRtc8563Bus|0x6

  # Combo PIPE PHY 0 -> PCIe (AP6275P Wi-Fi)
  gRK3588TokenSpaceGuid.PcdComboPhy0ModeDefault|$(COMBO_PHY_MODE_PCIE)

  # USB/DP Combo PHY 0 (USB-C OTG0 + DP0)
  gRK3588TokenSpaceGuid.PcdUsbDpPhy0Supported|TRUE
  gRK3588TokenSpaceGuid.PcdDp0LaneMux|{ 0x2, 0x3 }

  # I2S0 (ES8388)
  gRK3588TokenSpaceGuid.PcdI2S0Supported|TRUE

  # microSD card detect polarity is inverted on Fydetab Duo
  gRockchipTokenSpaceGuid.PcdRkSdmmcCardDetectBroken|TRUE

  # Display: DP0 + MIPI DSI0 (CSOT 1600x2560 1/3 DSC).
  # MUST be 0 (native portrait) so LcdGraphicsOutputDxe exposes linear BGRX8888
  # instead of PixelBltOnly, which DarwinBoot requires.
  gRK3588TokenSpaceGuid.PcdDisplayConnectors|{CODE({
    VOP_OUTPUT_IF_DP0,
    VOP_OUTPUT_IF_MIPI0
  })}
  gRK3588TokenSpaceGuid.PcdDisplayRotationDefault|0

  # Keep DEBUG_PRINT_ENABLED (0x02) for UniXNULog while disabling DEBUG_ASSERT_ENABLED (0x01)
  # silent serial CpuDeadLoop() and CLEAR_MEMORY_ENABLED (0x08) 0xAF page-wipe stalls.
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x02

  # UniXNU verbose boot manager logs
  gUniXNUPkgTokenSpaceGuid.PcdUniXNUDebugLevel|0x00000040

[Components.common]
  # ACPI Support (upstream FydetabDuo tables with section sort fix for CLANGDWARF PPTT)
  Platform/FydeInnovations/FydetabDuo/AcpiTables/AcpiTables.inf {
    <BuildOptions>
      *_CLANGDWARF_AARCH64_ASLDLINK_FLAGS = -Wl,--sort-section=name
  }

  # Vendor Device Tree blob
  Platform/FydeInnovations/FydetabDuo/DeviceTree/Vendor.inf

  # Splash screen logo
  Platform/FydeInnovations/FydetabDuo/Drivers/LogoDxe/LogoDxe.inf

  # UniXNU boot manager, registrar, and DarwinBoot XNU loader
  UniXNUPkg/Application/UniXNU/UniXNU.inf {
    <LibraryClasses>
      DebugLib|MdePkg/Library/UefiDebugLibStdErr/UefiDebugLibStdErr.inf
  }
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf {
    <LibraryClasses>
      DebugLib|MdePkg/Library/UefiDebugLibStdErr/UefiDebugLibStdErr.inf
  }
  DarwinBootPkg/Driver/DarwinBoot.inf {
    <LibraryClasses>
      DebugLib|MdePkg/Library/UefiDebugLibStdErr/UefiDebugLibStdErr.inf
  }

!if $(ENABLE_BOOT_WDT) == TRUE
  $(PLATFORM_DIRECTORY)/BootWdt/UniXNUBootWdtDxe.inf
!endif

!if $(ENABLE_MEMMAP_DIAG) == TRUE
  # Logs UEFI memory map + GOP framebuffer geometry to serial AND ESP:\EFI\UniXNU\boot-diag.txt
  $(PLATFORM_DIRECTORY)/MemMap/UniXNUMemMapDxe.inf
!endif
