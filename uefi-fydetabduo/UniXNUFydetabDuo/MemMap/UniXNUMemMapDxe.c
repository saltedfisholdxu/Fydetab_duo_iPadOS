/** @file
  The UEFI memory map & hardware diagnostic logger for Fydetab Duo bring-up.

  1. Prints MEMMAP: blocks to the serial console on every change and at ExitBootServices
     (identical format to uefi-orangepi5's UniXNUMemMapDxe).
  2. While Boot Services are active, writes a complete diagnostic snapshot (EL level,
     GOP PixelFormat/Resolution/FrameBufferBase, USB/Input/BlockIO device counts +
     USB VID:PID list, and full MEMMAP) to \EFI\UniXNU\boot-diag.txt on the ESP volume.
     This lets us collect 100% exact MEMMAP & GOP values without soldering UART first!

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/UsbIo.h>

typedef struct {
  UINT32  Magic;
  INT32   CmdModeRc;
  UINT32  CmdModeStatus;
  INT32   ParseRc;
  INT32   SendRc;
  UINT32  CmdsSent;
  UINT32  CmdsTotal;
  INT32   VidModeRc;
  UINT32  VidModeStatus;
  UINT32  LaneHsRate;
  UINT32  DscEnable;
  UINT64  MipiPixelRate;
} DSI2_DIAG_RECORD;

STATIC EFI_GUID  mDsi2DiagGuid = {
  0x8e4c1a20, 0x5b3f, 0x4d91, { 0x9a, 0x2c, 0x71, 0x04, 0x55, 0x88, 0x3e, 0x11 }
};

STATIC UINT8      mMap[SIZE_64KB] __attribute__ ((aligned (16)));
STATIC CHAR8      mReport[SIZE_32KB];
STATIC UINTN      mReportLen;
STATIC UINT64     mLast;
STATIC BOOLEAN    mDiagPersisted;
STATIC EFI_EVENT  mTimer;
STATIC EFI_EVENT  mDiagTimer;
STATIC EFI_EVENT  mReadyToBoot;
STATIC EFI_EVENT  mExit;

STATIC
VOID
ReportAppend (
  IN CONST CHAR8  *Fmt,
  ...
  )
{
  VA_LIST  Args;
  UINTN    Rem;
  UINTN    Written;

  if (mReportLen + 1 >= sizeof (mReport)) {
    return;
  }

  Rem = sizeof (mReport) - mReportLen;
  VA_START (Args, Fmt);
  Written = AsciiVSPrint (mReport + mReportLen, Rem, Fmt, Args);
  VA_END (Args);
  mReportLen += Written;
}

STATIC
CONST CHAR8 *
TypeName (
  IN UINT32  Type
  )
{
  switch (Type) {
    case EfiReservedMemoryType:      return "reserved";
    case EfiLoaderCode:              return "loader code";
    case EfiLoaderData:              return "loader data";
    case EfiBootServicesCode:        return "boot services code";
    case EfiBootServicesData:        return "boot services data";
    case EfiRuntimeServicesCode:     return "runtime code";
    case EfiRuntimeServicesData:     return "runtime data";
    case EfiConventionalMemory:      return "free";
    case EfiUnusableMemory:          return "unusable";
    case EfiACPIReclaimMemory:       return "acpi reclaim";
    case EfiACPIMemoryNVS:           return "acpi nvs";
    case EfiMemoryMappedIO:          return "mmio";
    case EfiMemoryMappedIOPortSpace: return "mmio port";
    case EfiPalCode:                 return "pal";
    case EfiPersistentMemory:        return "persistent";
    default:                         return "other";
  }
}

STATIC
CONST CHAR8 *
PixelFormatName (
  IN EFI_GRAPHICS_PIXEL_FORMAT  Fmt
  )
{
  switch (Fmt) {
    case PixelRedGreenBlueReserved8BitPerColor: return "RGBX8888 (0)";
    case PixelBlueGreenRedReserved8BitPerColor: return "BGRX8888 (1) [OK for DarwinBoot]";
    case PixelBitMask:                          return "BitMask (2)";
    case PixelBltOnly:                          return "PixelBltOnly (3) [REJECTED by DarwinBoot!]";
    default:                                    return "Unknown";
  }
}

STATIC
VOID
PersistDiagToEsp (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            HandleCount;
  UINTN                            Idx;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *Dir;
  EFI_FILE_PROTOCOL                *File;
  UINTN                            WriteSize;

  Handles     = NULL;
  HandleCount = 0;
  Status      = gBS->LocateHandleBuffer (
                       ByProtocol,
                       &gEfiSimpleFileSystemProtocolGuid,
                       NULL,
                       &HandleCount,
                       &Handles
                       );
  if (EFI_ERROR (Status) || (HandleCount == 0)) {
    return;
  }

  for (Idx = 0; Idx < HandleCount; Idx++) {
    Status = gBS->HandleProtocol (Handles[Idx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (Status) || (Fs == NULL)) {
      continue;
    }

    Root = NULL;
    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status) || (Root == NULL)) {
      continue;
    }

    // Only write to a volume that already has \EFI\UniXNU (our SD ESP)
    Dir    = NULL;
    Status = Root->Open (Root, &Dir, L"EFI\\UniXNU", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    if (!EFI_ERROR (Status) && (Dir != NULL)) {
      File   = NULL;
      Status = Dir->Open (
                      Dir,
                      &File,
                      L"boot-diag.txt",
                      EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                      0
                      );
      if (!EFI_ERROR (Status) && (File != NULL)) {
        // Delete existing then recreate so shorter writes don't leave trailing garbage
        File->Delete (File);
        File   = NULL;
        Status = Dir->Open (
                        Dir,
                        &File,
                        L"boot-diag.txt",
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                        0
                        );
        if (!EFI_ERROR (Status) && (File != NULL)) {
          WriteSize = mReportLen;
          Status    = File->Write (File, &WriteSize, mReport);
          File->Flush (File);
          File->Close (File);
          if (!EFI_ERROR (Status)) {
            mDiagPersisted = TRUE;
            DEBUG ((DEBUG_ERROR, "MEMMAP: saved %lu bytes to \\EFI\\UniXNU\\boot-diag.txt\n", (UINT64)WriteSize));
          }
        }
      }

      Dir->Close (Dir);
    }

    Root->Close (Root);
    if (mDiagPersisted) {
      break;
    }
  }

  gBS->FreePool (Handles);
}

STATIC
VOID
AppendHardwareSummary (
  VOID
  )
{
  EFI_STATUS                    Status;
  EFI_HANDLE                    *Handles;
  UINTN                         Count;
  UINTN                         Idx;
  UINT64                        CurrentEl;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  EFI_USB_IO_PROTOCOL           *UsbIo;
  EFI_USB_DEVICE_DESCRIPTOR     DevDesc;

  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (CurrentEl));
  ReportAppend ("=== UniXNU Fydetab Duo Phase 1 UEFI Diagnostics ===\n");
  ReportAppend ("CurrentEL: EL%lu\n", (UINT64)((CurrentEl >> 2) & 3));

  // GOP summary
  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles);
  ReportAppend ("\n--- GOP (%lu handles) ---\n", (UINT64)(EFI_ERROR (Status) ? 0 : Count));
  if (!EFI_ERROR (Status) && (Handles != NULL)) {
    for (Idx = 0; Idx < Count; Idx++) {
      Gop = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop)) &&
          (Gop != NULL) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL))
      {
        ReportAppend (
          "GOP[%lu]: %ux%u pitch=%u fmt=%a fb=0x%lx size=0x%lx (mode %u/%u)\n",
          (UINT64)Idx,
          Gop->Mode->Info->HorizontalResolution,
          Gop->Mode->Info->VerticalResolution,
          Gop->Mode->Info->PixelsPerScanLine,
          PixelFormatName (Gop->Mode->Info->PixelFormat),
          (UINT64)Gop->Mode->FrameBufferBase,
          (UINT64)Gop->Mode->FrameBufferSize,
          Gop->Mode->Mode,
          Gop->Mode->MaxMode
          );
      }
    }

    gBS->FreePool (Handles);
  }

  // USB devices summary (verify GL852G 05e3:0610 & folio keyboard 1c4f:007c!)
  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiUsbIoProtocolGuid, NULL, &Count, &Handles);
  ReportAppend ("\n--- USB I/O (%lu handles) ---\n", (UINT64)(EFI_ERROR (Status) ? 0 : Count));
  if (!EFI_ERROR (Status) && (Handles != NULL)) {
    for (Idx = 0; Idx < Count; Idx++) {
      UsbIo = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiUsbIoProtocolGuid, (VOID **)&UsbIo)) &&
          (UsbIo != NULL))
      {
        if (!EFI_ERROR (UsbIo->UsbGetDeviceDescriptor (UsbIo, &DevDesc))) {
          ReportAppend (
            "USB[%lu]: %04x:%04x class=%02x/%02x/%02x\n",
            (UINT64)Idx,
            DevDesc.IdVendor,
            DevDesc.IdProduct,
            DevDesc.DeviceClass,
            DevDesc.DeviceSubClass,
            DevDesc.DeviceProtocol
            );
        }
      }
    }

    gBS->FreePool (Handles);
  }

  // SimpleTextIn & BlockIo counts
  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleTextInProtocolGuid, NULL, &Count, &Handles);
  ReportAppend ("\nSimpleTextIn handles: %lu\n", (UINT64)(EFI_ERROR (Status) ? 0 : Count));
  if (!EFI_ERROR (Status) && (Handles != NULL)) {
    gBS->FreePool (Handles);
  }

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  ReportAppend ("BlockIo handles: %lu\n", (UINT64)(EFI_ERROR (Status) ? 0 : Count));
  if (!EFI_ERROR (Status) && (Handles != NULL)) {
    gBS->FreePool (Handles);
  }

  // Live display / backlight / GPIO / CRU / VOP2 / DSC0 / DSI0 / DC-PHY0 hardware snapshot
  {
    DSI2_DIAG_RECORD  DsiDiag;
    UINTN             DiagSize = sizeof (DsiDiag);
    UINT32            PwmCnt0;
    UINT32            PwmCnt1;

    ReportAppend ("\n--- Display, Backlight & Clock Regs ---\n");
    if (!EFI_ERROR (gRT->GetVariable (L"Dsi2Diag", &mDsi2DiagGuid, NULL, &DiagSize, &DsiDiag)) &&
        (DiagSize == sizeof (DsiDiag)) && (DsiDiag.Magic == 0x44534932U))
    {
      ReportAppend (
        "DSI2_DIAG: cmdModeRc=%d (st=0x%x) parseRc=%d sendRc=%d cmds=%u/%u vidModeRc=%d (st=0x%x) lane=%uKbps dsc=%u ipiClk=%luHz\n",
        DsiDiag.CmdModeRc,
        DsiDiag.CmdModeStatus,
        DsiDiag.ParseRc,
        DsiDiag.SendRc,
        DsiDiag.CmdsSent,
        DsiDiag.CmdsTotal,
        DsiDiag.VidModeRc,
        DsiDiag.VidModeStatus,
        DsiDiag.LaneHsRate,
        DsiDiag.DscEnable,
        DsiDiag.MipiPixelRate
        );
    } else {
      ReportAppend ("DSI2_DIAG: variable not set\n");
    }

    ReportAppend (
      "GPIO4 (PWREN=PA3/b3, BL=PB2/b10): DR_L=0x%08x DDR_L=0x%08x EXT=0x%08x IOC_4B_L=0x%08x\n",
      MmioRead32 (0xFEC50000),
      MmioRead32 (0xFEC50008),
      MmioRead32 (0xFEC50070),
      MmioRead32 (0xFD5F8088)
      );
    ReportAppend (
      "GPIO3 (AVEE=PA6/b6, AVDD=PA7/b7, RST=PC6/b22): DR_L=0x%08x DR_H=0x%08x DDR_L=0x%08x DDR_H=0x%08x EXT=0x%08x\n",
      MmioRead32 (0xFEC40000),
      MmioRead32 (0xFEC40004),
      MmioRead32 (0xFEC40008),
      MmioRead32 (0xFEC4000C),
      MmioRead32 (0xFEC40070)
      );

    PwmCnt0 = MmioRead32 (0xFEBF0020);
    MicroSecondDelay (50);
    PwmCnt1 = MmioRead32 (0xFEBF0020);
    ReportAppend (
      "PWM14 (0xFEBF0020): CNT0=0x%08x CNT1=0x%08x PER=0x%08x DUTY=0x%08x CTRL=0x%08x GATE15=0x%08x\n",
      PwmCnt0,
      PwmCnt1,
      MmioRead32 (0xFEBF0024),
      MmioRead32 (0xFEBF0028),
      MmioRead32 (0xFEBF002C),
      MmioRead32 (0xFD7C083C)
      );

    ReportAppend (
      "CRU: V0PLL=0x%08x/0x%08x/0x%08x/0x%08x MODE00=0x%08x SEL112=0x%08x GATE52=0x%08x GATE53=0x%08x\n",
      MmioRead32 (0xFD7C0160),
      MmioRead32 (0xFD7C0164),
      MmioRead32 (0xFD7C0168),
      MmioRead32 (0xFD7C0178),
      MmioRead32 (0xFD7C0280),
      MmioRead32 (0xFD7C04C0),
      MmioRead32 (0xFD7C08D0),
      MmioRead32 (0xFD7C08D4)
      );
    ReportAppend (
      "PMU2: PWR_SFT=0x%08x PWR_ST=0x%08x\n",
      MmioRead32 (0xFD8D8150),
      MmioRead32 (0xFD8D8180)
      );
    ReportAppend (
      "VOP2_SYS: VER=0x%08x CFG=0x%08x IF_EN=0x%08x IF_CTRL=0x%08x PD=0x%08x ST0=0x%08x\n",
      MmioRead32 (0xFDD90004),
      MmioRead32 (0xFDD90000),
      MmioRead32 (0xFDD90028),
      MmioRead32 (0xFDD9002C),
      MmioRead32 (0xFDD90034),
      MmioRead32 (0xFDD90060)
      );
    ReportAppend (
      "VOP2_DSC0: SYS=0x%08x RST=0x%08x DLY=0x%08x HT=0x%08x HA=0x%08x VT=0x%08x VA=0x%08x ST=0x%08x C0=0x%08x\n",
      MmioRead32 (0xFDD90200),
      MmioRead32 (0xFDD90204),
      MmioRead32 (0xFDD9020C),
      MmioRead32 (0xFDD90210),
      MmioRead32 (0xFDD90214),
      MmioRead32 (0xFDD90218),
      MmioRead32 (0xFDD9021C),
      MmioRead32 (0xFDD90220),
      MmioRead32 (0xFDD940A0)
      );
    ReportAppend (
      "VOP2_VP2: CTRL=0x%08x CLK=0x%08x HT=0x%08x HA=0x%08x VT=0x%08x VA=0x%08x OVL=0x%08x/0x%08x/0x%08x\n",
      MmioRead32 (0xFDD90E00),
      MmioRead32 (0xFDD90E0C),
      MmioRead32 (0xFDD90E48),
      MmioRead32 (0xFDD90E4C),
      MmioRead32 (0xFDD90E50),
      MmioRead32 (0xFDD90E54),
      MmioRead32 (0xFDD90600),
      MmioRead32 (0xFDD90604),
      MmioRead32 (0xFDD90608)
      );
    ReportAppend (
      "VOP2_ESMART2: C0=0x%08x R0_C=0x%08x MST=0x%08x VIR=0x%08x ACT=0x%08x DSP=0x%08x ST=0x%08x\n",
      MmioRead32 (0xFDD91C00),
      MmioRead32 (0xFDD91C10),
      MmioRead32 (0xFDD91C14),
      MmioRead32 (0xFDD91C1C),
      MmioRead32 (0xFDD91C20),
      MmioRead32 (0xFDD91C24),
      MmioRead32 (0xFDD91C28)
      );
    ReportAppend (
      "DSI0: VER=0x%08x PWR=0x%08x INT=0x%08x MCTRL=0x%08x MST=0x%08x CORE=0x%08x VIDTX=0x%08x IPICOL=0x%08x\n",
      MmioRead32 (0xFDE20000),
      MmioRead32 (0xFDE2000C),
      MmioRead32 (0xFDE20014),
      MmioRead32 (0xFDE20018),
      MmioRead32 (0xFDE2001C),
      MmioRead32 (0xFDE20020),
      MmioRead32 (0xFDE2020C),
      MmioRead32 (0xFDE20300)
      );
    ReportAppend (
      "DSI0_INT: PHY=0x%08x TO=0x%08x ACK=0x%08x IPI=0x%08x FIFO=0x%08x CRI=0x%08x\n",
      MmioRead32 (0xFDE20400),
      MmioRead32 (0xFDE20410),
      MmioRead32 (0xFDE20420),
      MmioRead32 (0xFDE20430),
      MmioRead32 (0xFDE20440),
      MmioRead32 (0xFDE20460)
      );
    ReportAppend (
      "DCPHY0: PLL0=0x%08x PLL1=0x%08x PLL2=0x%08x STAT0=0x%08x MC_GNR=0x%08x MD0_GNR=0x%08x GRF0=0x%08x\n",
      MmioRead32 (0xFEDA0100),
      MmioRead32 (0xFEDA0104),
      MmioRead32 (0xFEDA0108),
      MmioRead32 (0xFEDA0140),
      MmioRead32 (0xFEDA0300),
      MmioRead32 (0xFEDA0400),
      MmioRead32 (0xFD5E8000)
      );

    // Framebuffer pixel content verification on GOP[0]
    Handles = NULL;
    Count   = 0;
    if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles)) &&
        (Count > 0) && (Handles != NULL))
    {
      Gop = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[0], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop)) &&
          (Gop != NULL) && (Gop->Mode != NULL) && (Gop->Mode->FrameBufferBase != 0) &&
          (Gop->Mode->FrameBufferSize >= 16))
      {
        UINT32  *Fb      = (UINT32 *)(UINTN)Gop->Mode->FrameBufferBase;
        UINTN   Pixels   = Gop->Mode->FrameBufferSize / 4;
        UINTN   NonZero  = 0;
        UINTN   Bright   = 0;
        UINTN   Step     = (Pixels > 65536) ? (Pixels / 65536) : 1;
        UINTN   PIdx;

        for (PIdx = 0; PIdx < Pixels; PIdx += Step) {
          UINT32  Px = Fb[PIdx] & 0x00FFFFFF;
          if (Px != 0) {
            NonZero++;
          }
          if (Px != 0 && Px != 0x000B0C0F) {
            Bright++;
          }
        }

        ReportAppend (
          "FB_CHECK (stride=%lu): sampled=%lu nonZero=%lu nonBg=%lu p[0]=0x%08x p[mid]=0x%08x p[3/4]=0x%08x\n\n",
          (UINT64)Step,
          (UINT64)(Pixels / Step),
          (UINT64)NonZero,
          (UINT64)Bright,
          Fb[0],
          Fb[Pixels / 2],
          Fb[(Pixels * 3) / 4]
          );
      }
      gBS->FreePool (Handles);
    }
  }
}

STATIC
VOID
Dump (
  IN CONST CHAR8  *Why,
  IN BOOLEAN      OnlyIfChanged,
  IN BOOLEAN      AllowFileWrite
  )
{
  EFI_STATUS             Status;
  UINTN                  Size;
  UINTN                  Key;
  UINTN                  Stride;
  UINT32                 Version;
  UINTN                  Offset;
  UINT64                 Hash;
  UINT64                 Free;
  UINT64                 BestBytes;
  UINT64                 BestStart;
  UINT64                 Start;
  UINT64                 End;
  UINT32                 Type;
  UINTN                  Count;
  BOOLEAN                Open;
  EFI_MEMORY_DESCRIPTOR  *D;

  Size   = sizeof (mMap);
  Status = gBS->GetMemoryMap (&Size, (EFI_MEMORY_DESCRIPTOR *)mMap, &Key, &Stride, &Version);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MEMMAP: GetMemoryMap: %r\n", Status));
    return;
  }

  Count = Size / Stride;
  Hash  = 0xcbf29ce484222325ULL;
  for (Offset = 0; Offset + Stride <= Size; Offset += Stride) {
    D     = (EFI_MEMORY_DESCRIPTOR *)(mMap + Offset);
    Hash  = (Hash ^ D->Type) * 0x100000001b3ULL;
    Hash  = (Hash ^ D->PhysicalStart) * 0x100000001b3ULL;
    Hash  = (Hash ^ D->NumberOfPages) * 0x100000001b3ULL;
  }

  if (OnlyIfChanged && (Hash == mLast)) {
    return;
  }

  mLast = Hash;

  Free      = 0;
  BestBytes = 0;
  BestStart = 0;
  Open      = FALSE;
  Start     = 0;
  End       = 0;
  for (Offset = 0; Offset + Stride <= Size; Offset += Stride) {
    D = (EFI_MEMORY_DESCRIPTOR *)(mMap + Offset);
    if (D->Type != EfiConventionalMemory) {
      Open = FALSE;
      continue;
    }

    Free += LShiftU64 (D->NumberOfPages, EFI_PAGE_SHIFT);
    if (!Open || (D->PhysicalStart != End)) {
      Start = D->PhysicalStart;
    }

    End  = D->PhysicalStart + LShiftU64 (D->NumberOfPages, EFI_PAGE_SHIFT);
    Open = TRUE;
    if (End - Start > BestBytes) {
      BestBytes = End - Start;
      BestStart = Start;
    }
  }

  mReportLen = 0;
  if (AllowFileWrite) {
    AppendHardwareSummary ();
  }

  DEBUG ((
    DEBUG_ERROR,
    "MEMMAP: %a, %lu descriptors, %lu MiB conventional, largest run %lu MiB at 0x%lx\n",
    Why,
    (UINT64)Count,
    RShiftU64 (Free, 20),
    RShiftU64 (BestBytes, 20),
    BestStart
    ));
  ReportAppend (
    "MEMMAP: %a, %lu descriptors, %lu MiB conventional, largest run %lu MiB at 0x%lx\n",
    Why,
    (UINT64)Count,
    RShiftU64 (Free, 20),
    RShiftU64 (BestBytes, 20),
    BestStart
    );

  Open  = FALSE;
  Start = 0;
  End   = 0;
  Type  = 0;
  for (Offset = 0; Offset + Stride <= Size + Stride; Offset += Stride) {
    D = (Offset + Stride <= Size) ? (EFI_MEMORY_DESCRIPTOR *)(mMap + Offset) : NULL;
    if (Open && ((D == NULL) || (D->Type != Type) || (D->PhysicalStart != End))) {
      DEBUG ((
        DEBUG_ERROR,
        "MEMMAP:   0x%lx-0x%lx  %lu MiB  %a\n",
        Start,
        End,
        RShiftU64 (End - Start, 20),
        TypeName (Type)
        ));
      ReportAppend (
        "MEMMAP:   0x%lx-0x%lx  %lu MiB  %a\n",
        Start,
        End,
        RShiftU64 (End - Start, 20),
        TypeName (Type)
        );
      Open = FALSE;
    }

    if (D == NULL) {
      break;
    }

    if (!Open) {
      Open  = TRUE;
      Start = D->PhysicalStart;
      Type  = D->Type;
    }

    End = D->PhysicalStart + LShiftU64 (D->NumberOfPages, EFI_PAGE_SHIFT);
  }

  if (AllowFileWrite && !mDiagPersisted) {
    PersistDiagToEsp ();
  }
}

STATIC
VOID
EFIAPI
OnTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  // Serial-only periodic MEMMAP logger (never touches FatDxe during DXE/BDS).
  Dump ("changed", TRUE, FALSE);
}

STATIC
VOID
EFIAPI
OnDiagTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  // Runs once 3s after ReadyToBoot (after UniXNU has called ConnectAll and drawn its menu).
  Dump ("post-ReadyToBoot", FALSE, TRUE);
}

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  gBS->CloseEvent (Event);
  mReadyToBoot = NULL;

  // Snapshot once immediately if ESP is already mounted, and schedule a second capture
  // 3s later once UniXNU has connected USB folio keyboard + all controllers.
  Dump ("at ReadyToBoot", FALSE, TRUE);
  mDiagPersisted = FALSE;
  if (mDiagTimer != NULL) {
    gBS->SetTimer (mDiagTimer, TimerRelative, 30000000);
  }
}

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mTimer != NULL) {
    gBS->SetTimer (mTimer, TimerCancel, 0);
  }

  if (mDiagTimer != NULL) {
    gBS->SetTimer (mDiagTimer, TimerCancel, 0);
  }

  Dump ("at ExitBootServices", FALSE, FALSE);
}

EFI_STATUS
EFIAPI
UniXNUMemMapEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnTimer, NULL, &mTimer);
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (mTimer, TimerPeriodic, 10000000);
  }

  if (!EFI_ERROR (Status)) {
    Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnDiagTimer, NULL, &mDiagTimer);
  }

  if (!EFI_ERROR (Status)) {
    Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnReadyToBoot, NULL, &gEfiEventReadyToBootGuid, &mReadyToBoot);
  }

  if (!EFI_ERROR (Status)) {
    Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY, OnExitBootServices, NULL, &gEfiEventExitBootServicesGuid, &mExit);
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MEMMAP: events: %r\n", Status));
  }

  return EFI_SUCCESS;
}
