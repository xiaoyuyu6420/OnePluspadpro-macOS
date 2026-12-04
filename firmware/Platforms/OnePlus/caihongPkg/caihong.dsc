##
#
#  Copyright (c) 2011 - 2022, ARM Limited. All rights reserved.
#  Copyright (c) 2014, Linaro Limited. All rights reserved.
#  Copyright (c) 2015 - 2020, Intel Corporation. All rights reserved.
#  Copyright (c) 2018, Bingxing Wang. All rights reserved.
#  Copyright (c) Microsoft Corporation.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
#
##

################################################################################
#
# Defines Section - statements that will be processed to create a Makefile.
#
################################################################################
[Defines]
  PLATFORM_NAME                  = caihong
  PLATFORM_GUID                  = 3E5A7C91-8B2D-4F46-9A15-C7D0E62F4B83
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  DEFINE PAD_PROBE_RESET         = 0
  DEFINE PAD_PROBE_HARDWARE_WATCHDOG = 0
  DEFINE PAD_PROBE_HANDOFF_WATCHDOG = 0
  DEFINE PAD_PROBE_EXCEPTION_RESET = 0
  DEFINE PAD_PROBE_EXCEPTION_DELAY = 8
  DEFINE PAD_PROBE_EXCEPTION_IMAGE = 0
  DEFINE PAD_PROBE_EXCEPTION_FV_INDEX = 0
  DEFINE PAD_PROBE_EXCEPTION_SPMI  = 0
  DEFINE PAD_PROBE_RAMDISK_STATE  = 0
  DEFINE PAD_PROBE_UFS_READ       = 0
  DEFINE PAD_PROBE_UFS_EARLY      = 0
  DEFINE PAD_PROBE_UFS_GOP        = 0
  DEFINE PAD_DISPLAY_HANDOFF     = 0
  DEFINE PAD_NATIVE_DISPLAY      = 0
  DEFINE PAD_LATE_NATIVE_DISPLAY = 0
  DEFINE PAD_DISPLAY_CLOCK_VOTE  = 0
  DEFINE PAD_SPLASH_RAIL_VOTE    = 0
  DEFINE PAD_TRACE_DISPLAY_CLOCK = 0
  DEFINE PAD_KEEP_FIRMWARE_DISPLAY = 0
  DEFINE PAD_PANEL_ALPHA_PATTERN = 0
  DEFINE PAD_PROBE_UFS_FAT        = 0
  DEFINE PAD_PROBE_SKIP_HANDOFF_LOG_WRITE = 0
  DEFINE PAD_PROBE_XNU_PAGES      = 0
  DEFINE PAD_PROBE_USB_LOG       = 0
  DEFINE PAD_PROBE_OUTPUT        = Build/caihongProbePkg
  DEFINE PAD_RAMDISK_ONLY        = 0
  DEFINE PAD_CHARGER_ADSP        = 0
  DEFINE PAD_UFS_BOOT            = 0
  DEFINE PAD_UFS_STOCK_HEAP       = 0
!if $(PAD_PROBE_RESET) == 1
  OUTPUT_DIRECTORY               = $(PAD_PROBE_OUTPUT)
!else
  OUTPUT_DIRECTORY               = Build/caihongPkg
!endif
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = caihongPkg/caihong.fdf
!if $(PAD_NATIVE_DISPLAY) == 1
  USE_CUSTOM_DISPLAY_DRIVER      = 1
!else
  USE_CUSTOM_DISPLAY_DRIVER      = 0
!endif

  #
  # 0 = SM8650-AA
  # 1 = SM8650-Q-AA
  # 2 = SM8650-AB
  # 3 = SM8650-Q-AB
  # 4 = SM8650-AC
  #
  SOC_TYPE                       = 2

!include LanaiPkg/LanaiPkg.dsc.inc

!if $(PAD_RAMDISK_ONLY) == 1 || ($(PAD_UFS_BOOT) == 1 && $(PAD_UFS_STOCK_HEAP) == 0)
[BuildOptions]
  *_*_AARCH64_CC_FLAGS = -DPAD_CAPTURED_RAM_BANK=1 -DPAD_DISPLAY_HANDOFF=$(PAD_DISPLAY_HANDOFF) -DPAD_NATIVE_DISPLAY=$(PAD_NATIVE_DISPLAY) -DPAD_LATE_NATIVE_DISPLAY=$(PAD_LATE_NATIVE_DISPLAY) -DPAD_DISPLAY_CLOCK_VOTE=$(PAD_DISPLAY_CLOCK_VOTE) -DPAD_TRACE_DISPLAY_CLOCK=$(PAD_TRACE_DISPLAY_CLOCK) -DPAD_SPLASH_RAIL_VOTE=$(PAD_SPLASH_RAIL_VOTE)
!endif

[PcdsFixedAtBuild]
  # Allocate the DXE log from reserved UEFI pages; no guessed physical address.
  gAdvLoggerPkgTokenSpaceGuid.PcdAdvancedLoggerPages|256
  gUniXNUPkgTokenSpaceGuid.PcdUniXNUDeviceModel|"opd2404"
!if $(PAD_UFS_BOOT) == 1
  gUniXNUPkgTokenSpaceGuid.PcdUniXNUDebugLevel|0x00000002
!endif
  #
  # DDR Memory
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  #
  # UEFI Stack
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xA760D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"OnePlus"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"OnePlus Pad Pro"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"OnePlus Pad Pro"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"OPD2404"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"OPD2404"

  #
  # Simple Frame Buffer
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|3000
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2120
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  #
  # Platform PEI
  #
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

[LibraryClasses]
  #
  # UniXNU
  #
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf
  FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf
  AdvancedLoggerAccessLib|AdvLoggerPkg/Library/AdvancedLoggerAccessLib/AdvancedLoggerAccessLib.inf
  AdvancedLoggerHdwPortLib|AdvLoggerPkg/Library/AdvancedLoggerHdwPortLibNull/AdvancedLoggerHdwPortLibNull.inf
  AssertLib|AdvLoggerPkg/Library/AssertLib/AssertLib.inf
  QrEncoderLib|MsGraphicsPkg/Library/QrEncoderLib/QrEncoderLib.inf

  #
  # Memory Libraries
  #
  MemoryMapLib|caihongPkg/Library/MemoryMapLib/MemoryMapLib.inf

  #
  # QCOM Libraries
  #
  ConfigurationMapLib|caihongPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf
!if $(PAD_RAMDISK_ONLY) == 1
  DeviceBootManagerLib|caihongPkg/Library/PadRamDiskBootManagerLib/PadRamDiskBootManagerLib.inf
!endif

[LibraryClasses.common.DXE_CORE]
  AdvancedLoggerLib|AdvLoggerPkg/Library/AdvancedLoggerLib/DxeCore/AdvancedLoggerLib.inf
  DebugLib|AdvLoggerPkg/Library/BaseDebugLibAdvancedLogger/BaseDebugLibAdvancedLogger.inf

[LibraryClasses.common.DXE_DRIVER, LibraryClasses.common.UEFI_DRIVER, LibraryClasses.common.UEFI_APPLICATION]
  AdvancedLoggerLib|AdvLoggerPkg/Library/AdvancedLoggerLib/Dxe/AdvancedLoggerLib.inf
  DebugLib|AdvLoggerPkg/Library/BaseDebugLibAdvancedLogger/BaseDebugLibAdvancedLogger.inf

[PcdsFeatureFlag]
  # Keep the collection in memory; never publish a locator through NVRAM.
  gAdvLoggerPkgTokenSpaceGuid.PcdAdvancedLoggerLocator|FALSE

[Components]
  #
  # UniXNU boot manager and the Darwin loader
  #
!if $(PAD_UFS_BOOT) == 0
  UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
!endif
!if $(PAD_RAMDISK_ONLY) == 1
  caihongPkg/Drivers/PadInitrdDxe/PadInitrdDxe.inf
!endif
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/AdvancedLogDxe/AdvancedLogDxe.inf
!if $(PAD_PROBE_RESET) == 1
  caihongPkg/Drivers/PadProbeResetDxe/PadProbeResetDxe.inf {
    <BuildOptions>
      *_*_AARCH64_CC_FLAGS = -DPAD_PROBE_HARDWARE_WATCHDOG=$(PAD_PROBE_HARDWARE_WATCHDOG) -DPAD_PROBE_HANDOFF_WATCHDOG=$(PAD_PROBE_HANDOFF_WATCHDOG) -DPAD_PROBE_EXCEPTION_RESET=$(PAD_PROBE_EXCEPTION_RESET) -DPAD_PROBE_EXCEPTION_DELAY=$(PAD_PROBE_EXCEPTION_DELAY) -DPAD_PROBE_EXCEPTION_IMAGE=$(PAD_PROBE_EXCEPTION_IMAGE) -DPAD_PROBE_EXCEPTION_FV_INDEX=$(PAD_PROBE_EXCEPTION_FV_INDEX) -DPAD_PROBE_EXCEPTION_SPMI=$(PAD_PROBE_EXCEPTION_SPMI) -DPAD_CHARGER_ADSP=$(PAD_CHARGER_ADSP) -DPAD_PROBE_RAMDISK_STATE=$(PAD_PROBE_RAMDISK_STATE) -DPAD_PROBE_UFS_READ=$(PAD_PROBE_UFS_READ) -DPAD_PROBE_UFS_EARLY=$(PAD_PROBE_UFS_EARLY) -DPAD_PROBE_UFS_GOP=$(PAD_PROBE_UFS_GOP) -DPAD_PROBE_UFS_FAT=$(PAD_PROBE_UFS_FAT) -DPAD_PROBE_SKIP_HANDOFF_LOG_WRITE=$(PAD_PROBE_SKIP_HANDOFF_LOG_WRITE) -DPAD_KEEP_FIRMWARE_DISPLAY=$(PAD_KEEP_FIRMWARE_DISPLAY) -DPAD_PANEL_ALPHA_PATTERN=$(PAD_PANEL_ALPHA_PATTERN)
  }
!endif
!if $(PAD_PROBE_USB_LOG) == 1
  caihongPkg/Drivers/PadUsbLogDxe/PadUsbLogDxe.inf
!endif
  DarwinBootPkg/Driver/DarwinBoot.inf {
    <BuildOptions>
      *_*_AARCH64_CC_FLAGS = -DPAD_PROBE_UFS_FAT=$(PAD_PROBE_UFS_FAT) -DPAD_PROBE_XNU_PAGES=$(PAD_PROBE_XNU_PAGES) -DPAD_PROBE_HANDOFF_WATCHDOG=$(PAD_PROBE_HANDOFF_WATCHDOG) -DPAD_KEEP_FIRMWARE_DISPLAY=$(PAD_KEEP_FIRMWARE_DISPLAY)
  }

  #
  # ACPI Tables
  #
  #caihong/AcpiTables.inf
