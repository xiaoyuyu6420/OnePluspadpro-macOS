/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <Uefi.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/UefiBootManagerLib.h>

EFI_HANDLE EFIAPI
DeviceBootManagerBeforeConsole (EFI_DEVICE_PATH_PROTOCOL **DevicePath, BDS_CONSOLE_CONNECT_ENTRY **Consoles)
{
  if (DevicePath != NULL) {
    *DevicePath = NULL;
  }
  if (Consoles != NULL) {
    *Consoles = NULL;
  }
  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL **EFIAPI
DeviceBootManagerAfterConsole (VOID)
{
  // Connect the read-only RAM disk to the standard Disk I/O and FAT drivers.
  EfiBootManagerConnectAll ();
  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL **EFIAPI
DeviceBootManagerOnDemandConInConnect (VOID)
{
  return NULL;
}

EFI_STATUS EFIAPI
DeviceBootManagerPriorityBoot (EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
  return EFI_NOT_FOUND;
}

VOID EFIAPI
DeviceBootManagerProcessBootCompletion (EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
}

VOID EFIAPI
DeviceBootManagerBdsEntry (VOID)
{
}

VOID EFIAPI
DeviceBootManagerUnableToBoot (VOID)
{
}
