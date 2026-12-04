/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MemoryMapHelperLib.h>

// /dev/block/by-name/vendor_boot_a on this OPD2404, v4 header offset 24.
#define PAD_VENDOR_RAMDISK_BYTES  18460170U
#define PACKED_HEADER_BYTES       24U
#define PACKED_CHUNK_BYTES        SIZE_1MB
#define PACKED_INDEX_BYTES        8U

STATIC UINT64
ReadAddress (CONST VOID *Data, INT32 Size)
{
  return Size == 8 ? Fdt64ToCpu (ReadUnaligned64 (Data)) : Fdt32ToCpu (ReadUnaligned32 (Data));
}

STATIC INT32
SetAddress (VOID *Fdt, INT32 Node, CONST CHAR8 *Name, INT32 Size, UINT64 Address)
{
  UINT64 Cells64 = CpuToFdt64 (Address);
  UINT32 Cells32 = CpuToFdt32 ((UINT32)Address);

  return FdtSetProp (Fdt, Node, Name, Size == 8 ? (CONST VOID *)&Cells64 : (CONST VOID *)&Cells32, (UINT32)Size);
}

// The shared packer pads each compressed chunk to an eight-byte boundary.
STATIC UINTN
PackedFatSize (CONST UINT8 *Data, UINTN Available)
{
  UINT64 LogicalBytes;
  UINT32 Count;
  UINTN End;

  if ((Available < PACKED_HEADER_BYTES) || (CompareMem (Data, "UNXNFAT1", 8) != 0)) {
    return 0;
  }
  LogicalBytes = ReadUnaligned64 ((CONST UINT64 *)(Data + 8));
  Count = ReadUnaligned32 ((CONST UINT32 *)(Data + 20));
  if ((LogicalBytes == 0) || (LogicalBytes > SIZE_1GB) || (LogicalBytes % 512 != 0) ||
      (ReadUnaligned32 ((CONST UINT32 *)(Data + 16)) != PACKED_CHUNK_BYTES) ||
      (Count != (LogicalBytes + PACKED_CHUNK_BYTES - 1) / PACKED_CHUNK_BYTES)) {
    return 0;
  }
  End = PACKED_HEADER_BYTES + Count * PACKED_INDEX_BYTES;
  if (End > Available) {
    return 0;
  }

  for (UINT32 Index = 0; Index < Count; ++Index) {
    CONST UINT8 *Entry = Data + PACKED_HEADER_BYTES + Index * PACKED_INDEX_BYTES;
    UINTN Offset = ReadUnaligned32 ((CONST UINT32 *)Entry);
    UINTN Bytes = ReadUnaligned32 ((CONST UINT32 *)(Entry + 4));

    if ((Offset != End) || (Bytes < 8) || (Bytes > Available - End)) {
      return 0;
    }
    End = ALIGN_VALUE (End + Bytes, PACKED_INDEX_BYTES);
    if (End > Available) {
      return 0;
    }
  }
  return End;
}

EFI_STATUS EFIAPI
PadInitrdEntry (EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_HOB_GUID_TYPE *Hob;
  EFI_MEMORY_REGION_DESCRIPTOR LoadRegion;
  CONST VOID *Fdt;
  CONST VOID *StartProp;
  CONST VOID *EndProp;
  INT32 Chosen;
  INT32 StartSize;
  INT32 EndSize;
  UINT64 Start;
  UINT64 End;
  UINTN LastOffset;
  CONST UINT8 *Data;
  UINTN PayloadBytes = 0;
  UINTN Offset;
  UINT32 FdtBytes;
  VOID *Copy;

  Hob = GetFirstGuidHob (&gSiliciumEntryArgHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64))) {
    return EFI_NOT_FOUND;
  }
  Fdt = (CONST VOID *)(UINTN)ReadUnaligned64 (GET_GUID_HOB_DATA (Hob));
  if ((Fdt == NULL) || (((UINTN)Fdt & 3) != 0) || (FdtCheckHeader (Fdt) != 0)) {
    return EFI_COMPROMISED_DATA;
  }
  Chosen = FdtPathOffset (Fdt, "/chosen");
  if (Chosen < 0) {
    return EFI_NOT_FOUND;
  }
  StartProp = FdtGetProp (Fdt, Chosen, "linux,initrd-start", &StartSize);
  EndProp = FdtGetProp (Fdt, Chosen, "linux,initrd-end", &EndSize);
  if ((StartProp == NULL) || (EndProp == NULL) || ((StartSize != 4) && (StartSize != 8)) ||
      ((EndSize != 4) && (EndSize != 8))) {
    return EFI_NOT_FOUND;
  }

  Start = ReadAddress (StartProp, StartSize);
  End = ReadAddress (EndProp, EndSize);
  if (EFI_ERROR (LocateMemoryRegionByName ("Kernel", &LoadRegion)) ||
      (Start < LoadRegion.Address) || (End > LoadRegion.Address + LoadRegion.Length) ||
      (End <= Start) || (End - Start < PACKED_HEADER_BYTES)) {
    return EFI_COMPROMISED_DATA;
  }

  // ABL may prepend all or part of the vendor ramdisk, without alignment.
  Data = (CONST UINT8 *)(UINTN)Start;
  LastOffset = MIN ((UINTN)(End - Start - PACKED_HEADER_BYTES), EFI_PAGES_TO_SIZE (EFI_SIZE_TO_PAGES (PAD_VENDOR_RAMDISK_BYTES)));
  for (Offset = 0; Offset <= LastOffset; ++Offset) {
    if (Data[Offset] == 'U') {
      PayloadBytes = PackedFatSize (Data + Offset, (UINTN)(End - Start) - Offset);
      if (PayloadBytes != 0) {
        break;
      }
    }
  }
  if (PayloadBytes == 0) {
    return EFI_NOT_FOUND;
  }
  if ((Offset == 0) && (PayloadBytes == End - Start)) {
    return EFI_SUCCESS;
  }

  FdtBytes = FdtTotalSize (Fdt);
  Copy = AllocateCopyPool (FdtBytes, Fdt);
  if (Copy == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  if ((SetAddress (Copy, Chosen, "linux,initrd-start", StartSize, Start + Offset) != 0) ||
      (SetAddress (Copy, Chosen, "linux,initrd-end", EndSize, Start + Offset + PayloadBytes) != 0)) {
    FreePool (Copy);
    return EFI_COMPROMISED_DATA;
  }

  WriteUnaligned64 (GET_GUID_HOB_DATA (Hob), (UINT64)(UINTN)Copy);
  DEBUG ((DEBUG_ERROR, "OPD2404 initrd: vendor prefix %lu, FAT payload %lu\n", (UINT64)Offset, (UINT64)PayloadBytes));
  return EFI_SUCCESS;
}
