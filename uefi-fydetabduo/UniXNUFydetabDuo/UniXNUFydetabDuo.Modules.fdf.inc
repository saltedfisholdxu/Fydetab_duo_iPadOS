## @file
#
#  Main firmware volume module list for UniXNU Fydetab Duo.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#
##

  # ACPI Support
  INF RuleOverride = ACPITABLE Platform/FydeInnovations/FydetabDuo/AcpiTables/AcpiTables.inf

  # Device Tree Support
  INF RuleOverride = DTB Platform/FydeInnovations/FydetabDuo/DeviceTree/Vendor.inf

  # Splash screen logo
  INF Platform/FydeInnovations/FydetabDuo/Drivers/LogoDxe/LogoDxe.inf

  # UniXNU trio (order matters: UniXNU app + registrar + DarwinBoot loader protocol)
  INF UniXNUPkg/Application/UniXNU/UniXNU.inf
  INF UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  INF DarwinBootPkg/Driver/DarwinBoot.inf

!if $(ENABLE_BOOT_WDT) == TRUE
  INF $(PLATFORM_DIRECTORY)/BootWdt/UniXNUBootWdtDxe.inf
!endif

!if $(ENABLE_MEMMAP_DIAG) == TRUE
  # UEFI memory map + GOP diagnostic logger (serial + ESP:\EFI\UniXNU\boot-diag.txt)
  INF $(PLATFORM_DIRECTORY)/MemMap/UniXNUMemMapDxe.inf
!endif
