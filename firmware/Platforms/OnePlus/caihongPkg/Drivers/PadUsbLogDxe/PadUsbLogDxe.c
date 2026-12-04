/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <Uefi.h>
#include <IndustryStandard/ArmStdSmc.h>
#include <IndustryStandard/Usb.h>
#include <Protocol/AdvancedLogger.h>

// The vendor extension predates equivalent definitions in MdePkg.
#define USB_BOS_DESCRIPTOR QCOM_USB_BOS_DESCRIPTOR
#define USB_INTERFACE_ASSOCIATION_DESCRIPTOR QCOM_USB_INTERFACE_ASSOCIATION_DESCRIPTOR
#define USB_DESC_TYPE_BOS QCOM_USB_DESC_TYPE_BOS
#define USB_DESC_TYPE_INTERFACE_ASSOCIATION QCOM_USB_DESC_TYPE_INTERFACE_ASSOCIATION
#include <Protocol/EFIUsbDevice.h>
#undef USB_BOS_DESCRIPTOR
#undef USB_INTERFACE_ASSOCIATION_DESCRIPTOR
#undef USB_DESC_TYPE_BOS
#undef USB_DESC_TYPE_INTERFACE_ASSOCIATION

#include <Library/AdvancedLoggerAccessLib.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define LOG_LIMIT             (256 * 1024)
#define BULK_CHUNK            4096
#define BULK_IN               0x81
#define USB_BUDGET_NS         15000000000ULL

#pragma pack(1)
typedef struct {
  USB_CONFIG_DESCRIPTOR Config;
  USB_INTERFACE_DESCRIPTOR Interface;
  USB_ENDPOINT_DESCRIPTOR In;
} PAD_USB_CONFIG;

typedef struct {
  CHAR8 Signature[8];
  UINT32 LogBytes;
} PAD_LOG_HEADER;
#pragma pack()

// pid.codes 1209:0001 is shared for private development only. The receiver
// also requires the bound port, tablet-only serial and product string.
STATIC USB_DEVICE_DESCRIPTOR mDevice = {
  sizeof (USB_DEVICE_DESCRIPTOR), USB_DESC_TYPE_DEVICE, 0x0200,
  0, 0, 0, 64, 0x1209, 0x0001, 0x0100, 0, 1, 2, 1
};
STATIC USB_DEVICE_QUALIFIER_DESCRIPTOR mQualifier = {
  sizeof (USB_DEVICE_QUALIFIER_DESCRIPTOR), 6, 0x0200, 0, 0, 0, 64, 1, 0
};
STATIC PAD_USB_CONFIG mConfig = {
  { sizeof (USB_CONFIG_DESCRIPTOR), USB_DESC_TYPE_CONFIG, sizeof (PAD_USB_CONFIG), 1, 1, 0, 0x80, 50 },
  { sizeof (USB_INTERFACE_DESCRIPTOR), USB_DESC_TYPE_INTERFACE, 0, 0, 1, 0xff, 0, 0, 0 },
  { sizeof (USB_ENDPOINT_DESCRIPTOR), USB_DESC_TYPE_ENDPOINT, BULK_IN, USB_ENDPOINT_BULK, 512, 0 },
};
STATIC struct { UINT8 Length; UINT8 Type; CHAR16 Text[1]; } mLanguage =
  { 4, USB_DESC_TYPE_STRING, { 0x0409 } };
#define PAD_STRING_DESCRIPTOR(Name, Value) \
  STATIC struct { UINT8 Length; UINT8 Type; CHAR16 Text[sizeof (Value) / sizeof (CHAR16)]; } Name = \
    { sizeof (Value), USB_DESC_TYPE_STRING, Value }
PAD_STRING_DESCRIPTOR (mProduct, L"OPD2404 UEFI Log");
PAD_STRING_DESCRIPTOR (mSerial, L"UNBOUND_PAD_CDC");
STATIC VOID *mConfigs[] = { &mConfig };
STATIC USB_STRING_DESCRIPTOR *mStrings[] = {
  (USB_STRING_DESCRIPTOR *)&mLanguage,
  (USB_STRING_DESCRIPTOR *)&mProduct,
  (USB_STRING_DESCRIPTOR *)&mSerial,
};

STATIC UINTN
SnapshotLog (UINT8 *Buffer)
{
  ADVANCED_LOGGER_ACCESS_MESSAGE_LINE_ENTRY Line = { 0 };
  UINTN Bytes = 0;

  while (!EFI_ERROR (AdvancedLoggerAccessLibGetNextFormattedLine (&Line))) {
    if ((Line.MessageLen == 0) || (Line.MessageLen > LOG_LIMIT - Bytes)) {
      break;
    }
    CopyMem (Buffer + Bytes, Line.Message, Line.MessageLen);
    Bytes += Line.MessageLen;
  }
  AdvancedLoggerAccessLibReset (&Line);
  return Bytes;
}

STATIC EFI_STATUS
WaitUsb (
  EFI_USB_DEVICE_PROTOCOL *Usb,
  UINT64 StartedAt,
  VOID *Transfer,
  UINTN TransferBytes
  )
{
  USB_DEVICE_EVENT Event;
  USB_DEVICE_EVENT_DATA Data;
  UINTN DataSize;
  EFI_STATUS Status;

  while (GetTimeInNanoSecond (GetPerformanceCounter () - StartedAt) < USB_BUDGET_NS) {
    DataSize = sizeof (Data);
    Status = Usb->HandleEvent (&Event, &DataSize, &Data);
    if (EFI_ERROR (Status) && (Status != EFI_NOT_READY)) {
      return Status;
    }
    if (!EFI_ERROR (Status)) {
      if ((Event == UsbDeviceEventDeviceStateChange) && (DataSize >= sizeof (Data.DeviceState))) {
        if ((Transfer == NULL) && (Data.DeviceState == UsbDeviceStateConnected)) {
          return EFI_SUCCESS;
        }
        if ((Transfer != NULL) && (Data.DeviceState == UsbDeviceStateDisconnected)) {
          return EFI_NO_MEDIA;
        }
      } else if ((Event == UsbDeviceEventTransferNotification) &&
                 (DataSize >= sizeof (Data.TransferOutcome)) &&
                 (Transfer != NULL) && (Data.TransferOutcome.DataBuffer == Transfer) &&
                 (Data.TransferOutcome.Status != UsbDeviceTransferStatusActive)) {
        return (Data.TransferOutcome.Status == UsbDeviceTransferStatusCompleteOK &&
                Data.TransferOutcome.BytesCompleted == TransferBytes) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
      } else if ((Event == UsbDeviceEventOemEvent) &&
                 (DataSize >= sizeof (Data.OemData)) && (Data.OemData.Context != NULL)) {
        FreePool (Data.OemData.Context);
      }
    }
    MicroSecondDelay (1000);
  }
  return EFI_TIMEOUT;
}

STATIC EFI_STATUS
Send (EFI_USB_DEVICE_PROTOCOL *Usb, UINT64 StartedAt, VOID *Tx, UINTN Bytes)
{
  EFI_STATUS Status;

  Status = Usb->Send (BULK_IN, Bytes, Tx);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = WaitUsb (Usb, StartedAt, Tx, Bytes);
  if (EFI_ERROR (Status)) {
    Usb->AbortXfer (BULK_IN);
  }
  return Status;
}

STATIC EFI_STATUS
Export (EFI_USB_DEVICE_PROTOCOL *Usb, CONST UINT8 *Log, UINTN LogBytes)
{
  EFI_STATUS Status;
  VOID *Tx = NULL;
  UINT64 StartedAt = GetPerformanceCounter ();
  PAD_LOG_HEADER Header = { { 'P', 'A', 'D', 'L', 'O', 'G', '0', '1' }, (UINT32)LogBytes };

  Status = Usb->Start (&mDevice, mConfigs, &mQualifier, NULL, ARRAY_SIZE (mStrings), mStrings);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = WaitUsb (Usb, StartedAt, NULL, 0);
  if (!EFI_ERROR (Status)) {
    Status = Usb->AllocateTransferBuffer (BULK_CHUNK, &Tx);
  }
  if (!EFI_ERROR (Status)) {
    CopyMem (Tx, &Header, sizeof (Header));
    Status = Send (Usb, StartedAt, Tx, sizeof (Header));
    for (UINTN Offset = 0; !EFI_ERROR (Status) && Offset < LogBytes; ) {
      UINTN Count = MIN (BULK_CHUNK, LogBytes - Offset);
      CopyMem (Tx, Log + Offset, Count);
      Status = Send (Usb, StartedAt, Tx, Count);
      Offset += Count;
    }
    // On failure the reset reclaims the transfer buffer after USB stops.
    if (!EFI_ERROR (Status)) {
      Usb->FreeTransferBuffer (Tx);
    }
  }
  Usb->Stop ();
  return Status;
}

EFI_STATUS EFIAPI
PadUsbLogEntry (EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_USB_DEVICE_PROTOCOL *Usb;
  EFI_STATUS Status;
  UINT8 *Log;
  ARM_SMC_ARGS Reset = { 0 };

  Status = gBS->LocateProtocol (&gEfiUsbDeviceProtocolGuid, NULL, (VOID **)&Usb);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Log = AllocatePool (LOG_LIMIT);
  if (Log != NULL) {
    DEBUG ((DEBUG_WARN, "OPD2404 USB: DXE logger and USB device protocols available\n"));
    Status = Export (Usb, Log, SnapshotLog (Log));
    FreePool (Log);
  } else {
    Status = EFI_OUT_OF_RESOURCES;
  }
  Reset.Arg0 = ARM_SMC_ID_PSCI_SYSTEM_RESET;
  ArmCallSmc (&Reset);
  return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
}
