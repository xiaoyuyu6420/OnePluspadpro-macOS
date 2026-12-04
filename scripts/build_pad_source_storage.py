#!/usr/bin/env python3
"""Build the board's source-storage composition through the existing recipe."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import types


tree = Path(__file__).resolve().parents[1]
device = Path(os.environ["UNIXNU_DEVICE"]).resolve()
os.environ["XNU_SOURCE_STORAGE_TABLES"] = "userdata"
direct_ufs = os.environ.get("UNIXNU_PAD_DIRECT_UFS") == "1"
geni_spi = (tree / "drivers/QcomGeniSpi").resolve()
view = tree / "build/opd2404-storage-device"
(view / "drivers").mkdir(parents=True, exist_ok=True)
ufs_source = tree / "drivers/ShengUfs"
if direct_ufs:
    # The source view is generated per build. Keep the pinned source untouched.
    ufs_source = tree / "build/opd2404-direct-ufs/ShengUfs"
    shutil.copytree(tree / "drivers/ShengUfs", ufs_source, dirs_exist_ok=True, ignore=shutil.ignore_patterns(".git"))
    root_layout = ufs_source / "RootLayout.h"
    layout_source = root_layout.read_text()
    layout_changes = {
        "  uint64_t userdataFirst, userdataLast;   // 4096-byte LBAs on LUN 0":
            "  uint64_t userdataFirst, userdataLast;   // 4096-byte LBAs on LUN 0\n"
            "  uint64_t dataFirst, dataLast, bootFirst, bootLast;",
        '  static const char wanted[] = "userdata";':
            '  static const char wanted[] = "unixnu-root";',
        "    if (match) {\n      if (found) {":
            "    auto nameMatch = [entry](const char *name) {\n"
            "      for (unsigned c = 0; c < 36; ++c) {\n"
            "        if (entry[56 + 2 * c] != static_cast<uint8_t> (name[c]) || entry[57 + 2 * c] != 0) return false;\n"
            "        if (!name[c]) return true;\n"
            "      }\n"
            "      return false;\n"
            "    };\n"
            '    if (nameMatch ("unixnu-data")) {\n'
            '      if (layout->dataFirst) { *why = "duplicate unixnu-data partition"; return false; }\n'
            "      layout->dataFirst = entryFirst;\n"
            "      layout->dataLast = entryLast;\n"
            "    }\n"
            '    if (nameMatch ("unixnu-boot")) {\n'
            '      if (layout->bootFirst) { *why = "duplicate unixnu-boot partition"; return false; }\n'
            "      layout->bootFirst = entryFirst;\n"
            "      layout->bootLast = entryLast;\n"
            "    }\n"
            "    if (match) {\n      if (found) {",
    }
    for old, new in layout_changes.items():
        if layout_source.count(old) != 1:
            raise SystemExit(f"Review the changed UFS RootLayout at {old}")
        layout_source = layout_source.replace(old, new)
    root_layout.write_text(layout_source)
    # APFS Data callers release their buffers after I/O returns. An ambiguous completion
    # can leave DMA active, so use the controller's boot-lifetime slot buffers for Data.
    commands = ufs_source / "RootCommands.h"
    commands_source = commands.read_text()
    command_changes = {
        "static bool gZeroCopy = true;":
            "enum class UfsBufferMode { AllowDirect, SlotOnly };\n"
            "static bool gZeroCopy = true;",
        "static bool hostClearUcd (const UfsSlot &slot)\n{\n  if (gHost.poisoned) return false;\n"
        "  // Check before touching the command/response area, not just before ringing.\n"
        "  if (read32 (gHost.hc, 0x58) & slot.bit) {":
            "static bool hostSlotWritable (const UfsSlot &slot)\n{\n  if (gHost.poisoned) return false;\n"
            "  // An ambiguous completion can clear the doorbell while the slot is still DMA-owned.\n"
            "  if ((__atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) & slot.bit) ||\n"
            "      (read32 (gHost.hc, 0x58) & slot.bit)) {",
        "  uint32_t *words = reinterpret_cast<uint32_t *> (slot.ucd);\n"
        "  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {":
            "  return true;\n}\n\n"
            "static bool hostClearUcd (const UfsSlot &slot)\n{\n"
            "  if (!hostSlotWritable (slot)) return false;\n"
            "  uint32_t *words = reinterpret_cast<uint32_t *> (slot.ucd);\n"
            "  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {",
        "static IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst)":
            "static IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst,\n"
            "                             UfsBufferMode mode = UfsBufferMode::AllowDirect)",
        "  const unsigned prds = blocks <= kXferMax / 4096 ? hostBuildPrds (dst, uint64_t (blocks) * 4096, prd) : 0;":
            "  const unsigned prds = mode == UfsBufferMode::AllowDirect && blocks <= kXferMax / 4096\n"
            "      ? hostBuildPrds (dst, uint64_t (blocks) * 4096, prd) : 0;",
        "    const uint32_t step = blocks > kXferMax / 4096 ? kXferMax / 4096 : kDataMax / 4096;":
            "    const uint32_t step = mode == UfsBufferMode::AllowDirect && blocks > kXferMax / 4096\n"
            "        ? kXferMax / 4096 : kDataMax / 4096;",
        "      IOReturn status = hostRead4k (lun, lba + done, chunk, static_cast<uint8_t *> (dst) + uint64_t (done) * 4096);":
            "      IOReturn status = hostRead4k (lun, lba + done, chunk,\n"
            "                                   static_cast<uint8_t *> (dst) + uint64_t (done) * 4096, mode);",
        "static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false)":
            "static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false,\n"
            "                              UfsBufferMode mode = UfsBufferMode::AllowDirect)",
        "  const unsigned prds = hostBuildPrds (src, uint64_t (blocks) * 4096, prd);":
            "  const unsigned prds = mode == UfsBufferMode::AllowDirect\n"
            "      ? hostBuildPrds (src, uint64_t (blocks) * 4096, prd) : 0;",
        "      IOReturn status = hostWrite4k (lun, lba + done, chunk, static_cast<const uint8_t *> (src) + uint64_t (done) * 4096, fua);":
            "      IOReturn status = hostWrite4k (lun, lba + done, chunk,\n"
            "                                    static_cast<const uint8_t *> (src) + uint64_t (done) * 4096, fua, mode);",
        "  if (!prds) memcpy (slot.data, src, blocks * 4096U);":
            "  if (!prds) {\n"
            "    if (!hostSlotWritable (slot)) {\n"
            "      hostSlotGive (slot, pooled);\n"
            "      return kIOReturnNotReady;\n"
            "    }\n"
            "    memcpy (slot.data, src, blocks * 4096U);\n"
            "  }",
    }
    if "static IOReturn hostRpmbScsi (" in commands_source:
        command_changes["  if (direction == 1 && bytes) memcpy (slot.data, buf, bytes);"] = (
            "  if (direction == 1 && bytes) {\n"
            "    if (!hostSlotWritable (slot)) {\n"
            "      if (scsiStatus) *scsiStatus = 0;\n"
            "      hostSlotGive (slot, pooled);\n"
            "      return kIOReturnNotReady;\n"
            "    }\n"
            "    memcpy (slot.data, buf, bytes);\n"
            "  }"
        )
    for old, new in command_changes.items():
        if commands_source.count(old) != 1:
            raise SystemExit(f"Review the changed UFS RootCommands at {old}")
        commands_source = commands_source.replace(old, new)
    commands.write_text(commands_source)
    driver = ufs_source / "NativeUfs.cpp"
    driver_source = driver.read_text()
    dpu = driver_source.index("static void dpuEnable (")
    table_start = driver_source.index("  (void) smmu;", dpu)
    table_end = driver_source.index("  dpuClean (l1, bytes);", table_start)
    driver_source = (driver_source[:table_start] + (device / "package/PadDpuTables.inc").read_text()
                     + driver_source[table_end:])
    map_start = driver_source.index("// Points slot (0 .. kDpuSlots-1)")
    map_end = driver_source.index('extern "C" int native_ufs_part_find (', map_start)
    driver_source = driver_source[:map_start] + '#include "PadDpuMap.inc"\n\n' + driver_source[map_end:]
    shutil.copyfile(device / "package/PadA750Dcvs.inc", ufs_source / "PadA750Dcvs.inc")
    shutil.copyfile(device / "package/PadA750JobPhases.inc", ufs_source / "PadA750JobPhases.inc")
    shutil.copyfile(device / "package/PadA750BlockCycles.inc", ufs_source / "PadA750BlockCycles.inc")
    shutil.copyfile(device / "package/PadUfsSmmu.h", ufs_source / "PadUfsSmmu.h")
    shutil.copyfile(device / "package/PadGunyahWatchdog.h", ufs_source / "PadGunyahWatchdog.h")
    shutil.copyfile(device / "sources/UniXNU-sheng/package/QcomRpmh.h", ufs_source / "QcomRpmh.h")
    shutil.copyfile(device / "sources/UniXNU-sheng/package/GpuPowerBoard.h", ufs_source / "GpuPowerBoard.h")
    changes = {
        "    if (hostRead4k (0, gStoreRegionFirst + rel, chunk, dst) != kIOReturnSuccess) { ok = 0; break; }":
            "    if (hostRead4k (0, gStoreRegionFirst + rel, chunk, dst, UfsBufferMode::SlotOnly) != kIOReturnSuccess) {\n"
            "      ok = 0;\n"
            "      break;\n"
            "    }",
        "    if (hostWrite4k (0, gStoreRegionFirst + rel, chunk, src, fua) != kIOReturnSuccess) { ok = 0; break; }":
            "    if (hostWrite4k (0, gStoreRegionFirst + rel, chunk, src, fua, UfsBufferMode::SlotOnly) != kIOReturnSuccess) {\n"
            "      ok = 0;\n"
            "      break;\n"
            "    }",
        "static uintptr_t gDpuCb;": "static uintptr_t gDpuCb;\n"
            "static uint64_t gPadDpuTablePhysical, gPadDpuPhysicalLimit;",
        "  write32 (cb, 0x618, 0); write32 (cb, 0x7f0, 0);   // TLBIALL, TLBSYNC":
            "  // Ignored register values use nonzero operands to avoid Qualcomm trapped WZR stores.\n"
            "  write32 (cb, 0x618, UINT32_MAX); write32 (cb, 0x7f0, UINT32_MAX);   // TLBIALL, TLBSYNC",
        "write32 (cb, 0x10, 5U | (7U << 15));": "write32 (cb, 0x10, outputSize | (7U << 15));",
        "  if (!dpuTlbFlush (cb)) {undo (0xdead0004U); return;}":
            "  if (!dpuTlbFlush (cb)) {\n"
            "    // Translation is still off and the splash still uses its physical address.\n"
            "    // Keep the tables pinned and leave the outstanding command alone.\n"
            "    native_ufs_dpu_state = 0xdead0004U;\n"
            "    return;\n"
            "  }",
        "  gDpuTables = l1; gDpuCb = cb;":
            "  gDpuCb = cb;\n"
            "  gPadDpuTablePhysical = pa;\n"
            "  gPadDpuPhysicalLimit = physicalLimit;\n"
            "  __atomic_store_n(&gDpuTables, l1, __ATOMIC_RELEASE);",
        "  native_ufs_dpu_state = 0x80000000U | bank;":
            "  __atomic_store_n(&native_ufs_dpu_state, 0x80000000U | bank, __ATOMIC_RELEASE);",
        'PE_parse_boot_argn ("dpu-scanout", &scanout, sizeof (scanout));':
            'PE_get_default("opd2404-dpu-scanout", &scanout, sizeof(scanout));',
        '#include "SmmuTakeover.h"': '#include "SmmuTakeover.h"\n#include "PadUfsSmmu.h"\n'
            'extern "C" void native_ufs_pad_start_runtime(void);',
        "  UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });":
            "  const auto readSmmu = [smmu](unsigned offset) { return read32 (smmu, offset); };\n"
            "  UfsSmmuPlan plan;\n"
            "  const bool inherited = padInheritUfsSmmu (stream, dma, bytes, readSmmu, plan);\n"
            "  if (!inherited) plan = planUfsSmmu (stream, dma, bytes, readSmmu);",
        "  const char *failure = configureUfsSmmu (plan, stream,":
            "  const char *failure = inherited ? nullptr : configureUfsSmmu (plan, stream,",
        "      hostEnableInterrupt ();":
            "      unsigned polling = 0;\n"
            '      PE_parse_boot_argn ("opd2404-ufs-poll", &polling, sizeof (polling));\n'
            "      if (!polling) hostEnableInterrupt ();",
        "  if (step == UfsWaitStep::Pause) {\n    IODelay (2);":
            "  if (step == UfsWaitStep::Pause) {\n"
            "    if (gHost.ready && canBlock && !hostInterruptMode ()) {\n"
            "      // XNU can turn IODelay into a timer wait. Use a short preemptible\n"
            "      // pause between polls to avoid contending on the timer wait queue.\n"
            "      uint64_t pauseDeadline;\n"
            "      clock_interval_to_deadline (2, kMicrosecondScale, &pauseDeadline);\n"
            "      while (mach_absolute_time () < pauseDeadline) __asm__ volatile (\"yield\");\n"
            "    } else {\n"
            "      IODelay (2);\n"
            "    }",
        "  gRootDiagnostic.cba2r = read32 (smmu, 0x1800 + 4 * bank);":
            "  gRootDiagnostic.cba2r = read32 (smmu, 0x1800 + 4 * bank);\n"
            "  if (inherited && (smr != plan.smr || s2cr != plan.s2cr ||\n"
            "      !padUfsIdentityContext (cbar, gRootDiagnostic.cba2r, sctlr)))\n"
            '    failure = "firmware UFS stream changed during handoff";',
        "  uint64_t absolute = 0;": "  bool dataPartition = false;\n  IOReturn dataIo (IOMemoryDescriptor *, UInt64, UInt64, IOStorageCompletion *);\n  uint64_t absolute = 0;",
        "  bool configure (const char *name, uint64_t absoluteOffset, uint64_t size);":
            "  bool configure (const char *name, uint64_t absoluteOffset, uint64_t size, bool data = false);\n"
            "  bool isDataPartition () const { return dataPartition; }",
        "*value = 512; return kIOReturnSuccess;": "*value = dataPartition ? 4096 : 512; return kIOReturnSuccess;",
        "*value = bytes / 512 - 1;": "*value = bytes / (dataPartition ? 4096 : 512) - 1;",
        'const_cast<char *> ("UFS LUN 0 userdata window, read-only")':
            'const_cast<char *> (dataPartition ? "UFS LUN 0 unixnu-data partition" : "UFS read-only image")',
        "reportWriteProtection (bool *value) override { *value = true;": "reportWriteProtection (bool *value) override { *value = !dataPartition;",
        "doSynchronizeCache () override { return online ? kIOReturnSuccess : kIOReturnNotReady; }":
            "doSynchronizeCache () override { return !online ? kIOReturnNotReady : dataPartition ? hostSyncCache () : kIOReturnSuccess; }",
        "bool NativeUfsBlock::configure (const char *name, uint64_t absoluteOffset, uint64_t size)":
            "bool NativeUfsBlock::configure (const char *name, uint64_t absoluteOffset, uint64_t size, bool data)",
        "  strlcpy (label, name, sizeof (label));": "  dataPartition = data;\n  strlcpy (label, name, sizeof (label));",
        "  return configureVerification ();": "  return dataPartition || configureVerification ();",
        "  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||":
            "  if (dataPartition) return dataIo (buffer, block, count, completion);\n  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||",
        "StoreGeometry gStoreGeometry;": "StoreGeometry gStoreGeometry;\nuint64_t gPadDataFirst, gPadDataLast, gPadBootFirst, gPadBootLast;",
        "  gRootObjects = layout->objects;":
            "  gPadDataFirst = layout->dataFirst;\n  gPadDataLast = layout->dataLast;\n"
            "  gPadBootFirst = layout->bootFirst;\n  gPadBootLast = layout->bootLast;\n"
            "  native_ufs_pad_start_runtime();\n"
            "  gRootObjects = layout->objects;",
    }
    for old, new in changes.items():
        if driver_source.count(old) != 1:
            raise SystemExit(f"Review the changed UFS block adapter at {old}")
        driver_source = driver_source.replace(old, new)
    additions = [device / "package" / name for name in
                 ("DirectUfsData.inc", "PadA750ClockObserve.inc", "PadA750SmmuObserve.inc",
                  "PadA750GmuClocks.inc", "PadA750GmuDma.inc", "PadA750GmuFirmware.inc",
                  "PadA750GpuDma.inc", "PadA750Scm.inc", "PadA750Cp.inc", "PadA750Zap.inc", "PadA750Bo.inc",
                  "PadA750ClientVm.inc", "PadA750Graphics.inc",
                  "PadA750HfiStartup.inc",
                  "PadA750RpmhObserve.inc", "PadUfsBootTrace.inc")]
    if os.environ.get("UNIXNU_PAD_ISC_STORAGE") == "1":
        sys.path.insert(0, str(device / "scripts"))
        from pad_isc_storage import compose_provider
        driver_source = compose_provider(device, ufs_source, driver_source)
        additions.append(device / "package/PadIscStorage.inc")
    driver.write_text("\n".join([driver_source, *(path.read_text() for path in additions)]))
for link, target in ((view / "package", device / "package"),
                     (view / "drivers/ShengUfs", ufs_source)):
    if link.is_symlink() and link.resolve() == target.resolve():
        continue
    if link.exists() or link.is_symlink():
        raise SystemExit(f"Unexpected storage source view: {link}")
    link.symlink_to(target, target_is_directory=True)

path = tree / "scripts/build-sheng-source-storage.py"
source = path.read_text()
if direct_ufs:
    old = "    flags = ['-DNATIVE_UFS_SOURCE_API=1',"
    wifi_inputs = tree / "build/opd2404-wifi-inputs"
    subprocess.run([sys.executable, device / "scripts/prepare_pad_wifi_inputs.py", "--output", wifi_inputs], check=True)

    if source.count(old) != 1:
        raise SystemExit("Review the changed source storage compiler flags")
    flags = ["-DXNU_PAD_DIRECT_UFS=1", "-I", str(geni_spi), "-I", str(device / "package"), "-I", str(device / "sources/ShengNovatekTouch"), "-I", str(wifi_inputs)]
    wifi_stack = os.environ.get("UNIXNU_PAD_WIFI_STACK") == "1"
    if os.environ.get("UNIXNU_PAD_ISC_STORAGE") == "1":
        flags.append("-DXNU_PAD_ISC_STORAGE=1")
    if os.environ.get("UNIXNU_PAD_BLUETOOTH") == "1":
        flags.append("-DXNU_PAD_BLUETOOTH=1")
    if wifi_stack:
        sys.path.insert(0, str(device / "scripts"))
        from compose_pad_wifi import compose
        wifi_package = device / "sources/UniXNU-sheng/package"
        wifi_module = device / "sources/UniXNU-sheng/drivers/Ath12kWifi"
        compose(device, wifi_inputs)
        flags += ["-DXNU_PAD_WIFI_STACK=1", "-I", str(wifi_package), "-I", str(wifi_module / "include")]
    if os.environ.get("UNIXNU_PAD_A750_GMU_DMA") == "1":
        upstream = device / "sources/UniXNU"
        flags += ["-DXNU_PAD_A750_GMU_DMA=1", "-I", str(upstream / "kits/ArmSmmu4K")]
    if os.environ.get("UNIXNU_PAD_A750_GMU_FIRMWARE") == "1":
        flags += ["-DXNU_PAD_A750_GMU_FIRMWARE=1", "-I", str(tree / "build/opd2404-a750-dma"),
                  "-I", str(os.environ.get("UNIXNU_PAD_ADRENO_SOURCE", upstream / "drivers/Adreno740")), "-I", str(upstream / "kits/AdrenoFirmware"),
                  "-I", str(upstream / "kits/AdrenoPM4"),
                  "-I", str(device / "sources/UniXNU-sm8550-common/kits/Sm8550Platform")]
    if os.environ.get("UNIXNU_PAD_A750_CLIENT_VM") == "1":
        flags.append("-DXNU_PAD_A750_CLIENT_VM=1")
    if os.environ.get("UNIXNU_PAD_A750_GRAPHICS") == "1":
        flags.append("-DXNU_PAD_A750_GRAPHICS=1")
    if os.environ.get("UNIXNU_PAD_A750_CP_TIMESTAMPS") == "1":
        flags.append("-DXNU_PAD_A750_CP_TIMESTAMPS=1")
    if os.environ.get("UNIXNU_PAD_SCOPED_IMPORTS") == "1":
        flags.append("-DXNU_PAD_A750_SCOPED_IMPORTS=1")
    if os.environ.get("UNIXNU_PAD_A750_BATCH_RETIRE") == "1":
        flags.append("-DXNU_PAD_A750_BATCH_RETIRE=1")
    source = source.replace(old, "    flags = " + repr(flags) + " + ['-DNATIVE_UFS_SOURCE_API=1',")
remove = '''    boot_log_defaults = out / 'BootLogDefaults.c'
    boot_log_defaults.write_text(weak_defaults(device_source('BootLog.c')))
'''
entry = '''               device_source('SourceRootBinding.cpp'), device_source('BootLog.c'), boot_log_defaults, device_source('BootReset.c'),'''
if source.count(remove) != 1 or source.count(entry) != 1:
    raise SystemExit("Review the changed upstream storage composition")
source = source.replace(remove, "").replace(entry, "               device_source('SourceRootBinding.cpp'),")
start = source.index("    if int(os.environ['UNIXNU_IOS_VERSION'].split('.')[0]) >= 27:\n")
end = source.index("    latency = ", start)
# These are sheng's optional log/process/radio/reset composition. Their
# peripherals, persistent log ranges and reset ownership are not selected here.
# The public storage base, UFS, RAM block, verified policies and crypto adapter
# retain the upstream recipe and target ABI checks.
source = source[:start] + source[end:]
if direct_ufs:
    protocol = (device / "sources/ShengNovatekTouch/NvtProtocol.c").read_text()
    # The NT36532 vendor clears one RESET_COMPLETE byte before enabling the
    # controller CRC. The seven-byte clear belongs to the reference variant.
    clear = "uint8_t clear[7]={0};int r;"
    if protocol.count(clear) != 1:
        raise SystemExit("Review the changed Novatek firmware reset sequence")
    protocol_view = view / "NvtProtocol.c"
    protocol_view.write_text(protocol.replace(clear, "uint8_t clear[1]={0};int r;"))
    touch_sources = [device / "package/PadTouchTransport.cpp", device / "package/PadQupSerialVote.cpp",
                     device / "package/PadPlatformLock.cpp",
                     geni_spi / "GeniSpi.c", protocol_view]
    if os.environ.get("UNIXNU_PAD_IRIS33") == "1":
        sys.path.insert(0, str(device / "scripts"))
        from stage_pad_iris_firmware import board_header, stage
        iris_dir = tree / "build/opd2404-iris33"
        fw = stage(iris_dir, device / "out/power-caihong/oneplus/vpu33_4v.mbn")
        (iris_dir / "PadIrisInputs.h").write_text(board_header(fw))
        shared = device / "sources/UniXNU-sheng/package"
        iris = shared.parent / "drivers/QcomIris"
        flags = ["-DXNU_PAD_IRIS33=1", "-I", str(shared), "-I", str(iris_dir),
                 "-I", str(device / "package/iris33"), "-idirafter", str(iris / "shim"),
                 "-I", str(device / "sources/UniXNU/kits/ArmSmmu4K")]
        source = source.replace("    flags = [", "    flags = " + repr(flags) + " + [", 1)
        source = source.replace("source.name in bsd_sources", "(source.name in bsd_sources or source.name == 'PadIrisFirmware.c')")
        touch_sources.extend([device / "package/PadIrisFirmware.c",
                              device / "package/iris33/Sm8550AppsSmmu.c",
                              device / "package/iris33/PadIrisClock.c",
                              shared / "QcomMdt.c"])
        if os.environ.get("UNIXNU_PAD_A750_GMU_DMA") != "1":
            kit = device / "sources/UniXNU/kits/ArmSmmu4K"
            touch_sources.extend(kit / filename for filename in
                                 ("ArmSmmu4K.c", "ArmSmmu4KContext.c", "ArmSmmu4KMmio.c", "ArmSmmu4KProgram.c"))
    if wifi_stack:
        touch_sources.extend([device / "package/PadWifiRuntime.cpp", wifi_inputs / "WifiFirmware.c",
                              wifi_inputs / "WifiNet.cpp"])
        archive = "    archive = out / 'libShengSourceStorage.a'"
        if source.count(archive) != 1:
            raise SystemExit("Review the upstream storage archive composition")
        result = subprocess.check_output([sys.executable, device / "scripts/build_pad_ath12k.py"], text=True)
        radio_objects = [line.removeprefix("OBJ ") for line in result.splitlines() if line.startswith("OBJ ")]
        if not radio_objects or not all(Path(obj).is_file() for obj in radio_objects):
            raise SystemExit("The ath12k build returned an incomplete object list")
        source = source.replace(archive, "    objects.extend(Path(p) for p in " + repr(radio_objects) + ")\n" + archive)
    source = source.replace("    latency = ", "    sources.extend(Path(p) for p in " +
                            repr([str(p) for p in touch_sources]) + ")\n    latency = ", 1)
module = types.ModuleType("pad_source_storage_builder")
module.__file__ = str(path)
exec(compile(source, str(path), "exec"), module.__dict__)
sys.argv = [str(path), "--tree", str(tree), "--device", str(view),
            "--policy-dir", str(tree / "build/verified-root-26C5035r")]
module.main()
