/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Firmware deadline adapted from xigua's XiguaProbeResetDxe.
 * Runs only in the OPD2404 diagnostic firmware build.
 */
#include <Uefi.h>
#include <Uefi/UefiGpt.h>
#include <Guid/DebugImageInfoTable.h>
#include <Guid/EventGroup.h>
#include <Guid/MemoryAllocationHob.h>
#include <IndustryStandard/ArmStdSmc.h>
#include <Protocol/AdvancedLogger.h>
#include <Protocol/BlockIo.h>
#include <Protocol/Cpu.h>
#include <Protocol/DevicePath.h>
#include <Protocol/DiskIo.h>
#if PAD_CHARGER_ADSP
#include <Protocol/PartitionInfo.h>
#endif
#if PAD_DISPLAY_CLOCK_VOTE
#include <Protocol/EFIClock.h>
#endif
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/Timer.h>
#include <Library/AdvancedLoggerAccessLib.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#if PAD_LATE_NATIVE_DISPLAY
#include <PiDxe.h>
#include <Library/DxeServicesLib.h>
#endif
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include "../../Include/PadHandoffWatchdog.h"

STATIC EFI_EVENT mDeadline;
#if PAD_PROBE_RAMDISK_STATE == 1 || PAD_PROBE_UFS_READ
STATIC BOOLEAN mReadyToBoot;
#endif
#if PAD_PROBE_RAMDISK_STATE == 3 || PAD_PROBE_UFS_READ
STATIC BOOLEAN mEndOfDxe;
STATIC VOID EFIAPI
ReportEndOfDxe (EFI_EVENT Event, VOID *Context)
{
  mEndOfDxe = TRUE;
}
#endif
#if PAD_PROBE_RAMDISK_STATE == 3
STATIC EFI_GUID *CONST mRequiredArchProtocols[] = {
  &gEfiSecurityArchProtocolGuid,
  &gEfiCpuArchProtocolGuid,
  &gEfiMetronomeArchProtocolGuid,
  &gEfiTimerArchProtocolGuid,
  &gEfiBdsArchProtocolGuid,
  &gEfiWatchdogTimerArchProtocolGuid,
  &gEfiRuntimeArchProtocolGuid,
  &gEfiVariableArchProtocolGuid,
  &gEfiVariableWriteArchProtocolGuid,
  &gEfiCapsuleArchProtocolGuid,
  &gEfiMonotonicCounterArchProtocolGuid,
  &gEfiResetArchProtocolGuid,
  &gEfiRealTimeClockArchProtocolGuid
};

STATIC UINTN
ReadBdsState (VOID)
{
  VOID *Interface;

  for (UINTN Index = 0; Index < ARRAY_SIZE (mRequiredArchProtocols); ++Index) {
    if (EFI_ERROR (gBS->LocateProtocol (mRequiredArchProtocols[Index], NULL, &Interface))) {
      return Index;
    }
  }
  return ARRAY_SIZE (mRequiredArchProtocols) + (mEndOfDxe ? 1 : 0);
}
#endif
#if PAD_PROBE_UFS_FAT
#define PAD_DEADLINE_SECONDS  45
#elif PAD_PROBE_RAMDISK_STATE || PAD_PROBE_UFS_READ
#define PAD_DEADLINE_SECONDS  25
#else
#define PAD_DEADLINE_SECONDS  90
#endif

STATIC VOID
RequestPsciReset (VOID)
{
  ARM_SMC_ARGS Args = { 0 };

  // The OPD2404 stock FDT specifies PSCI over SMC.
  Args.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET;
  ArmCallSmc (&Args);
}

#if PAD_PROBE_EXCEPTION_RESET
STATIC EFI_CPU_ARCH_PROTOCOL *mCpu;
STATIC CONST EFI_EXCEPTION_TYPE mExceptionTypes[] = {
  EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS,
  EXCEPT_AARCH64_SERROR
};
STATIC BOOLEAN mExceptionRegistered[ARRAY_SIZE (mExceptionTypes)];

#if PAD_PROBE_EXCEPTION_IMAGE
STATIC EFI_DEBUG_IMAGE_INFO_TABLE_HEADER *mDebugImages;
#if PAD_PROBE_EXCEPTION_SPMI
STATIC CONST EFI_GUID mSpmiImage =
  { 0x2a7b4bef, 0x80cd, 0x49e1, { 0xb4, 0x73, 0x37, 0x4b, 0xa4, 0xd6, 0x73, 0xfc } };
#endif

#if PAD_PROBE_EXCEPTION_SPMI == 4
STATIC UINT64 mFirmwareStackBase;
STATIC UINT64 mFirmwareStackEnd;

STATIC UINT64
SpmiCallerPc (CONST EFI_SYSTEM_CONTEXT_AARCH64 *Context, UINT64 Base, UINT64 Size)
{
  UINT64 Frame = Context->FP;
  UINT64 Link = Context->LR;
  if ((Context->SP < mFirmwareStackBase) || (Context->SP >= mFirmwareStackEnd) || (Frame < Context->SP)) {
    return 0;
  }
  for (UINTN Depth = 0; Depth < 12; ++Depth) {
    if ((Link < Base) || (Link - Base >= Size)) {
      return (Link >= 4 && !(Link & 3)) ? Link - 4 : 0;
    }
    if ((Frame & 15) || (Frame < mFirmwareStackBase) || (Frame > mFirmwareStackEnd - 16)) {
      return 0;
    }
    CONST volatile UINT64 *Record = (CONST volatile UINT64 *)(UINTN)Frame;
    UINT64 Next = Record[0];
    Link = Record[1];
    if (Next <= Frame) {
      return 0;
    }
    Frame = Next;
  }
  return 0;
}
#endif

#if PAD_PROBE_EXCEPTION_SPMI && (PAD_PROBE_EXCEPTION_SPMI < 4)
STATIC UINTN
SpmiFaultDelay (UINT64 Offset, CONST EFI_SYSTEM_CONTEXT_AARCH64 *Context)
{
  UINT64 Class = (Context->ESR >> 26) & 0x3f;
  BOOLEAN HasAddress = ((Class == 0x24) || (Class == 0x25)) && !(Context->ESR & BIT10);
#if PAD_PROBE_EXCEPTION_SPMI == 3
  // At RVA 0x37f0 the status address is X3 + X4. The stock read route
  // scales APID by 32, while the channel route scales it by 4096.
  if ((Offset != 0x37f0) || !HasAddress || (Context->X3 + Context->X4 != Context->FAR)) {
    return 42;
  }
  UINTN Route;
  UINTN Apid;
  if (((UINT32)Context->X1 == 1) && (Context->X3 >= 0x0c440008) &&
      (Context->X3 < 0x0c4c0000) && !((Context->X3 - 0x0c440008) & 0x7fff) &&
      !(Context->X4 & 31) && (Context->X4 < 0x8000)) {
    Route = (Context->X3 == 0x0c440008) ? 0 : 1;
    Apid = (UINTN)(Context->X4 >> 5);
  } else if ((Context->X3 == 0x0c500008) && !(Context->X4 & 0xfff) && (Context->X4 < 0x400000) &&
             (((UINT32)Context->X1 == 0) || ((UINT32)Context->X1 == 0x11))) {
    Route = ((UINT32)Context->X1 == 0) ? 2 : 3;
    Apid = (UINTN)(Context->X4 >> 12);
  } else {
    return 42;
  }
  return 44 + 2 * (Route * 16 + Apid / 64);
#elif PAD_PROBE_EXCEPTION_SPMI == 2
  // Candidates in the observed .text interval that form SPMI MMIO addresses.
  STATIC CONST UINT16 Sites[] = { 0x3544, 0x3554, 0x356c, 0x3728, 0x37f0 };
  if ((Offset < 0x3400) || (Offset >= 0x3800)) {
    return 42;
  }
  UINTN Site = 0;
  while ((Site < ARRAY_SIZE (Sites)) && (Offset != Sites[Site])) {
    ++Site;
  }
  UINTN Syndrome = 3;
  UINTN AddressGroup = 2;
  if (HasAddress) {
    UINTN Dfsc = Context->ESR & 0x3f;
    if ((Dfsc & 0x3c) == 0x04) {
      Syndrome = 0;
    } else if ((Dfsc == 0x10) || ((Dfsc & 0x3c) == 0x14)) {
      Syndrome = 1;
    } else if ((Dfsc & 0x3c) == 0x0c) {
      Syndrome = 2;
    }
    UINT64 Address = Context->FAR;
    if (Address == 0x0c42f000) {
      AddressGroup = 0;
    } else if (((Address >= 0x0c400000) && (Address < 0x0c403000)) ||
               ((Address >= 0x0c42d000) && (Address < 0x0c431000)) ||
               ((Address >= 0x0c440000) && (Address < 0x0c4d0000)) ||
               ((Address >= 0x0c500000) && (Address < 0x0c900000))) {
      AddressGroup = 1;
    }
  }
  return 44 + 2 * (Site + (ARRAY_SIZE (Sites) + 1) * (Syndrome + 4 * AddressGroup));
#else
  // Use the original SPMIDxe PE text bounds, not the entire loaded image.
  if ((Offset < 0x1000) || (Offset >= 0x7000)) {
    return 42;
  }
  UINTN Group = 3;
  if (HasAddress) {
    UINT64 Address = Context->FAR;
    if (Address < 0x10000) {
      Group = 0;
    } else if ((Address >= 0x0b000000) && (Address < 0x0f000000)) {
      Group = 1;
    } else {
      Group = 2;
    }
  }
  return 44 + 2 * (Group * 24 + (Offset - 0x1000) / 0x400);
#endif
}
#else
STATIC CONST struct {
  EFI_GUID Guid;
  UINTN Seconds;
} mFaultImages[] = {
#if PAD_PROBE_EXCEPTION_FV_INDEX
#include "PadProbeFaultImages.inc"
#else
  // Files from the OPD2404 firmware import, in their original FV identities.
  { { 0x0d35cd8e, 0x97ea, 0x4f9a, { 0x96, 0xaf, 0x0f, 0x0d, 0x89, 0xf7, 0x65, 0x67 } }, 42 }, // UFSDxe
  { { 0x7db0793a, 0x4402, 0x4be1, { 0x90, 0x6e, 0xd0, 0xfa, 0xba, 0xd2, 0x70, 0x7e } }, 56 }, // DDRInfoDxe
  { { 0xcf6dfc66, 0x14ab, 0x4e13, { 0x84, 0xdb, 0x9c, 0x02, 0x91, 0x2d, 0x14, 0x04 } }, 62 }, // TzDxeLA
  { { 0x4b4973ee, 0x401b, 0x4f36, { 0xa6, 0xa9, 0x53, 0x3d, 0xfc, 0xcd, 0xfc, 0x33 } }, 68 }, // ScmDxeCompat
#endif
};
#endif

STATIC UINTN
ExceptionImageDelay (EFI_EXCEPTION_TYPE ExceptionType, EFI_SYSTEM_CONTEXT SystemContext)
{
  if (ExceptionType == EXCEPT_AARCH64_SERROR) {
#if PAD_PROBE_EXCEPTION_FV_INDEX || PAD_PROBE_EXCEPTION_SPMI
    return 40;
#else
    return 80;
#endif
  }
  if ((SystemContext.SystemContextAArch64 == NULL) || (mDebugImages == NULL) ||
      (mDebugImages->UpdateStatus & EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS) ||
      (mDebugImages->EfiDebugImageInfoTable == NULL) || (mDebugImages->TableSize > 1024)) {
    return PAD_PROBE_EXCEPTION_DELAY;
  }

  UINT64 Pc = SystemContext.SystemContextAArch64->ELR;
#if PAD_PROBE_EXCEPTION_SPMI == 4
  BOOLEAN IsCaller = FALSE;
#endif
  for (UINTN Index = 0; Index < mDebugImages->TableSize; ++Index) {
    EFI_DEBUG_IMAGE_INFO Info = mDebugImages->EfiDebugImageInfoTable[Index];
    if ((Info.ImageInfoType == NULL) || (*Info.ImageInfoType != EFI_DEBUG_IMAGE_INFO_TYPE_NORMAL)) {
      continue;
    }
    EFI_LOADED_IMAGE_PROTOCOL *Image = Info.NormalImage->LoadedImageProtocolInstance;
    if (Image == NULL) {
      continue;
    }
    UINT64 Base = (UINTN)Image->ImageBase;
    if ((Pc < Base) || (Pc - Base >= Image->ImageSize)) {
      continue;
    }
    EFI_DEVICE_PATH_PROTOCOL *Path = Image->FilePath;
    if ((Path != NULL) && (Path->Type == MEDIA_DEVICE_PATH) && (Path->SubType == MEDIA_PIWG_FW_FILE_DP) &&
        ((Path->Length[0] | (Path->Length[1] << 8)) == sizeof (MEDIA_FW_VOL_FILEPATH_DEVICE_PATH))) {
      EFI_GUID Guid;
      CopyMem (&Guid, &((MEDIA_FW_VOL_FILEPATH_DEVICE_PATH *)Path)->FvFileName, sizeof (Guid));
#if PAD_PROBE_EXCEPTION_SPMI && (PAD_PROBE_EXCEPTION_SPMI < 4)
      if (CompareGuid (&Guid, &mSpmiImage)) {
        return SpmiFaultDelay (Pc - Base, SystemContext.SystemContextAArch64);
      }
#else
#if PAD_PROBE_EXCEPTION_SPMI == 4
      if (!IsCaller) {
        if ((Pc - Base != 0x37f0) || !CompareGuid (&Guid, &mSpmiImage)) {
          return PAD_PROBE_EXCEPTION_DELAY;
        }
        Pc = SpmiCallerPc (SystemContext.SystemContextAArch64, Base, Image->ImageSize);
        if (Pc == 0) {
          return 42;
        }
        IsCaller = TRUE;
        Index = MAX_UINTN; // Restart the scan from entry zero for the caller PC.
        continue;
      }
#endif
      for (UINTN ImageIndex = 0; ImageIndex < ARRAY_SIZE (mFaultImages); ++ImageIndex) {
        if (CompareGuid (&Guid, &mFaultImages[ImageIndex].Guid)) {
          return mFaultImages[ImageIndex].Seconds;
        }
      }
#endif
    }
#if PAD_PROBE_EXCEPTION_FV_INDEX || PAD_PROBE_EXCEPTION_SPMI
    return PAD_PROBE_EXCEPTION_DELAY;
#else
    return 74;
#endif
  }
  return PAD_PROBE_EXCEPTION_DELAY;
}
#endif

STATIC VOID EFIAPI
ProbeException (EFI_EXCEPTION_TYPE ExceptionType, EFI_SYSTEM_CONTEXT SystemContext)
{
  // Keep the diagnostic reset distinguishable from an immediate checkpoint.
  // The architectural counter provides this delay with interrupts masked.
  UINTN Seconds = PAD_PROBE_EXCEPTION_DELAY;
#if PAD_PROBE_EXCEPTION_IMAGE
  Seconds = ExceptionImageDelay (ExceptionType, SystemContext);
#endif
  MicroSecondDelay (Seconds * 1000000ULL);
  RequestPsciReset ();
  CpuDeadLoop ();
}

STATIC VOID
RegisterExceptionReset (VOID)
{
  EFI_STATUS Status;

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&mCpu);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (UINTN Index = 0; Index < ARRAY_SIZE (mExceptionTypes); ++Index) {
    Status = mCpu->RegisterInterruptHandler (mCpu, mExceptionTypes[Index], ProbeException);
    mExceptionRegistered[Index] = !EFI_ERROR (Status);
  }
}
#endif

#if PAD_PROBE_HARDWARE_WATCHDOG
// Match the OPD2404 vendor Gunyah driver and the stock FDT's SPI 0 bark.
#define PAD_GICD_ISENABLER1  0x17100104
#define PAD_WDT_CONTROL      0x86000005
#define PAD_WDT_STATUS       0x86000006
#define PAD_WDT_PET          0x86000007
#define PAD_WDT_SET_TIME     0x86000008
// Gunyah reserves higher timeout encodings even though the fields are 16-bit.
#define PAD_WDT_BARK_MS      28000U
#define PAD_WDT_BITE_MS      32000U

STATIC BOOLEAN mOwnsWatchdog;

#if PAD_PROBE_HANDOFF_WATCHDOG == 1
STATIC BOOLEAN
RefreshWatchdog (VOID)
{
  UINTN State = 0;

  return mOwnsWatchdog &&
         (INT32)ArmCallSmc3 (PAD_WDT_STATUS, &State, NULL, NULL) == 0 &&
         (State & (BIT0 | BIT31)) == BIT0 &&
         (INT32)ArmCallSmc3 (PAD_WDT_PET, NULL, NULL, NULL) == 0;
}
#endif

STATIC VOID
DisarmWatchdog (VOID)
{
  if (mOwnsWatchdog) {
    UINTN Control = 2;

    if ((INT32)ArmCallSmc3 (PAD_WDT_CONTROL, &Control, NULL, NULL) == 0) {
      mOwnsWatchdog = FALSE;
    } else {
      DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: Gunyah watchdog disarm failed\n"));
    }
  }
}

STATIC BOOLEAN
ArmWatchdog (UINTN Bark, UINTN Bite)
{
  UINTN State = 0;
  UINTN Control = 3;
  INT32 Status = (INT32)ArmCallSmc3 (PAD_WDT_STATUS, &State, NULL, NULL);
  UINT32 EnabledInterrupts = MmioRead32 (PAD_GICD_ISENABLER1);

  if ((EnabledInterrupts & BIT0) != 0 || Status != 0 || (State & (BIT0 | BIT31)) != 0) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: watchdog unavailable or owned status %d state 0x%lx SPI32 %u\n",
            Status, (UINT64)State, EnabledInterrupts & BIT0));
    return FALSE;
  }
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: configuring Gunyah watchdog bark %lu ms bite %lu ms\n",
          (UINT64)Bark, (UINT64)Bite));
  Status = (INT32)ArmCallSmc3 (PAD_WDT_SET_TIME, &Bark, &Bite, NULL);
  if (Status != 0) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: watchdog set-time failed %d\n", Status));
    return FALSE;
  }
  Status = (INT32)ArmCallSmc3 (PAD_WDT_CONTROL, &Control, NULL, NULL);
  if (Status != 0) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: watchdog enable failed %d\n", Status));
    return FALSE;
  }

  mOwnsWatchdog = TRUE;
  State = 0;
  if ((INT32)ArmCallSmc3 (PAD_WDT_PET, NULL, NULL, NULL) != 0 ||
      (INT32)ArmCallSmc3 (PAD_WDT_STATUS, &State, NULL, NULL) != 0 ||
      (State & (BIT0 | BIT31)) != BIT0) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: watchdog pet or enabled state readback failed, state 0x%lx\n", (UINT64)State));
    DisarmWatchdog ();
    return FALSE;
  }
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: Gunyah watchdog enabled and petted, state 0x%lx\n", (UINT64)State));
  return TRUE;
}
#endif

#if PAD_SPLASH_RAIL_VOTE
// Protocol revision and signatures from this tablet's NpaDxe and ClockDxe.
typedef struct {
  UINT64 Revision;
  VOID *Init;
  EFI_STATUS (EFIAPI *CreateSyncClientEx)(CONST CHAR8 *, CONST CHAR8 *, UINT32, UINT32, VOID *, VOID **);
  VOID *CreateAsyncClient;
  VOID *DestroyClient;
  EFI_STATUS (EFIAPI *IssueRequiredRequest)(VOID *, UINT32);
} PAD_NPA_PROTOCOL;

STATIC VOID
ClaimSplashSupplies (VOID)
{
  STATIC EFI_GUID NpaGuid = { 0x79d6c870, 0x725e, 0x489e, {0xa0,0xa1,0x27,0xe7,0xa5,0xd0,0xcb,0x35} };
  // OPD2404's DISP_CC vdd_mxa and vdd_mm phandles specify this boot proxy
  // level. It is a Qualcomm corner, not a voltage in microvolts.
  STATIC CONST CHAR8 *CONST Supplies[] = { "/vcs/vdd_mxa", "/vcs/vdd_mm" };
  PAD_NPA_PROTOCOL *Npa;
  EFI_STATUS Status = gBS->LocateProtocol (&NpaGuid, NULL, (VOID **)&Npa);
  if (EFI_ERROR (Status) || Npa->Revision != 0x10003) {
    DEBUG ((DEBUG_ERROR, "OPD2404 splash supply protocol unavailable: %r\n", Status));
    return;
  }
  for (UINTN Index = 0; Index < ARRAY_SIZE (Supplies); Index++) {
    VOID *Client = NULL;
    Status = Npa->CreateSyncClientEx (Supplies[Index], "caihong-panel", 0x40, 0, NULL, &Client);
    if (!EFI_ERROR (Status)) {
      Status = Client ? Npa->IssueRequiredRequest (Client, 0x180) : EFI_NOT_FOUND;
    }
    DEBUG ((DEBUG_WARN, "OPD2404 splash supply %a corner=180 result=%r\n", Supplies[Index], Status));
  }
}
#endif
#if PAD_DISPLAY_HANDOFF
STATIC volatile BOOLEAN mDisplayReadFault;
STATIC UINTN ReadPadUfsBoot (VOID);
#if PAD_PANEL_ALPHA_PATTERN
STATIC VOID LogAppsSmmuStream (UINT32 Stream);
#endif
#if PAD_TRACE_DISPLAY_CLOCK
// The last page of the board's reserved bootloader log, beyond the stock text.
#define PAD_CLOCK_SNAPSHOT_BASE  0x81cf3000
#define PAD_CLOCK_SNAPSHOT_COUNT  15
#define PAD_CLOCK_CLEANUP_BASE  0x81cf3200
#define PAD_CLOCK_CLEANUP_MAX   128
#endif

STATIC VOID
LogStockDisplayHandoff (VOID)
{
  // The board's stock bootloader_log_mem is already reserved and mapped.
  CONST volatile CHAR8 *Log = (CONST volatile CHAR8 *)(UINTN)0x81ce4000;
  CHAR8 Line[320];
  UINTN Length = 0;
  UINTN Matched = 0;
  for (UINTN Offset = 0; Offset < 0x10000; ++Offset) {
    CHAR8 Value = Log[Offset];
    if (Value == '\n' || Value == 0) {
      Line[Length] = 0;
      if (AsciiStrStr (Line, "DisplayDxe:") ||
          AsciiStrStr (Line, "powering down the display") ||
          AsciiStrStr (Line, "display panel power down") ||
          AsciiStrStr (Line, "Splash memory region") ||
          AsciiStrStr (Line, "DisplayUtils: Panel override command") ||
          AsciiStrStr (Line, "Unable to get splash buffer") ||
          AsciiStrStr (Line, "Unable to show fastboot menu")) {
        DEBUG ((DEBUG_ERROR, "OPD2404 stock display: %a\n", Line));
        ++Matched;
      }
      Length = 0;
      if (Value == 0) {
        break;
      }
    } else if (Length < sizeof (Line) - 1 && Value >= 32 && Value <= 126) {
      Line[Length++] = Value;
    }
  }
  DEBUG ((DEBUG_ERROR, "OPD2404 stock display: matched lines=%u\n", (UINT32)Matched));

  CONST EFI_HOB_GUID_TYPE *Hob = GetFirstGuidHob (&gSiliciumEntryArgHobGuid);
  if (Hob == NULL || GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64)) {
    return;
  }
  CONST VOID *Fdt = (CONST VOID *)(UINTN)ReadUnaligned64 (GET_GUID_HOB_DATA (Hob));
  if (Fdt == NULL || ((UINTN)Fdt & 3) != 0 || FdtCheckHeader (Fdt) != 0) {
    return;
  }
  INT32 Node = FdtPathOffset (Fdt, "/reserved-memory/splash_region");
  INT32 Bytes = 0;
  CONST UINT32 *Reg = Node < 0 ? NULL : FdtGetProp (Fdt, Node, "reg", &Bytes);
  if (Reg != NULL && Bytes == 16) {
    UINT64 Base = ((UINT64)Fdt32ToCpu (ReadUnaligned32 (Reg)) << 32) |
                  Fdt32ToCpu (ReadUnaligned32 (Reg + 1));
    UINT64 Size = ((UINT64)Fdt32ToCpu (ReadUnaligned32 (Reg + 2)) << 32) |
                  Fdt32ToCpu (ReadUnaligned32 (Reg + 3));
    DEBUG ((DEBUG_ERROR, "OPD2404 stock display: entry FDT splash=0x%Lx size=0x%Lx\n", Base, Size));
  } else {
    DEBUG ((DEBUG_ERROR, "OPD2404 stock display: entry FDT lacks splash reg (%d/%d)\n", Node, Bytes));
  }
}

STATIC UINT32 __attribute__((naked, noinline))
LoadDisplayRegister (UINTN Address)
{
  __asm__ volatile ("ldr w0, [x0]\ndsb sy\nret");
}

#if PAD_PANEL_ALPHA_PATTERN
STATIC UINT64 __attribute__((naked, noinline))
LoadDisplayRegister64 (UINTN Address)
{
  __asm__ volatile ("ldr x0, [x0]\ndsb sy\nret");
}
#endif

STATIC VOID EFIAPI
DisplayReadException (EFI_EXCEPTION_TYPE Type, EFI_SYSTEM_CONTEXT SystemContext)
{
  EFI_SYSTEM_CONTEXT_AARCH64 *Context = SystemContext.SystemContextAArch64;
  // Only recover the probe's guarded load on a synchronous data abort.
  if ((Context == NULL) || (Context->ELR != (UINTN)LoadDisplayRegister
#if PAD_PANEL_ALPHA_PATTERN
       && Context->ELR != (UINTN)LoadDisplayRegister64
#endif
      ) ||
      (((Context->ESR >> 26) & 0x3f) != 0x25) || (Context->ESR & BIT6)) {
    CpuDeadLoop ();
  }
  mDisplayReadFault = TRUE;
  Context->ELR += sizeof (UINT32);
}

STATIC UINT32
ReadDisplayRegister (UINTN Address)
{
  mDisplayReadFault = FALSE;
  __asm__ volatile ("dsb sy\nisb" ::: "memory");
  UINT32 Value = LoadDisplayRegister (Address);
  if (mDisplayReadFault) {
    DEBUG ((DEBUG_ERROR, "OPD2404 display read fault: address=0x%Lx\n", (UINT64)Address));
    return MAX_UINT32;
  }
  return Value;
}

#if PAD_PANEL_ALPHA_PATTERN
STATIC UINT64
ReadDisplayRegister64 (UINTN Address)
{
  mDisplayReadFault = FALSE;
  __asm__ volatile ("dsb sy\nisb" ::: "memory");
  UINT64 Value = LoadDisplayRegister64 (Address);
  return mDisplayReadFault ? MAX_UINT64 : Value;
}

STATIC VOID
LogPanelFramePath (CONST CHAR8 *Stage, UINTN Mdp)
{
  CONST UINTN Disp = 0x0af00000;
  UINTN Ctl = Mdp + 0x16000;
  DEBUG ((DEBUG_WARN, "OPD2404 frame clocks %a: pll=%08x mdp=%08x rcg=%08x/%08x lut=%08x ahb=%08x int2=%08x/%08x\n",
    Stage, ReadDisplayRegister (Disp), ReadDisplayRegister (Disp + 0x800c),
    ReadDisplayRegister (Disp + 0x80d8), ReadDisplayRegister (Disp + 0x80dc),
    ReadDisplayRegister (Disp + 0x8018), ReadDisplayRegister (Disp + 0x80a4),
    ReadDisplayRegister (Disp + 0xb000), ReadDisplayRegister (Disp + 0xb004)));
  if (ReadDisplayRegister (Mdp) != 0xa0000000 ||
      ReadDisplayRegister (Ctl + 0xf4) != (BIT1 | BIT2)) {
    return;
  }
  DEBUG ((DEBUG_WARN, "OPD2404 frame ctl %a: status=%08x mask=%08x flush=%08x fence=%08x/%08x pipeclk=%08x/%08x\n",
    Stage, ReadDisplayRegister (Ctl + 0x64), ReadDisplayRegister (Ctl + 0x90),
    ReadDisplayRegister (Ctl + 0x18), ReadDisplayRegister (Ctl + 0x250),
    ReadDisplayRegister (Ctl + 0x278), ReadDisplayRegister (Mdp + 0x5330),
    ReadDisplayRegister (Mdp + 0x5334)));
  // Sample one active link before and after DXE clock initialization. The
  // mixer and the video interface CRC belong to different clock domains.
  CONST UINTN Mixer = Mdp + 0x45310;
  CONST UINTN Intf = Mdp + 0x36180;
  UINT32 MixerSaved = ReadDisplayRegister (Mixer);
  UINT32 IntfSaved = ReadDisplayRegister (Intf);
  if ((MixerSaved | IntfSaved) & BIT8 || ReadDisplayRegister (Mdp + 0x36000) != 1) {
    return;
  }
  MmioWrite32 (Mixer, BIT10);
  MmioWrite32 (Intf, BIT10);
  MemoryFence ();
  MmioWrite32 (Mixer, BIT31 | BIT8 | BIT0);
  MmioWrite32 (Intf, BIT31 | BIT24 | BIT8 | BIT0);
  MicroSecondDelay (60000);
  DEBUG ((DEBUG_WARN, "OPD2404 frame samples %a: mixer=%08x/%08x intf=%08x/%08x frame=%u\n",
    Stage, ReadDisplayRegister (Mixer), ReadDisplayRegister (Mixer + 4),
    ReadDisplayRegister (Intf), ReadDisplayRegister (Intf + 4), ReadDisplayRegister (Mdp + 0x360ac)));
  MmioWrite32 (Intf, IntfSaved);
  MmioWrite32 (Mixer, MixerSaved);
}

#endif

STATIC VOID
LogDisplayRegisters (CONST CHAR8 *Stage, BOOLEAN InspectPipes)
{
  CONST UINTN Gcc = 0x100000;
  CONST UINTN Mdp = 0xae00000;
  CONST UINTN DispGdsc = 0xaf09000;
  STATIC CONST UINTN Interfaces[] = { 0x36000, 0x37000 };
  STATIC CONST UINTN Pipes[] = { 0x5000, 0x7000, 0x9000, 0xb000, 0x25000,
                                0x27000, 0x29000, 0x2b000, 0x2d000, 0x2f000 };
  UINT32 Ahb = ReadDisplayRegister (Gcc + 0x27004);
  UINT32 Axi = ReadDisplayRegister (Gcc + 0x2700c);
  DEBUG ((DEBUG_ERROR, "OPD2404 display %a: gcc-ahb=%08x gcc-axi=%08x\n", Stage, Ahb, Axi));
  if (InspectPipes) {
    ReadPadUfsBoot ();
  }
  // A hardware-gated AHB branch can report idle between bus transactions.
  if (Ahb == MAX_UINT32 || (Ahb & BIT0) == 0 ||
      ((Ahb & BIT31) != 0 && (Ahb & BIT1) == 0)) {
    return;
  }
  UINT32 Domain = ReadDisplayRegister (DispGdsc);
  UINT32 DomainState = ReadDisplayRegister (DispGdsc + 4);
  DEBUG ((DEBUG_ERROR, "OPD2404 display power %a: gdsc=%08x state=%08x\n", Stage, Domain, DomainState));
#if PAD_PANEL_ALPHA_PATTERN
  if (DomainState != MAX_UINT32 && (DomainState & (BIT16 | BIT15)) == BIT16) {
    LogPanelFramePath (Stage, Mdp);
  }
#endif
  if (!InspectPipes) {
    return;
  }
  ReadPadUfsBoot ();
  if ((DomainState & BIT16) == 0 || (DomainState & BIT15) != 0) {
    return;
  }
  UINT32 MdpVersion = ReadDisplayRegister (Mdp);
  DEBUG ((DEBUG_ERROR, "OPD2404 display mdp: version=%08x\n", MdpVersion));
  if (MdpVersion != 0xa0000000) {
    return;
  }
  for (UINTN Index = 0; Index < ARRAY_SIZE (Interfaces); ++Index) {
    UINTN Reg = Mdp + Interfaces[Index];
    UINT32 Timing = ReadDisplayRegister (Reg);
    UINT32 CountEnable = ReadDisplayRegister (Reg + 0xa8);
    UINT32 Frame = ReadDisplayRegister (Reg + 0xac);
    UINT32 Line = ReadDisplayRegister (Reg + 0xb0);
    gBS->Stall (20000);
    UINT32 LastFrame = ReadDisplayRegister (Reg + 0xac);
    UINT32 LastLine = ReadDisplayRegister (Reg + 0xb0);
    DEBUG ((DEBUG_ERROR, "OPD2404 display DSI%u: timing=%08x counters=%08x frame=%u/%u line=%u/%u\n",
            (UINT32)Index, Timing, CountEnable, Frame, LastFrame, Line, LastLine));
  }
  for (UINTN Index = 0; Index < ARRAY_SIZE (Pipes); ++Index) {
    UINTN Reg = Mdp + Pipes[Index];
    UINT32 Source = ReadDisplayRegister (Reg + 0x14);
    if (Source != 0 && Source != MAX_UINT32) {
      UINT32 Stride = ReadDisplayRegister (Reg + 0x24);
      UINT32 Format = ReadDisplayRegister (Reg + 0x30);
      UINT32 Size = ReadDisplayRegister (Reg);
      DEBUG ((DEBUG_ERROR, "OPD2404 display pipe %x: source=%08x stride=%08x format=%08x size=%08x\n",
              (UINT32)Pipes[Index], Source, Stride, Format, Size));
    }
  }
}

STATIC VOID
LogDisplayHandoff (CONST CHAR8 *Stage, BOOLEAN InspectPipes)
{
  EFI_CPU_ARCH_PROTOCOL *Cpu;
  EFI_STATUS Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (!EFI_ERROR (Status)) {
    Status = Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS,
                                            DisplayReadException);
  }
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OPD2404 display cannot install read observer: %r\n", Status));
    return;
  }
  LogDisplayRegisters (Stage, InspectPipes);
  Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, NULL);
}

STATIC VOID EFIAPI
ReportDisplayClockProtocol (EFI_EVENT Event, VOID *Context)
{
  VOID *Clock;
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, &Clock))) {
    LogDisplayHandoff ("clock-protocol-installed", FALSE);
#if PAD_TRACE_DISPLAY_CLOCK == 1
    volatile CONST UINT32 *Snapshot = (volatile CONST UINT32 *)PAD_CLOCK_SNAPSHOT_BASE;
    for (UINTN Index = 0; Index < PAD_CLOCK_SNAPSHOT_COUNT; ++Index) {
      DEBUG ((DEBUG_ERROR, "OPD2404 display inside ClockDxe: call=%04x gdsc=%08x state=%08x ahb=%08x\n",
              Snapshot[4 * Index], Snapshot[4 * Index + 1], Snapshot[4 * Index + 2],
              Snapshot[4 * Index + 3]));
    }
    volatile CONST UINT32 *Cleanup = (volatile CONST UINT32 *)PAD_CLOCK_CLEANUP_BASE;
    UINT32 Count = MIN (Cleanup[0], PAD_CLOCK_CLEANUP_MAX);
    for (UINT32 Index = 0; Index < Count; ++Index) {
      volatile CONST UINT32 *Entry = Cleanup + 4 + 4 * Index;
      DEBUG ((DEBUG_ERROR, "OPD2404 display CESTA cleanup: id=%08x cbcr=%08x gdsc=%08x/%08x\n",
              Entry[0], Entry[3], Entry[1], Entry[2]));
    }
#elif PAD_TRACE_DISPLAY_CLOCK == 2
    volatile CONST UINT32 *Trace = (volatile CONST UINT32 *)PAD_CLOCK_SNAPSHOT_BASE;
    UINT32 Count = MIN (Trace[0], 168);
    for (UINT32 Index = 0; Index < Count; ++Index) {
      volatile CONST UINT32 *Row = Trace + 4 + 6 * Index;
      DEBUG ((DEBUG_WARN, "OPD2404 clock frame: step=%u call=%04x args=%08x/%08x gdsc=%08x mixer=%08x/%08x\n",
              Index, Row[0], Row[1], Row[2], Row[3], Row[4], Row[5]));
    }
#endif
    gBS->CloseEvent (Event);
  }
}

STATIC VOID
ObserveDisplayClockInitialization (VOID)
{
  EFI_EVENT Event;
  VOID *Registration;
  LogDisplayHandoff ("before-clock-dxe", FALSE);
#if PAD_SPLASH_RAIL_VOTE
  ClaimSplashSupplies ();
  LogDisplayHandoff ("splash-supplies", FALSE);
#endif
#if PAD_TRACE_DISPLAY_CLOCK
  #if PAD_TRACE_DISPLAY_CLOCK == 2
  ZeroMem ((VOID *)PAD_CLOCK_SNAPSHOT_BASE, 4096);
  #else
  ZeroMem ((VOID *)PAD_CLOCK_SNAPSHOT_BASE, PAD_CLOCK_SNAPSHOT_COUNT * 4 * sizeof (UINT32));
  ZeroMem ((VOID *)PAD_CLOCK_CLEANUP_BASE, sizeof (UINT32));
  #endif
#endif
  EFI_STATUS Status = gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK,
                                         ReportDisplayClockProtocol, NULL, &Event);
  if (!EFI_ERROR (Status)) {
    Status = gBS->RegisterProtocolNotify (&gEfiClockProtocolGuid, Event, &Registration);
    if (EFI_ERROR (Status)) {
      gBS->CloseEvent (Event);
    }
  }
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OPD2404 display clock notify: %r\n", Status));
  }
}

#if PAD_DISPLAY_CLOCK_VOTE
STATIC EFI_STATUS
EnableDisplayClock (EFI_CLOCK_PROTOCOL *Clock, CONST CHAR8 *Name)
{
  UINTN Id;
  EFI_STATUS Status = Clock->GetClockID (Clock, Name, &Id);
  DEBUG ((DEBUG_ERROR, "OPD2404 display clock lookup %a: %r\n", Name, Status));
  ReadPadUfsBoot ();
  if (!EFI_ERROR (Status)) {
    Status = Clock->EnableClock (Clock, Id);
    DEBUG ((DEBUG_ERROR, "OPD2404 display clock enable %a: %r\n", Name, Status));
  }
  return Status;
}

STATIC VOID
RequestDisplayClockVotes (VOID)
{
  STATIC CONST CHAR8 *CONST Clocks[] = {
    "gcc_disp_ahb_clk",
    "gcc_disp_hf_axi_clk",
    "disp_cc_mdss_non_gdsc_ahb_clk"
  };
  STATIC CONST CHAR8 Domain[] = "disp_cc_mdss_core_gdsc";
  EFI_CLOCK_PROTOCOL *Clock;
  EFI_STATUS Status = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&Clock);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OPD2404 display clock protocol: %r\n", Status));
    return;
  }
  for (UINTN Index = 0; Index < ARRAY_SIZE (Clocks); ++Index) {
    if (EFI_ERROR (EnableDisplayClock (Clock, Clocks[Index]))) {
      return;
    }
  }
  UINTN Id;
  Status = Clock->GetClockPowerDomainID (Clock, Domain, &Id);
  DEBUG ((DEBUG_ERROR, "OPD2404 display domain lookup %a: %r\n", Domain, Status));
  ReadPadUfsBoot ();
  if (EFI_ERROR (Status)) {
    return;
  }
  Status = Clock->EnableClockPowerDomain (Clock, Id);
  DEBUG ((DEBUG_ERROR, "OPD2404 display domain enable %a: %r\n", Domain, Status));
  if (!EFI_ERROR (Status) &&
      !EFI_ERROR (EnableDisplayClock (Clock, "disp_cc_mdss_ahb_clk"))) {
    EnableDisplayClock (Clock, "disp_cc_mdss_mdp_clk");
  }
}
#endif
#if PAD_LATE_NATIVE_DISPLAY
STATIC EFI_STATUS
StartDisplayDriver (CONST EFI_GUID *File, CONST CHAR8 *Name)
{
  VOID *Driver;
  UINTN Bytes;
  EFI_HANDLE DriverHandle;
  EFI_STATUS Status = GetSectionFromFv (File, EFI_SECTION_RAW, 0, &Driver, &Bytes);
  if (!EFI_ERROR (Status)) {
    Status = gBS->LoadImage (FALSE, gImageHandle, NULL, Driver, Bytes, &DriverHandle);
    gBS->FreePool (Driver);
  }
  DEBUG ((DEBUG_ERROR, "OPD2404 display %a load: %r\n", Name, Status));
  ReadPadUfsBoot ();
  if (!EFI_ERROR (Status)) {
    Status = gBS->StartImage (DriverHandle, NULL, NULL);
    DEBUG ((DEBUG_ERROR, "OPD2404 display %a start: %r\n", Name, Status));
    ReadPadUfsBoot ();
  }
  return Status;
}

STATIC VOID
StartNativeDisplay (VOID)
{
  STATIC CONST EFI_GUID Pmic =
    { 0x5776232e, 0x082d, 0x4b75, { 0x9a, 0x0e, 0xfe, 0x1d, 0x13, 0xf7, 0xa5, 0xd9 } };
  STATIC CONST EFI_GUID Display =
    { 0x4138022f, 0x06c7, 0x4f79, { 0x9c, 0x94, 0x7e, 0x33, 0xb5, 0x11, 0xa4, 0xe7 } };
  if (!EFI_ERROR (StartDisplayDriver (&Pmic, "PmicDxeLa"))) {
    StartDisplayDriver (&Display, "DisplayDxe");
  }
}
#endif
#endif

#if PAD_PANEL_ALPHA_PATTERN
STATIC VOID
DrawPanelPattern (UINTN Base, UINT32 Top, UINT32 Bottom)
{
  volatile UINT32 *Pixels = (volatile UINT32 *)Base;
  for (UINTN Row = 0; Row < 2120; ++Row) {
    UINT32 Color = Row < 1060 ? Top : Bottom;
    for (UINTN Column = 0; Column < 1500; ++Column) {
      Pixels[Row * 3000 + Column] = Color;
      Pixels[Row * 3000 + 1500 + Column] = Color | 0xff000000;
    }
  }
  WriteBackDataCacheRange ((VOID *)Base, 3000U * 2120U * sizeof (UINT32));
  __asm__ volatile ("dsb sy" ::: "memory");
}

STATIC VOID
LogPanelFetch (UINTN Mdp)
{
  for (UINTN Index = 0; Index < 6; ++Index) {
    UINTN Ctl = Mdp + 0x16000 + 0x1000 * Index;
    UINT32 Interfaces = ReadDisplayRegister (Ctl + 0xf4);
    if (!Interfaces || Interfaces == MAX_UINT32) {
      continue;
    }
    DEBUG ((DEBUG_WARN,
      "OPD2404 panel CTL: idx=%u intf=%08x fetch=%08x pipes=%08x layers=%08x top=%08x flush=%08x\n",
      (UINT32)Index, Interfaces, ReadDisplayRegister (Ctl + 0xfc), ReadDisplayRegister (Ctl + 0x12c),
      ReadDisplayRegister (Ctl + 0x130), ReadDisplayRegister (Ctl + 0x14), ReadDisplayRegister (Ctl + 0x18)));
    DEBUG ((DEBUG_WARN,
      "OPD2404 panel CTL mixer maps: idx=%u layers=%08x,%08x,%08x,%08x dsc=%08x merge=%08x\n",
      (UINT32)Index, ReadDisplayRegister (Ctl), ReadDisplayRegister (Ctl + 4), ReadDisplayRegister (Ctl + 8),
      ReadDisplayRegister (Ctl + 12), ReadDisplayRegister (Ctl + 0xe8), ReadDisplayRegister (Ctl + 0xe4)));
  }
  for (UINTN Index = 0; Index < 4; ++Index) {
    UINTN Pipe = Mdp + 0x5000 + 0x2000 * Index;
    DEBUG ((DEBUG_WARN,
      "OPD2404 panel fetch: idx=%u base=%08x stride=%08x size=%08x xy=%08x format=%08x op=%08x\n",
      (UINT32)Index, ReadDisplayRegister (Pipe + 0x14), ReadDisplayRegister (Pipe + 0x24),
      ReadDisplayRegister (Pipe), ReadDisplayRegister (Pipe + 8),
      ReadDisplayRegister (Pipe + 0x30), ReadDisplayRegister (Pipe + 0x38)));
  }
  for (UINTN Link = 0; Link < 2; ++Link) {
    UINTN Reg = Mdp + 0x36000 + 0x1000 * Link;
    DEBUG ((DEBUG_WARN, "OPD2404 panel interface: link=%u mux=%08x status=%08x configuration=%08x/%08x\n",
      (UINT32)Link, ReadDisplayRegister (Reg + 0x25c), ReadDisplayRegister (Reg + 0x26c),
      ReadDisplayRegister (Reg + 4), ReadDisplayRegister (Reg + 0x60)));
  }
  ReadPadUfsBoot ();
  CONST UINTN Vbif = 0x0aeb0000;
  DEBUG ((DEBUG_WARN, "OPD2404 panel VBIF: version=%08x pending=%08x source=%08x halt=%08x,%08x memtype=%08x,%08x\n",
    ReadDisplayRegister (Vbif), ReadDisplayRegister (Vbif + 0x190), ReadDisplayRegister (Vbif + 0x194),
    ReadDisplayRegister (Vbif + 0x200), ReadDisplayRegister (Vbif + 0x204),
    ReadDisplayRegister (Vbif + 0x160), ReadDisplayRegister (Vbif + 0x164)));
  ReadPadUfsBoot ();
}

STATIC BOOLEAN
PanelRegisterMatches (UINTN Address, UINT32 Expected)
{
  UINTN Matches = 0;
  for (UINTN Read = 0; Read < 5; ++Read) {
    if (ReadDisplayRegister (Address) == Expected && ++Matches == 2) {
      return TRUE;
    }
    MicroSecondDelay (5);
  }
  return FALSE;
}

STATIC BOOLEAN
PanelFetchMatches (UINTN Mdp)
{
  CONST UINTN Ctl = Mdp + 0x16000;
  if (!PanelRegisterMatches (Ctl + 0xf4, BIT1 | BIT2) ||
      !PanelRegisterMatches (Ctl + 0xe8, BIT0 | BIT1 | BIT2 | BIT3) ||
      !PanelRegisterMatches (Ctl + 0xfc, 0x000f0000)) {
    return FALSE;
  }
  return TRUE;
}

STATIC BOOLEAN
RestartPanelFetch (UINTN Mdp)
{
  CONST UINTN Ctl = Mdp + 0x16000;
  CONST UINT32 Interfaces = BIT1 | BIT2;
  CONST UINT32 Dsc = BIT0 | BIT1 | BIT2 | BIT3;
  CONST UINT32 VigFlush = BIT0 | BIT1 | BIT2 | BIT18;
  CONST UINT32 MixerFlush = BIT6 | BIT7 | BIT8 | BIT9;
  UINTN Attempts = 0;
  while (!PanelFetchMatches (Mdp)) {
    if (++Attempts == 10) {
      return FALSE;
    }
    MicroSecondDelay (1000);
  }
  for (UINTN Index = 0; Index < 4; ++Index) {
    UINTN Pipe = Mdp + 0x5000 + 0x2000 * Index;
    if (!PanelRegisterMatches (Pipe + 0x14, 0xd5100000) ||
        !PanelRegisterMatches (Pipe + 0x24, 12000) ||
        !PanelRegisterMatches (Pipe, 0x084802ee)) {
      return FALSE;
    }
  }
  MmioWrite32 (Ctl + 0x110, Interfaces);
  MmioWrite32 (Ctl + 0x104, Dsc);
  MmioWrite32 (Ctl + 0x18, BIT31 | BIT22 | BIT17 | MixerFlush | VigFlush);
  MemoryFence ();
  MmioWrite32 (Ctl + 0x1c, BIT0);
  DEBUG ((DEBUG_WARN, "OPD2404 panel restart: flush=%08x start=%08x retries=%u\n",
    ReadDisplayRegister (Ctl + 0x18), ReadDisplayRegister (Ctl + 0x1c), (UINT32)Attempts));
  return TRUE;
}

STATIC BOOLEAN
RestartPanelTiming (UINTN Mdp, BOOLEAN MasterOnly)
{
  CONST UINTN First = Mdp + 0x36000;
  CONST UINTN Second = Mdp + 0x37000;
  if (ReadDisplayRegister (First) != 1 || ReadDisplayRegister (Second) != 1) {
    return FALSE;
  }
  if (MasterOnly && ReadDisplayRegister (Mdp + 0x16134) != BIT1) {
    return FALSE;
  }
  MmioWrite32 (First, 0);
  MmioWrite32 (Second, 0);
  MemoryFence ();
  MicroSecondDelay (40000);
  DEBUG ((DEBUG_WARN, "OPD2404 panel timing stopped: status=%08x,%08x\n",
    ReadDisplayRegister (First + 0x26c), ReadDisplayRegister (Second + 0x26c)));
  MmioWrite32 (Mdp + 0x160d0, BIT0);
  BOOLEAN Restarted = RestartPanelFetch (Mdp);
  MmioWrite32 (Second, MasterOnly ? 0 : 1);
  MmioWrite32 (First, 1);
  MemoryFence ();
  return Restarted;
}

STATIC BOOLEAN
ResetPanelControl (UINTN Mdp)
{
  CONST UINTN Ctl = Mdp + 0x16000;
  CONST UINTN First = Mdp + 0x36000, Second = Mdp + 0x37000;
  CONST UINTN Vbif = 0x0aeb0000;
  CONST UINT32 VigXins = BIT0 | BIT4 | BIT8 | BIT12;
  CONST UINTN Configuration[] = {
    0x0, 0x4, 0x8, 0xc, 0x14,
    0x40, 0x44, 0x48, 0x4c, 0x70, 0x74, 0x78, 0x7c,
    0xa0, 0xa4, 0xa8, 0xac, 0xb8, 0xbc, 0xc0, 0xc4,
    0xe4, 0xe8, 0xf4, 0xfc, 0x130, 0x134
  };
  UINT32 Saved[ARRAY_SIZE (Configuration)];
  if (!PanelFetchMatches (Mdp)) {
    return FALSE;
  }
  for (UINTN Index = 0; Index < ARRAY_SIZE (Configuration); ++Index) {
    UINTN Address = Ctl + Configuration[Index];
    Saved[Index] = ReadDisplayRegister (Address);
    if (Saved[Index] == MAX_UINT32 || !PanelRegisterMatches (Address, Saved[Index])) {
      return FALSE;
    }
  }
  MmioWrite32 (First, 0);
  MmioWrite32 (Second, 0);
  MemoryFence ();
  MicroSecondDelay (40000);
  MmioWrite32 (Ctl + 0x30, BIT0);
  UINT32 Status = BIT0;
  for (UINTN Attempt = 0; Attempt < 100 && (Status & BIT0); ++Attempt) {
    MicroSecondDelay (20);
    Status = ReadDisplayRegister (Ctl + 0x30);
  }
  DEBUG ((DEBUG_WARN, "OPD2404 panel CTL reset: status=%08x\n", Status));
  BOOLEAN HardReset = FALSE;
  UINT32 Halt = 0;
  if (Status & BIT0) {
    Halt = ReadDisplayRegister (Vbif + 0x200);
    if (Halt == MAX_UINT32 || (Halt & VigXins)) {
      MmioWrite32 (First, 1);
      return FALSE;
    }
    // Vendor CTL recovery holds reset while draining the active VIG clients.
    MmioWrite32 (Ctl + 0x60, BIT0);
    MmioWrite32 (Vbif + 0x200, Halt | VigXins);
    MemoryFence ();
    UINT32 Seen = 0;
    for (UINTN Attempt = 0; Attempt < 400; ++Attempt) {
      Seen = ReadDisplayRegister (Vbif + 0x204);
      if (Seen != MAX_UINT32 && ((Seen >> 16) & VigXins) == VigXins) {
        HardReset = TRUE;
        break;
      }
      MicroSecondDelay (40);
    }
    DEBUG ((DEBUG_WARN, "OPD2404 panel CTL hard reset: vbif_halt=%08x drained=%u\n",
      Seen, (UINT32)HardReset));
    if (!HardReset) {
      MmioWrite32 (Vbif + 0x200, Halt);
      MmioWrite32 (Ctl + 0x60, 0);
      MmioWrite32 (First, 1);
      return FALSE;
    }
  }
  for (UINTN Index = 0; Index < ARRAY_SIZE (Configuration); ++Index) {
    MmioWrite32 (Ctl + Configuration[Index], Saved[Index]);
  }
  MmioWrite32 (Ctl + 0xd0, BIT0);
  MemoryFence ();
  if (HardReset) {
    MmioWrite32 (Vbif + 0x200, Halt);
    MmioWrite32 (First, 1);
    MicroSecondDelay (20000);
    MmioWrite32 (Ctl + 0x60, 0);
    MemoryFence ();
    DEBUG ((DEBUG_WARN, "OPD2404 panel CTL hard reset release: sw=%08x status=%08x\n",
      ReadDisplayRegister (Ctl + 0x30), ReadDisplayRegister (Ctl + 0x64)));
  }
  BOOLEAN Restarted = RestartPanelFetch (Mdp);
  MmioWrite32 (First, 1);
  return Restarted;
}

STATIC VOID
MeasurePanelPattern (UINTN Base)
{
  CONST UINTN Mdp = 0x0ae00000;
  CONST UINTN Interfaces[] = { 0x36000, 0x37000 };
  CONST UINTN Mixers[] = { 0x45000, 0x46000, 0x47000, 0x48000 };
  // Clock controls in the FDT are relative to the MDP top at offset 0x1000.
  CONST UINTN PipeClocks[] = { 0x5330, 0x7330, 0x9330, 0xb330 };
  UINT32 Clocks = ReadDisplayRegister (0x00127004);
  BOOLEAN HasAhb = Clocks != MAX_UINT32 && (Clocks & BIT0) &&
                   (!(Clocks & BIT31) || (Clocks & BIT1));
  UINT32 State = HasAhb ? ReadDisplayRegister (0x0af09004) : MAX_UINT32;
  DEBUG ((DEBUG_WARN, "OPD2404 panel signature gate: ahb=%08x gdsc=%08x\n", Clocks, State));
  LogAppsSmmuStream (0x1c00);
  LogAppsSmmuStream (0x1c02);
  ReadPadUfsBoot ();
  if (State == MAX_UINT32 ||
      !(State & BIT16) || (State & BIT15) || ReadDisplayRegister (Mdp) != 0xa0000000) {
    return;
  }
  for (UINTN Link = 0; Link < ARRAY_SIZE (Interfaces); ++Link) {
    if (ReadDisplayRegister (Mdp + Interfaces[Link]) != 1) {
      return;
    }
  }
  LogPanelFetch (Mdp);
  LogPanelFramePath ("loader-voted", Mdp);
  // The two VIG stream IDs share the board's HF translation buffer. Read the
  // vendor port snapshots without fencing or stalling the display master.
  CONST UINTN QTB = 0x017d0000, VBIF = 0x0aeb0000;
  DEBUG ((DEBUG_WARN, "OPD2404 frame AXI: clk=%08x halt=%08x/%08x\n",
    ReadDisplayRegister (VBIF + 4), ReadDisplayRegister (VBIF + 0x208),
    ReadDisplayRegister (VBIF + 0x20c)));
  ReadPadUfsBoot ();
  DEBUG ((DEBUG_WARN, "OPD2404 frame QTB: id=%08x fence=%Lx/%Lx ot0=%Lx ot1=%Lx\n",
    ReadDisplayRegister (QTB), ReadDisplayRegister64 (QTB + 0x410), ReadDisplayRegister64 (QTB + 0x418),
    ReadDisplayRegister64 (QTB + 0xc10), ReadDisplayRegister64 (QTB + 0xc20)));
  ReadPadUfsBoot ();
  // Use the SM8650 DPU interface MISR's video input selector.
  UINT32 Original[ARRAY_SIZE (Interfaces)];
  UINT32 Underflow[ARRAY_SIZE (Interfaces)];
  UINT32 MixerControl[ARRAY_SIZE (Mixers)];
  for (UINTN Link = 0; Link < ARRAY_SIZE (Interfaces); ++Link) {
    Original[Link] = ReadDisplayRegister (Mdp + Interfaces[Link] + 0x180);
    Underflow[Link] = ReadDisplayRegister (Mdp + Interfaces[Link] + 0x48);
    if (Original[Link] == MAX_UINT32 || Underflow[Link] == MAX_UINT32 || (Original[Link] & BIT8)) {
      return;
    }
  }
  for (UINTN Mixer = 0; Mixer < ARRAY_SIZE (Mixers); ++Mixer) {
    UINTN Reg = Mdp + Mixers[Mixer];
    UINT32 Size = ReadDisplayRegister (Reg + 4);
    MixerControl[Mixer] = Size && Size != MAX_UINT32 ? ReadDisplayRegister (Reg + 0x310) : MAX_UINT32;
    DEBUG ((DEBUG_WARN, "OPD2404 panel mixer: idx=%u size=%08x misr=%08x\n",
      (UINT32)Mixer, Size, MixerControl[Mixer]));
  }
  ReadPadUfsBoot ();
  UINT32 OriginalFormat[4], OriginalColor[4];
  UINT32 OriginalClocks[ARRAY_SIZE (PipeClocks)];
  BOOLEAN ClocksForced = FALSE;
  BOOLEAN SolidFill = FALSE;
  UINT32 FirstSignature[ARRAY_SIZE (Interfaces)] = { 0 };
  UINT32 ChangedLinks = 0;
  for (UINTN Pattern = 0; Pattern < 11; ++Pattern) {
    if (Pattern == 1 || Pattern == 6) {
      DrawPanelPattern (Base, 0x0000ff00, 0x00ffff00);
    }
    if (Pattern == 3) {
      for (UINTN Pipe = 0; Pipe < ARRAY_SIZE (PipeClocks); ++Pipe) {
        OriginalClocks[Pipe] = ReadDisplayRegister (Mdp + PipeClocks[Pipe]);
        if (OriginalClocks[Pipe] != MAX_UINT32) {
          MmioWrite32 (Mdp + PipeClocks[Pipe], OriginalClocks[Pipe] | BIT0);
        }
      }
      ClocksForced = TRUE;
      MemoryFence ();
      if (!RestartPanelFetch (Mdp)) {
        DEBUG ((DEBUG_ERROR, "OPD2404 panel restart: inherited pipeline changed\n"));
        LogPanelFetch (Mdp);
        break;
      }
      ReadPadUfsBoot ();
    }
    if (Pattern == 4) {
      DrawPanelPattern (Base, 0x00ff0000, 0x000000ff);
    }
    if (Pattern == 5) {
      if (!RestartPanelTiming (Mdp, FALSE)) {
        DEBUG ((DEBUG_ERROR, "OPD2404 panel timing restart rejected\n"));
        ReadPadUfsBoot ();
        break;
      }
    }
    if (Pattern == 7) {
      for (UINTN Index = 0; Index < ARRAY_SIZE (OriginalFormat); ++Index) {
        UINTN Pipe = Mdp + 0x5000 + 0x2000 * Index;
        OriginalFormat[Index] = ReadDisplayRegister (Pipe + 0x30);
        OriginalColor[Index] = ReadDisplayRegister (Pipe + 0x3c);
        if (OriginalFormat[Index] != 0x000237ff || OriginalColor[Index] == MAX_UINT32) {
          break;
        }
        SolidFill = Index + 1 == ARRAY_SIZE (OriginalFormat);
      }
      if (!SolidFill) {
        break;
      }
      for (UINTN Index = 0; Index < ARRAY_SIZE (OriginalFormat); ++Index) {
        UINTN Pipe = Mdp + 0x5000 + 0x2000 * Index;
        MmioWrite32 (Pipe + 0x3c, 0xff00ff00);
        MmioWrite32 (Pipe + 0x30, OriginalFormat[Index] | BIT22);
      }
      RestartPanelFetch (Mdp);
    }
    if (Pattern == 8) {
      for (UINTN Index = 0; Index < ARRAY_SIZE (OriginalFormat); ++Index) {
        UINTN Pipe = Mdp + 0x5000 + 0x2000 * Index;
        MmioWrite32 (Pipe + 0x30, OriginalFormat[Index]);
        MmioWrite32 (Pipe + 0x3c, OriginalColor[Index]);
      }
      SolidFill = FALSE;
      if (!RestartPanelTiming (Mdp, TRUE)) {
        DEBUG ((DEBUG_WARN, "OPD2404 panel master timing restart rejected\n"));
        ReadPadUfsBoot ();
        break;
      }
    }
    if (Pattern == 9 && !ResetPanelControl (Mdp)) {
      DEBUG ((DEBUG_ERROR, "OPD2404 panel CTL reset or restoration failed\n"));
      ReadPadUfsBoot ();
      break;
    }
    if (Pattern == 10) {
      DrawPanelPattern (Base, 0x00ff0000, 0x000000ff);
    }
    for (UINTN Link = 0; Link < ARRAY_SIZE (Interfaces); ++Link) {
      if (Pattern == 2) {
        // Keep the framebuffer fixed while changing the interface fallback.
        MmioWrite32 (Mdp + Interfaces[Link] + 0x48, 0x00ff00ff);
      }
      UINTN Control = Mdp + Interfaces[Link] + 0x180;
      MmioWrite32 (Control, BIT10);
      MemoryFence ();
      MmioWrite32 (Control, BIT31 | BIT24 | BIT8 | BIT0);
    }
    for (UINTN Mixer = 0; Mixer < ARRAY_SIZE (Mixers); ++Mixer) {
      if (!(MixerControl[Mixer] & BIT8)) {
        UINTN Control = Mdp + Mixers[Mixer] + 0x310;
        MmioWrite32 (Control, BIT10);
        MemoryFence ();
        MmioWrite32 (Control, BIT31 | BIT8 | BIT0);
      }
    }
    MicroSecondDelay (100000);
    if (Pattern >= 3) {
      DEBUG ((DEBUG_WARN, "OPD2404 panel commit: pattern=%u pending=%08x start=%08x\n",
        (UINT32)Pattern, ReadDisplayRegister (Mdp + 0x16018), ReadDisplayRegister (Mdp + 0x1601c)));
    }
    for (UINTN Link = 0; Link < ARRAY_SIZE (Interfaces); ++Link) {
      UINTN Registers = Mdp + Interfaces[Link];
      UINT32 Control = ReadDisplayRegister (Registers + 0x180);
      UINT32 Signature = ReadDisplayRegister (Registers + 0x184);
      if (Pattern == 0 && (Control & BIT9)) {
        FirstSignature[Link] = Signature;
      }
      if (Pattern == 1 && (Control & BIT9) && FirstSignature[Link] &&
          Signature && Signature != FirstSignature[Link]) {
        ChangedLinks++;
      }
      UINT32 Frame = ReadDisplayRegister (Registers + 0xac);
      UINT32 UnderflowColor = ReadDisplayRegister (Registers + 0x48);
      DEBUG ((DEBUG_WARN, "OPD2404 panel signature: pattern=%u link=%u ctrl=%08x value=%08x frame=%u underflow_color=%08x\n",
              (UINT32)Pattern, (UINT32)Link, Control, Signature, Frame, UnderflowColor));
      MmioWrite32 (Registers + 0x180, Original[Link]);
      if (Pattern == 2) {
        MmioWrite32 (Registers + 0x48, Underflow[Link]);
      }
    }
    for (UINTN Mixer = 0; Mixer < ARRAY_SIZE (Mixers); ++Mixer) {
      if (!(MixerControl[Mixer] & BIT8)) {
        UINTN Control = Mdp + Mixers[Mixer] + 0x310;
        DEBUG ((DEBUG_WARN, "OPD2404 panel mixer signature: pattern=%u mixer=%u ctrl=%08x value=%08x\n",
          (UINT32)Pattern, (UINT32)Mixer, ReadDisplayRegister (Control), ReadDisplayRegister (Control + 4)));
        MmioWrite32 (Control, MixerControl[Mixer]);
      }
    }
    ReadPadUfsBoot ();
    if (Pattern == 1 && ChangedLinks == ARRAY_SIZE (Interfaces)) {
      DEBUG ((DEBUG_WARN, "OPD2404 panel both links followed the two framebuffer patterns\n"));
      break;
    }
  }
  if (SolidFill) {
    for (UINTN Index = 0; Index < ARRAY_SIZE (OriginalFormat); ++Index) {
      UINTN Pipe = Mdp + 0x5000 + 0x2000 * Index;
      MmioWrite32 (Pipe + 0x30, OriginalFormat[Index]);
      MmioWrite32 (Pipe + 0x3c, OriginalColor[Index]);
    }
    RestartPanelFetch (Mdp);
  }
  if (ClocksForced) {
    for (UINTN Pipe = 0; Pipe < ARRAY_SIZE (PipeClocks); ++Pipe) {
      if (OriginalClocks[Pipe] != MAX_UINT32) {
        MmioWrite32 (Mdp + PipeClocks[Pipe], OriginalClocks[Pipe]);
      }
    }
  }
  DrawPanelPattern (Base, 0x00ff0000, 0x000000ff);
}

STATIC VOID
RunPanelPattern (VOID)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop = NULL;
  EFI_STATUS Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info = Gop && Gop->Mode ? Gop->Mode->Info : NULL;
  // Two copies of each color differ only in the fourth byte read by the DPU.
  if (!EFI_ERROR (Status) && Info && Gop->Mode->FrameBufferBase == 0xd5100000 &&
      Gop->Mode->FrameBufferSize >= 3000U * 2120U * 4U &&
      Info->HorizontalResolution == 3000 && Info->VerticalResolution == 2120 &&
      Info->PixelsPerScanLine == 3000 && Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
    DrawPanelPattern ((UINTN)Gop->Mode->FrameBufferBase, 0x00ff0000, 0x000000ff);
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: panel alpha pattern installed\n"));
    ReadPadUfsBoot ();
    EFI_CPU_ARCH_PROTOCOL *Cpu;
    if (!EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu)) &&
        !EFI_ERROR (Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS,
                                                  DisplayReadException))) {
      MeasurePanelPattern ((UINTN)Gop->Mode->FrameBufferBase);
      Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, NULL);
    }
    for (UINTN Step = 0; Step < 4; ++Step) {
      RefreshWatchdog ();
      MicroSecondDelay (5000000);
    }
    RequestPsciReset ();
    CpuDeadLoop ();
  }
  DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: rejected panel alpha pattern GOP mode\n"));
  ReadPadUfsBoot ();
  RequestPsciReset ();
  CpuDeadLoop ();
}
#endif

STATIC VOID EFIAPI
ReportGop (EFI_EVENT Event, VOID *Context)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
  EFI_STATUS Status;

#if PAD_PROBE_HANDOFF_WATCHDOG == 1
  // UFS payload loading continues after ReadyToBoot. Refresh before it starts.
  BOOLEAN Refreshed = RefreshWatchdog ();
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: ReadyToBoot watchdog refresh %a\n",
          Refreshed ? "succeeded" : "failed"));
#endif
#if PAD_PROBE_RAMDISK_STATE == 1 || PAD_PROBE_UFS_READ
  mReadyToBoot = TRUE;
#endif
  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (EFI_ERROR (Status) || Gop->Mode == NULL || Gop->Mode->Info == NULL) {
    DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: ReadyToBoot with no current GOP mode (%r)\n", Status));
    return;
  }

  Info = Gop->Mode->Info;
  DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: GOP base=0x%Lx bytes=0x%Lx width=%u height=%u pixels_per_line=%u format=%u\n",
    Gop->Mode->FrameBufferBase, (UINT64)Gop->Mode->FrameBufferSize,
    Info->HorizontalResolution, Info->VerticalResolution, Info->PixelsPerScanLine, Info->PixelFormat));
}

#if PAD_PROBE_RAMDISK_STATE == 2
STATIC UINT64
ReadFdtAddress (CONST VOID *Data, INT32 Length)
{
  if ((Data != NULL) && (Length == 4)) {
    return Fdt32ToCpu (ReadUnaligned32 (Data));
  }
  if ((Data != NULL) && (Length == 8)) {
    return Fdt64ToCpu (ReadUnaligned64 (Data));
  }
  return 0;
}

STATIC UINTN
ReadInitrdState (VOID)
{
  EFI_HOB_GUID_TYPE *Hob;
  CONST VOID *Fdt;
  CONST VOID *Property;
  INT32 Chosen;
  INT32 Length = 0;
  UINT64 Start;
  UINT64 End;

  Hob = GetFirstGuidHob (&gSiliciumEntryArgHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64))) {
    return 0;
  }

  Fdt = (CONST VOID *)(UINTN)ReadUnaligned64 (GET_GUID_HOB_DATA (Hob));
  if ((Fdt == NULL) || (((UINTN)Fdt & 3) != 0) || (FdtCheckHeader (Fdt) != 0)) {
    return 1;
  }

  Chosen = FdtPathOffset (Fdt, "/chosen");
  if (Chosen < 0) {
    return 2;
  }
  Property = FdtGetProp (Fdt, Chosen, "linux,initrd-start", &Length);
  Start = ReadFdtAddress (Property, Length);
  Property = FdtGetProp (Fdt, Chosen, "linux,initrd-end", &Length);
  End = ReadFdtAddress (Property, Length);
  if ((Start == 0) || (End <= Start) || (End - Start < 8)) {
    return 3;
  }

  return CompareMem ((CONST VOID *)(UINTN)Start, "UNXNFAT1", 8) == 0 ? 5 : 4;
}
#endif

#if PAD_PROBE_RAMDISK_STATE == 4
STATIC UINTN
ReadStorageState (VOID)
{
  EFI_BLOCK_IO_PROTOCOL *Block;
  VOID *Interface;
  UINT8 Sector[512];

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiBlockIoProtocolGuid, NULL, (VOID **)&Block)) ||
      (Block->Media == NULL) || (Block->Media->BlockSize != sizeof (Sector))) {
    return 0;
  }
  if (EFI_ERROR (Block->ReadBlocks (Block, Block->Media->MediaId, 0, sizeof (Sector), Sector))) {
    return 1;
  }
  if ((Sector[510] != 0x55) || (Sector[511] != 0xaa) ||
      (CompareMem (Sector + 82, "FAT32   ", 8) != 0)) {
    return 2;
  }
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiDiskIoProtocolGuid, NULL, &Interface))) {
    return 3;
  }
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiSimpleFileSystemProtocolGuid, NULL, &Interface))) {
    return 4;
  }
  return 5;
}
#endif

#if PAD_PROBE_UFS_READ
#define PAD_UFS_BLOCK_BYTES  4096
#define PAD_UFS_LAST_BLOCK   61305855ULL

typedef enum {
  PadGptNoBlockBeforeEndOfDxe,
  PadGptNoBlockAfterEndOfDxe,
  PadGptNoBlockAtReadyToBoot,
  PadGptNoWholeDisk,
  PadGptOtherSectorSize,
  PadGptOtherCapacity,
  PadGptUnsupportedAlignment,
  PadGptScratchUnavailable,
  PadGptHeaderReadFailed,
  PadGptHeaderInvalid,
  PadGptEntriesUnverified,
  PadGptVerified
} PAD_GPT_RESULT;

STATIC UINTN
ReadUfsGpt (VOID)
{
  EFI_HANDLE                 *Handles;
  UINTN                      Count;
  EFI_PHYSICAL_ADDRESS       Page = 0;
  EFI_BLOCK_IO_PROTOCOL      *Block;
  EFI_PARTITION_TABLE_HEADER *Header;
  UINT32                     SavedCrc;
  UINT32                     CalculatedCrc;
  UINT32                     EntryCrc;
  UINTN                      EntryBytes;
  UINTN                      State = PadGptNoWholeDisk;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    if (mReadyToBoot) {
      return PadGptNoBlockAtReadyToBoot;
    }
    return mEndOfDxe ? PadGptNoBlockAfterEndOfDxe : PadGptNoBlockBeforeEndOfDxe;
  }
  if (EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, 1, &Page))) {
    gBS->FreePool (Handles);
    return PadGptScratchUnavailable;
  }
  Header = (EFI_PARTITION_TABLE_HEADER *)(UINTN)Page;
  for (UINTN Index = 0; Index < Count; ++Index) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Block)) ||
        (Block->Media == NULL) || !Block->Media->MediaPresent || Block->Media->LogicalPartition) {
      continue;
    }
    State = MAX (State, PadGptOtherSectorSize);
    if (Block->Media->BlockSize != PAD_UFS_BLOCK_BYTES) {
      continue;
    }
    State = MAX (State, PadGptOtherCapacity);
    if (Block->Media->LastBlock != PAD_UFS_LAST_BLOCK) {
      continue;
    }
    State = MAX (State, PadGptUnsupportedAlignment);
    if (Block->Media->IoAlign > EFI_PAGE_SIZE) {
      continue;
    }
    State = MAX (State, PadGptHeaderReadFailed);
    if (EFI_ERROR (Block->ReadBlocks (Block, Block->Media->MediaId, 1, PAD_UFS_BLOCK_BYTES, Header))) {
      continue;
    }
    State = MAX (State, PadGptHeaderInvalid);
    if ((Header->Header.Signature != EFI_PTAB_HEADER_ID) || (Header->Header.HeaderSize != 92) ||
        (Header->MyLBA != 1) || (Header->AlternateLBA != PAD_UFS_LAST_BLOCK) ||
        (Header->FirstUsableLBA != 6) || (Header->LastUsableLBA != 61305850ULL) ||
        (Header->PartitionEntryLBA != 2) || (Header->NumberOfPartitionEntries != 32) ||
        (Header->SizeOfPartitionEntry != 128)) {
      continue;
    }
    SavedCrc = Header->Header.CRC32;
    Header->Header.CRC32 = 0;
    if (EFI_ERROR (gBS->CalculateCrc32 (Header, Header->Header.HeaderSize, &CalculatedCrc)) ||
        (SavedCrc != CalculatedCrc)) {
      continue;
    }
    EntryCrc = Header->PartitionEntryArrayCRC32;
    EntryBytes = Header->NumberOfPartitionEntries * Header->SizeOfPartitionEntry;
    State = MAX (State, PadGptEntriesUnverified);
    if (!EFI_ERROR (Block->ReadBlocks (Block, Block->Media->MediaId, 2, PAD_UFS_BLOCK_BYTES, Header)) &&
        !EFI_ERROR (gBS->CalculateCrc32 (Header, EntryBytes, &CalculatedCrc)) && (EntryCrc == CalculatedCrc)) {
      State = PadGptVerified;
      break;
    }
  }
  gBS->FreePages (Page, 1);
  gBS->FreePool (Handles);
  return State;
}

#if PAD_PROBE_UFS_FAT
// Keep this group in sync with the board's DarwinBoot handoff patch.
STATIC CONST EFI_GUID mPadHandoff = { 0x8b8b01e2, 0xd703, 0x4884, { 0xa4, 0x34, 0x62, 0xa6, 0x52, 0xdb, 0xc1, 0x83 } };

STATIC BOOLEAN
IsPadBootPartition (EFI_HANDLE Handle)
{
  STATIC CONST EFI_GUID Id = { 0 }; /* Bind to the reviewed Boot partition before deploying. */
  EFI_DEVICE_PATH_PROTOCOL *Path = DevicePathFromHandle (Handle);
  if (Path == NULL || Id.Data1 == 0) {
    return FALSE;
  }
  for (EFI_DEVICE_PATH_PROTOCOL *Node = Path; !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
    if (DevicePathType (Node) != MEDIA_DEVICE_PATH || DevicePathSubType (Node) != MEDIA_HARDDRIVE_DP ||
        DevicePathNodeLength (Node) != sizeof (HARDDRIVE_DEVICE_PATH)) {
      continue;
    }
    HARDDRIVE_DEVICE_PATH Part;
    CopyMem (&Part, Node, sizeof (Part));
    return Part.PartitionNumber == 15 && Part.PartitionStart == 35091200ULL && Part.PartitionSize == 262144ULL &&
           Part.SignatureType == SIGNATURE_TYPE_GUID && CompareMem (Part.Signature, &Id, sizeof (Id)) == 0;
  }
  return FALSE;
}

STATIC BOOLEAN
ReadFilePrefix (EFI_FILE_PROTOCOL *Root, CHAR16 *Name, VOID *Data, UINTN Bytes)
{
  EFI_FILE_PROTOCOL *File;
  if (EFI_ERROR (Root->Open (Root, &File, Name, EFI_FILE_MODE_READ, 0))) {
    return FALSE;
  }
  UINTN Length = Bytes;
  EFI_STATUS Status = File->Read (File, &Length, Data);
  File->Close (File);
  return !EFI_ERROR (Status) && Length == Bytes;
}

#if !PAD_PROBE_SKIP_HANDOFF_LOG_WRITE
STATIC BOOLEAN
SavePadUfsLog (EFI_FILE_PROTOCOL *Root)
{
  STATIC CHAR16 LogPath[] = L"\\EFI\\UniXNU\\opd2404-uefi.log";
  EFI_FILE_PROTOCOL *File;
  EFI_STATUS Status = Root->Open (Root, &File, LogPath, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (!EFI_ERROR (Status) && File->Delete (File) != EFI_SUCCESS) {
    return FALSE;
  }
  Status = Root->Open (Root, &File, LogPath,
                                 EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }
  ADVANCED_LOGGER_ACCESS_MESSAGE_LINE_ENTRY Line = { 0 };
  UINTN Saved = 0;
  while (!EFI_ERROR (AdvancedLoggerAccessLibGetNextFormattedLine (&Line)) &&
         Line.MessageLen && Line.MessageLen <= 256 * 1024 - Saved) {
    UINTN Length = Line.MessageLen;
    Status = File->Write (File, &Length, Line.Message);
    if (EFI_ERROR (Status) || Length != Line.MessageLen) {
      Saved = 0;
      break;
    }
    Saved += Length;
  }
  AdvancedLoggerAccessLibReset (&Line);
  Status = File->Flush (File);
  File->Close (File);
  return Saved != 0 && !EFI_ERROR (Status);
}
#endif

STATIC UINTN
ReadPadUfsBoot (VOID)
{
  EFI_HANDLE *Handles;
  UINTN Count;
  UINTN State = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    return State;
  }
  for (UINTN Index = 0; Index < Count; ++Index) {
    EFI_BLOCK_IO_PROTOCOL *Block;
    if (!IsPadBootPartition (Handles[Index]) ||
        EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Block)) ||
        !Block->Media || !Block->Media->LogicalPartition || Block->Media->BlockSize != 4096 ||
        Block->Media->LastBlock != 262143ULL) {
      continue;
    }
    State = 1;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
      break;
    }
    State = 2;
    EFI_FILE_PROTOCOL *Root;
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
      break;
    }
    CHAR8 Config[8];
    UINT32 Mach[4];
    State = 3;
    if (ReadFilePrefix (Root, L"\\EFI\\UniXNU\\unixnu.toml", Config, sizeof (Config)) &&
        CompareMem (Config, "version ", sizeof (Config)) == 0) {
      State = 4;
      if (ReadFilePrefix (Root, L"\\EFI\\UniXNU\\Payloads\\kernel.macho", Mach, sizeof (Mach)) &&
          Mach[0] == 0xfeedfacf && Mach[1] == 0x0100000c && (Mach[2] & 0xffffff) == 2 && Mach[3] == 0xc) {
        State = 5;
      }
    }
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: installed UFS boot file state %u\n", (UINT32)State));
#if !PAD_PROBE_SKIP_HANDOFF_LOG_WRITE
    if (SavePadUfsLog (Root)) {
      State += 6;
    }
#endif
    Root->Close (Root);
    break;
  }
  gBS->FreePool (Handles);
  return State;
}

STATIC VOID EFIAPI
SaveHandoffLog (EFI_EVENT Event, VOID *Context)
{
#if PAD_PROBE_SKIP_HANDOFF_LOG_WRITE
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: checking installed boot files without writing to the FAT\n"));
#else
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: saving the loader handoff log before the final memory map\n"));
#endif
  ReadPadUfsBoot ();
}

#if PAD_PROBE_HANDOFF_WATCHDOG
STATIC EFI_GUID mHandoffWatchdogGuid = PAD_HANDOFF_WATCHDOG_GUID;

#if PAD_PROBE_HANDOFF_WATCHDOG == 1
// The first-stage tree can be in the Android kernel staging area even for a
// UFS boot. Record its actual extent alongside DarwinBoot's loader input log.
STATIC VOID
LogEntryTreeMemory (VOID)
{
  CONST EFI_HOB_GUID_TYPE *Hob = GetFirstGuidHob (&gSiliciumEntryArgHobGuid);
  if (Hob == NULL || GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64)) {
    DEBUG ((DEBUG_WARN, "OPD2404 entry memory: FDT handoff absent\n"));
    return;
  }
  UINT64 Base = ReadUnaligned64 (GET_GUID_HOB_DATA (Hob));
  CONST VOID *Fdt = (CONST VOID *)(UINTN)Base;
  if (Base == 0 || (Base & 3) != 0 || FdtCheckHeader (Fdt) != 0) {
    DEBUG ((DEBUG_WARN, "OPD2404 entry memory: invalid FDT\n"));
    return;
  }
  INTN Count = FdtGetNumberOfReserveMapEntries (Fdt);
  DEBUG ((DEBUG_WARN, "OPD2404 entry memory: FDT=0x%lx bytes=0x%x reserve-map entries=%d\n",
          Base, FdtTotalSize (Fdt), (INT32)Count));
  // The pre-exit firmware log is also needed for display and storage state.
  for (INTN Index = 0; Index < Count && Index < 16; ++Index) {
    UINT64 Address, Size;
    if (FdtGetReserveMapEntry (Fdt, Index, &Address, &Size) != 0) {
      break;
    }
    DEBUG ((DEBUG_WARN, "OPD2404 entry reserve: 0x%lx + 0x%lx\n", Address, Size));
  }
}

STATIC VOID
LogAppsSmmuStream (UINT32 Stream)
{
  // OPD2404 stock FDT: apps-smmu@15000000 serves UFS and the display.
  CONST UINTN Base = 0x15000000;
  CONST UINTN Bytes = 0x100000;
  UINT32 Control = MmioRead32 (Base);
  UINT32 Id0 = MmioRead32 (Base + 0x20);
  UINT32 Id1 = MmioRead32 (Base + 0x24);
  BOOLEAN Extended = (Control & BIT3) != 0;
  UINT32 Groups = MIN (Id0 & 0xFF, 128);
  UINTN Granule = (Id1 & BIT31) ? 0x10000 : 0x1000;
  UINTN GlobalPages = 1U << (((Id1 >> 28) & 7) + 1);

  DEBUG ((DEBUG_WARN, "OPD2404 Apps SMMU handoff: stream=%04x CR0=%08x ID0=%08x ID1=%08x ID2=%08x GFSR=%08x\n",
          Stream, Control, Id0, Id1, MmioRead32 (Base + 0x28), MmioRead32 (Base + 0x48)));
  for (UINT32 Index = 0; Index < Groups; ++Index) {
    UINT32 Match = MmioRead32 (Base + 0x800 + 4 * Index);
    UINT32 Route = MmioRead32 (Base + 0xC00 + 4 * Index);
    UINT32 Mask = (Match >> 16) & (Extended ? 0xFFFF : 0x7FFF);
    UINT32 Bank = Route & 0xFF;
    UINTN Context = (GlobalPages + Bank) * Granule;

    if (!(Extended ? (Route & BIT10) : (Match & BIT31)) ||
        (((Match ^ Stream) & 0xFFFF & ~Mask) != 0)) {
      continue;
    }
    DEBUG ((DEBUG_WARN, "OPD2404 Apps SMMU handoff: stream=%04x group=%u SMR=%08x S2CR=%08x\n",
            Stream, Index, Match, Route));
    if ((Route & (BIT16 | BIT17)) == 0 && Bank < (Id1 & 0xFF) &&
        Context + sizeof (UINT32) <= Bytes) {
      DEBUG ((DEBUG_WARN, "OPD2404 Apps SMMU handoff: stream=%04x bank=%u CBAR=%08x CBA2R=%08x SCTLR=%08x\n",
              Stream, Bank, MmioRead32 (Base + Granule + 4 * Bank),
              MmioRead32 (Base + Granule + 0x800 + 4 * Bank), MmioRead32 (Base + Context)));
#if PAD_PANEL_ALPHA_PATTERN
      if (Stream == 0x1c00 && Context + 0x70 <= Bytes) {
        DEBUG ((DEBUG_WARN, "OPD2404 display SMMU bank fault: status=%08x far=%08x/%08x syndrome=%08x\n",
          ReadDisplayRegister (Base + Context + 0x58), ReadDisplayRegister (Base + Context + 0x64),
          ReadDisplayRegister (Base + Context + 0x60), ReadDisplayRegister (Base + Context + 0x68)));
      }
#endif
    }
  }
}
#endif

#if PAD_CHARGER_ADSP
// Same protocol and UTF-16 entry point as the stock OPD2404
// ChargerLibTarget_LoadChargerFW. PILDxe owns the signed split images,
// their board carveouts, DTB preimage and power proxy.
typedef struct {
  UINT64 Revision;
  EFI_STATUS (EFIAPI *ProcessPilImageExt)(CONST CHAR16 *ImageName);
} PAD_PIL_PROTOCOL;

STATIC VOID
StartChargerAdsp (VOID)
{
  STATIC EFI_GUID PilGuid = {0x1f4f1da3, 0x4d8d, 0x4894, {0xba,0x2a,0x13,0xd3,0x20,0x7f,0x97,0x39}};
  EFI_HANDLE *Handles = NULL;
  UINTN Count = 0;
  BOOLEAN Found = FALSE;
  PAD_PIL_PROTOCOL *Pil = NULL;
  EFI_STATUS Status = gBS->LocateProtocol (&PilGuid, NULL, (VOID **)&Pil);
  if (EFI_ERROR (Status) || Pil == NULL || Pil->ProcessPilImageExt == NULL) {
    DEBUG ((DEBUG_WARN, "OPD2404 charger PIL: protocol %r\n", Status));
    return;
  }
  // This is called at TPL_APPLICATION, after BDS connected the UFS filesystems.
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) { return; }
  for (UINTN Index = 0; Index < Count && !Found; ++Index) {
    EFI_PARTITION_INFO_PROTOCOL *Part;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
    EFI_FILE_PROTOCOL *Root;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPartitionInfoProtocolGuid, (VOID **)&Part)) ||
        Part->Type != PARTITION_TYPE_GPT || StrnCmp (Part->Info.Gpt.PartitionName, L"modem_a", 36) ||
        EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        EFI_ERROR (Fs->OpenVolume (Fs, &Root))) { continue; }
    UINT32 Dtb, Image;
    Found = ReadFilePrefix (Root, L"\\image\\adsp_dtb.mdt", &Dtb, sizeof (Dtb)) && Dtb == 0x464c457f &&
            ReadFilePrefix (Root, L"\\image\\adsp.mdt", &Image, sizeof (Image)) && Image == 0x464c457f;
    Root->Close (Root);
  }
  gBS->FreePool (Handles);
  DEBUG ((DEBUG_WARN, "OPD2404 charger PIL: modem_a firmware=%u rev=%lx\n", Found, Pil->Revision));
  ReadPadUfsBoot ();
  if (Found) {
    RefreshWatchdog ();
    Status = Pil->ProcessPilImageExt (L"FULL_ADSP");
    DEBUG ((DEBUG_WARN, "OPD2404 charger PIL: FULL_ADSP returned %r\n", Status));
    ReadPadUfsBoot ();
  }
}
#endif

STATIC EFI_STATUS EFIAPI
PrepareWatchedHandoff (VOID)
{
#if PAD_CHARGER_ADSP
  StartChargerAdsp ();
#endif
#if PAD_PANEL_ALPHA_PATTERN
  gBS->SetTimer (mDeadline, TimerCancel, 0);
  RefreshWatchdog ();
#if PAD_DISPLAY_CLOCK_VOTE
  RequestDisplayClockVotes ();
#endif
  RunPanelPattern ();
#endif
#if PAD_DISPLAY_HANDOFF
  LogStockDisplayHandoff ();
  DEBUG ((DEBUG_ERROR, "OPD2404 display: saving snapshot marker before MMIO\n"));
  ReadPadUfsBoot ();
  LogDisplayHandoff ("loader", !PAD_DISPLAY_CLOCK_VOTE);
#if PAD_DISPLAY_CLOCK_VOTE
  RequestDisplayClockVotes ();
  LogDisplayHandoff ("clock-votes", TRUE);
#endif
#if PAD_LATE_NATIVE_DISPLAY
  StartNativeDisplay ();
  LogDisplayHandoff ("native-display", TRUE);
#endif
  ReadPadUfsBoot ();
#endif
#if PAD_PROBE_HANDOFF_WATCHDOG == 2
  DisarmWatchdog ();
  BOOLEAN Armed = ArmWatchdog (8000, 12000);
  if (Armed) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: waiting for independent watchdog expiry before handoff\n"));
    ReadPadUfsBoot ();
    // Distinct software recovery deadline if the independent watchdog did not reset the tablet.
    MicroSecondDelay (27000000ULL);
    DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: watchdog expiry unobserved, falling back to firmware reset\n"));
  }
#else
  if (RefreshWatchdog () || ArmWatchdog (PAD_WDT_BARK_MS, PAD_WDT_BITE_MS)) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: watchdog stays armed across ExitBootServices\n"));
    LogEntryTreeMemory ();
    LogAppsSmmuStream (0x60);
    ReadPadUfsBoot ();
    return EFI_SUCCESS;
  }
  DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: refusing kernel handoff without an armed watchdog\n"));
#endif
  DisarmWatchdog ();
  ReadPadUfsBoot ();
  RequestPsciReset ();
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return EFI_DEVICE_ERROR;
}

STATIC PAD_HANDOFF_WATCHDOG_PROTOCOL mHandoffWatchdog = { PrepareWatchedHandoff };
#endif
#endif

#if PAD_PROBE_UFS_GOP
STATIC UINTN
ReadPadGop (VOID)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop;
  EFI_STATUS Status = gBS->HandleProtocol (gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop);
  if (EFI_ERROR (Status)) {
    Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  }
  if (EFI_ERROR (Status)) {
    return 0;
  }
  if (Gop->Mode == NULL || Gop->Mode->Info == NULL || Gop->Mode->SizeOfInfo < sizeof (*Gop->Mode->Info)) {
    return 1;
  }
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Mode = Gop->Mode->Info;
  // This is the stock FDT's splash_region, reserved in the OPD2404 memory map.
  UINT64 Base = Gop->Mode->FrameBufferBase;
  UINT64 Size = Gop->Mode->FrameBufferSize;
  if (Base < 0xd5100000 || Base >= 0xd7c00000 || !Size || Size > 0xd7c00000 - Base) {
    return 2;
  }
  if (Mode->HorizontalResolution != 3000 || Mode->VerticalResolution != 2120 || Mode->PixelsPerScanLine < 3000 ||
      (UINT64)Mode->PixelsPerScanLine * 4 * Mode->VerticalResolution > Size) {
    return 3;
  }
  if (Mode->PixelFormat != PixelBlueGreenRedReserved8BitPerColor) {
    return 4;
  }
  if (mReadyToBoot) {
    return 7;
  }
  return mEndOfDxe ? 6 : 5;
}
#endif

#if PAD_PROBE_UFS_EARLY
STATIC VOID EFIAPI
ProbePublishedUfs (EFI_EVENT Event, VOID *Context)
{
  UINTN State = ReadUfsGpt ();
  if (State < PadGptHeaderReadFailed) {
    return;
  }
  // This is the bound whole disk; record its read before later DXE drivers.
  gBS->SetTimer (mDeadline, TimerCancel, 0);
  MicroSecondDelay ((31 + 4 * (State - PadGptHeaderReadFailed)) * 1000000ULL);
  RequestPsciReset ();
  CpuDeadLoop ();
}
#endif
#endif

STATIC VOID EFIAPI
ProbeDeadline (EFI_EVENT Event, VOID *Context)
{
#if PAD_PROBE_RAMDISK_STATE == 1
  EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop;
  VOID *Interface;
  UINTN State = 0;

  // The RAM disk is the sole block device in this firmware variant.
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiBlockIoProtocolGuid, NULL, &Interface))) {
    State |= BIT0;
  }
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiSimpleFileSystemProtocolGuid, NULL, &Interface))) {
    State |= BIT1;
  }
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop)) &&
      Gop->Mode != NULL && Gop->Mode->Info != NULL && Gop->Mode->FrameBufferSize != 0) {
    State |= BIT2;
  }
  if (mReadyToBoot) {
    State |= BIT3;
  }
  // This image has no USB log transport. Send the state via the reset delay.
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: RAM disk state 0x%x\n", (UINT32)State));
  MicroSecondDelay (State * 3000000ULL);
#elif PAD_PROBE_RAMDISK_STATE == 2
  UINTN State = ReadInitrdState ();

  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: FDT initrd state %u\n", (UINT32)State));
  MicroSecondDelay (State * 3000000ULL);
#elif PAD_PROBE_RAMDISK_STATE == 3
  UINTN State = ReadBdsState ();

  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: DXE architectural protocol state %u\n", (UINT32)State));
  MicroSecondDelay (State * 3000000ULL);
#elif PAD_PROBE_RAMDISK_STATE == 4
  UINTN State = ReadStorageState ();

  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: RAM disk sector and filesystem state %u\n", (UINT32)State));
  MicroSecondDelay (State * 3000000ULL);
#elif PAD_PROBE_UFS_READ && !PAD_PROBE_UFS_EARLY
  UINTN State = ReadUfsGpt ();

  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: UFS GPT state %u\n", (UINT32)State));
#if PAD_PROBE_UFS_FAT
  if (State == PadGptVerified) {
    MicroSecondDelay (55000000ULL + ReadPadUfsBoot () * 4000000ULL);
  } else
#endif
#if PAD_PROBE_UFS_GOP
  if (State == PadGptVerified) {
    MicroSecondDelay (43000000ULL + ReadPadGop () * 3000000ULL);
  } else
#endif
  {
    MicroSecondDelay (5000000ULL + State * 3000000ULL);
  }
#endif
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: requesting cold reset at firmware deadline\n"));
  RequestPsciReset ();
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
}

STATIC VOID EFIAPI
ProbeExitBootServices (EFI_EVENT Event, VOID *Context)
{
#if PAD_PROBE_RAMDISK_STATE || (PAD_PROBE_UFS_READ && !PAD_PROBE_UFS_FAT)
  RequestPsciReset ();
#endif
#if PAD_PROBE_HARDWARE_WATCHDOG && !PAD_PROBE_HANDOFF_WATCHDOG
  DisarmWatchdog ();
#endif
#if PAD_PROBE_EXCEPTION_RESET
  for (UINTN Index = 0; Index < ARRAY_SIZE (mExceptionTypes); ++Index) {
    if (mExceptionRegistered[Index]) {
      mCpu->RegisterInterruptHandler (mCpu, mExceptionTypes[Index], NULL);
    }
  }
#endif
  gBS->SetTimer (mDeadline, TimerCancel, 0);
  gBS->CloseEvent (mDeadline);
  mDeadline = NULL;
}

EFI_STATUS EFIAPI
PadProbeResetEntry (EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_EVENT ExitEvent;
  EFI_EVENT ReadyEvent;
  EFI_TIMER_ARCH_PROTOCOL *Timer;
  EFI_STATUS Status;

  Status = gBS->LocateProtocol (&gEfiTimerArchProtocolGuid, NULL, (VOID **)&Timer);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK,
                            ProbeDeadline, NULL, &mDeadline);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY,
                             ProbeExitBootServices, NULL,
                             &gEfiEventExitBootServicesGuid, &ExitEvent);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mDeadline);
    return Status;
  }

  Status = gBS->SetTimer (mDeadline, TimerRelative, PAD_DEADLINE_SECONDS * 10000000ULL);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (ExitEvent);
    gBS->CloseEvent (mDeadline);
    return Status;
  }

  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: firmware cold-reset deadline armed for %u seconds\n", PAD_DEADLINE_SECONDS));
#if PAD_PROBE_UFS_FAT
  EFI_EVENT HandoffEvent;
  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, SaveHandoffLog, NULL, &mPadHandoff, &HandoffEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: handoff log event could not be registered: %r\n", Status));
  }
#endif
#if PAD_PROBE_UFS_EARLY
  EFI_EVENT BlockEvent;
  VOID *Registration;
  Status = gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, ProbePublishedUfs, NULL, &BlockEvent);
  if (!EFI_ERROR (Status)) {
    Status = gBS->RegisterProtocolNotify (&gEfiBlockIoProtocolGuid, BlockEvent, &Registration);
    if (EFI_ERROR (Status)) {
      gBS->CloseEvent (BlockEvent);
    }
  }
  DEBUG ((DEBUG_WARN, "OPD2404-PROBE: UFS Block I/O notification %r\n", Status));
#endif
  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, ReportGop, NULL,
                             &gEfiEventReadyToBootGuid, &ReadyEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: could not schedule GOP report (%r)\n", Status));
  }
#if PAD_PROBE_RAMDISK_STATE == 3 || PAD_PROBE_UFS_READ
  EFI_EVENT EndOfDxeEvent;

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, ReportEndOfDxe, NULL,
                             &gEfiEndOfDxeEventGroupGuid, &EndOfDxeEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: could not track EndOfDxe (%r)\n", Status));
  }
#endif
#if PAD_PROBE_EXCEPTION_RESET
#if PAD_PROBE_EXCEPTION_IMAGE
#if PAD_PROBE_EXCEPTION_SPMI == 4
  VOID *Hob = GetFirstHob (EFI_HOB_TYPE_MEMORY_ALLOCATION);
  while (Hob != NULL) {
    CONST EFI_HOB_MEMORY_ALLOCATION *Allocation = Hob;
    if (CompareGuid (&Allocation->AllocDescriptor.Name, &gEfiHobMemoryAllocStackGuid)) {
      UINT64 Base = Allocation->AllocDescriptor.MemoryBaseAddress;
      UINT64 Size = Allocation->AllocDescriptor.MemoryLength;
      if ((Size >= 16) && (Size <= MAX_UINT64 - Base)) {
        mFirmwareStackBase = Base;
        mFirmwareStackEnd = Base + Size;
      }
      break;
    }
    Hob = GetNextHob (EFI_HOB_TYPE_MEMORY_ALLOCATION, GET_NEXT_HOB (Hob));
  }
#endif
  for (UINTN Index = 0; Index < SystemTable->NumberOfTableEntries; ++Index) {
    EFI_CONFIGURATION_TABLE *Entry = &SystemTable->ConfigurationTable[Index];
    if (CompareGuid (&Entry->VendorGuid, &gEfiDebugImageInfoTableGuid)) {
      mDebugImages = Entry->VendorTable;
      break;
    }
  }
#endif
  RegisterExceptionReset ();
#endif
#if PAD_PROBE_HANDOFF_WATCHDOG
#if PAD_PROBE_HANDOFF_WATCHDOG == 1 || PAD_DISPLAY_HANDOFF
  if (ArmWatchdog (PAD_WDT_BARK_MS, PAD_WDT_BITE_MS)) {
    DEBUG ((DEBUG_WARN, "OPD2404-PROBE: watchdog armed in DXE before UFS and kernel loading\n"));
  }
#endif
  Status = gBS->InstallProtocolInterface (&ImageHandle, &mHandoffWatchdogGuid, EFI_NATIVE_INTERFACE, &mHandoffWatchdog);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OPD2404-PROBE: could not publish the handoff watchdog protocol: %r\n", Status));
  }
#if PAD_DISPLAY_HANDOFF
  ObserveDisplayClockInitialization ();
#elif PAD_SPLASH_RAIL_VOTE
  ClaimSplashSupplies ();
#endif
#elif PAD_PROBE_HARDWARE_WATCHDOG
  ArmWatchdog (PAD_WDT_BARK_MS, PAD_WDT_BITE_MS);
#endif
  return EFI_SUCCESS;
}
