#!/usr/bin/env python3
"""Build and PAC-verify the OPD2404 SM8650 DWC3 dual-role USB driver (AppleUSBXDCI + AppleUSBXHCI)."""
import hashlib
import json
from pathlib import Path
import subprocess


def build_pad_usb(device: Path, tree: Path, namespace: dict, root_image, pointers) -> list[Path]:
    """Generate 26C5035r XDCI/XHCI ABI headers, compile PadUsbDwc3 + PadUsbProbe, and PAC-verify every slot."""
    out = tree / "build/opd2404-usb"
    out.mkdir(parents=True, exist_ok=True)
    sheng_scripts = device / "sources/UniXNU-sheng/scripts"
    sheng_dwc3 = device / "sources/UniXNU-sheng/drivers/QcomDwc3"
    shared_pkg = device / "sources/UniXNU-sheng/package"

    xdci_abi = json.loads((sheng_scripts / "usb-xdci-26C5035r.json").read_text())
    xhci_abi = json.loads((sheng_scripts / "usb-xhci-26C5035r.json").read_text())
    for kext in ("com.apple.driver.AppleUSBXDCI", "com.apple.driver.usb.AppleUSBXHCI"):
        if kext not in root_image.entries:
            raise SystemExit(f"The selected macOS kernelcache does not contain {kext}")
    for label, abi in (("AppleUSBXDCI", xdci_abi), ("AppleUSBXHCI", xhci_abi)):
        vt = int(abi["vtable"], 16)
        for i, (target_s, div_s) in enumerate(abi["slots"]):
            if pointers.get(vt + i * 8) != (int(target_s, 16), 1, 0, int(div_s, 16), 1):
                raise SystemExit(f"{label} ABI differs at slot {i}")

    slide = namespace["slide"]
    pure_target = namespace["PURE_TARGET"]
    require = namespace["require"]
    discriminator = namespace["discriminator"]
    object_symbols = namespace["object_symbols"]
    object_vtable = namespace["object_vtable"]
    compile_cpp = namespace["compile_cpp"]
    sdk = namespace["sdk"]
    triple = namespace["TRIPLE"]

    # 1. Generate OriginalUsbXdciABI.h
    usb_slots = [(int(t, 16), int(d, 16)) for t, d in xdci_abi["slots"]]
    usb_methods = {int(k): v for k, v in xdci_abi["methods"].items()}
    usb_pure = {i for i, (t, _) in enumerate(usb_slots) if t == pure_target}
    usb_names = {int(k): v for k, v in xdci_abi["macros"].items()}
    usb_header = "// Generated from usb-xdci-26C5035r.json; opaque AppleUSBXDCI ABI only.\n#pragma once\n#include <IOKit/IOService.h>\n"
    for slot, macro in usb_names.items():
        usb_header += f'#define {macro} {usb_methods[slot]["name"]}\n'
    usb_header += f"""class AppleUSBXDCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXDCI)
 unsigned char originalPrivate[{xdci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool terminate(IOOptionBits options=0) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
"""
    for i in range(xdci_abi.get("base_slots", 168), len(usb_slots)):
        m = usb_methods[i]
        suffix = "=0" if i in usb_pure else ""
        usb_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]}){suffix};\n'
    usb_header += f'}};\nstatic_assert(sizeof(AppleUSBXDCI)=={xdci_abi["instance_size"]},"Original AppleUSBXDCI instance size");\n'
    (out / "OriginalUsbXdciABI.h").write_text(usb_header)

    # 2. Generate OriginalUsbXhciABI.h
    xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi["slots"]]
    xhci_methods = {int(k): v for k, v in xhci_abi["methods"].items()}
    xhci_names = {int(k): v for k, v in xhci_abi["macros"].items()}
    xhci_header = "// Generated from usb-xhci-26C5035r.json; opaque AppleUSBXHCI ABI only.\n#pragma once\n#include <IOKit/IOService.h>\n"
    for slot, macro in xhci_names.items():
        xhci_header += f'#define {macro} {xhci_methods[slot]["name"]}\n'
    xhci_header += f"""class AppleUSBXHCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXHCI)
 unsigned char originalPrivate[{xhci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool didTerminate(IOService *,IOOptionBits,bool *) override;
 void systemWillShutdown(IOOptionBits) override;
 void registerService(IOOptionBits options=0) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
 void close(IOService *,IOOptionBits options=0) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool terminate(IOOptionBits options=0) override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 bool attach(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
 void PMstop() override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
"""
    for i in range(xhci_abi.get("base_slots", 168), len(xhci_slots)):
        m = xhci_methods[i]
        xhci_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
    xhci_header += f'}};\nstatic_assert(sizeof(AppleUSBXHCI)=={xhci_abi["instance_size"]},"Original AppleUSBXHCI instance size");\n'
    (out / "OriginalUsbXhciABI.h").write_text(xhci_header)

    # 3. Compile PadUsbDwc3.cpp & PadUsbProbe.cpp
    usb_flags = ("-I", str(out), "-I", str(sheng_dwc3), "-I", str(shared_pkg), "-I", str(device / "package"))
    dwc3_obj = out / "PadUsbDwc3.o"
    probe_obj = out / "PadUsbProbe.o"
    compile_cpp(device / "package/PadUsbDwc3.cpp", dwc3_obj, usb_flags)
    compile_cpp(device / "package/PadUsbProbe.cpp", probe_obj, usb_flags)

    # 4. Strictly PAC-verify both QcomDwc3Xdci and QcomDwc3Xhci vtables against 26C5035r
    usb_raw = dwc3_obj.read_bytes()
    usb_found = object_symbols(usb_raw)

    usb_bindings = {n: int(v, 16) + slide for n, v in xdci_abi["bindings"].items()}
    usb_vt = "__ZTV12QcomDwc3Xdci"
    usb_entries = object_vtable(usb_raw, usb_found, usb_vt, len(usb_slots))
    require(all(usb_entries), f"{usb_vt}: at least {len(usb_slots)} AppleUSBXDCI entries")
    for i, (name, word) in enumerate(usb_entries):
        require(
            (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == usb_slots[i][1]),
            f"{usb_vt} slot {i} ({name}) signed with original diversity {usb_slots[i][1]:#x}",
        )
        if "12AppleUSBXDCI" in name:
            require(i not in usb_pure, f"{usb_vt} slot {i} ({name}) implements an abstract original slot")
            require(usb_bindings.setdefault(name, usb_slots[i][0] + slide) == usb_slots[i][0] + slide, f"{name}: single address")
        elif not name.startswith(("__ZN12QcomDwc3Xdci", "__ZNK12QcomDwc3Xdci")):
            require(i < xdci_abi.get("base_slots", 168), f"{usb_vt} slot {i} ({name}) inherited from IOService")
    usb_slot_by_div = {d: i for i, (_, d) in enumerate(usb_slots)}
    for name in sorted({n for n, _, k in usb_found if k == 1 and "12AppleUSBXDCI" in n} - set(usb_bindings)):
        slot = usb_slot_by_div.get(discriminator(name[1:]))
        require(slot is not None and slot not in usb_pure, f"{name}: original concrete AppleUSBXDCI slot")
        usb_bindings[name] = usb_slots[slot][0] + slide

    xhci_bindings = {n: int(v, 16) + slide for n, v in xhci_abi["bindings"].items()}
    xhci_vt = "__ZTV12QcomDwc3Xhci"
    xhci_entries = object_vtable(usb_raw, usb_found, xhci_vt, len(xhci_slots))
    require(all(xhci_entries), f"{xhci_vt}: at least {len(xhci_slots)} AppleUSBXHCI entries")
    for i, (name, word) in enumerate(xhci_entries):
        require(
            (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == xhci_slots[i][1]),
            f"{xhci_vt} slot {i} ({name}) signed with original diversity {xhci_slots[i][1]:#x}",
        )
        if "12AppleUSBXHCI" in name:
            require(xhci_bindings.setdefault(name, xhci_slots[i][0] + slide) == xhci_slots[i][0] + slide, f"{name}: single address")
        elif not name.startswith(("__ZN12QcomDwc3Xhci", "__ZNK12QcomDwc3Xhci")):
            require(i < xhci_abi.get("base_slots", 168), f"{xhci_vt} slot {i} ({name}) inherited from IOService")
    xhci_base = xhci_abi.get("base_slots", 168)
    kernel_text = range(*(int(x, 16) for x in xhci_abi["kernel_text"])) if "kernel_text" in xhci_abi else range(0xfffffe000b000000, 1 << 64)
    xhci_io = {i for i, (t, _) in enumerate(xhci_slots[:xhci_base]) if t not in kernel_text and i not in (0, 1, 7)}
    for i in sorted(xhci_io):
        require("12AppleUSBXHCI" in xhci_entries[i][0] or "QcomDwc3Xhci" in xhci_entries[i][0],
                f"{xhci_vt} slot {i} ({xhci_entries[i][0]}) reaches original override")
    xhci_slot_by_div = {d: i for i, (_, d) in enumerate(xhci_slots)}
    for name in sorted({n for n, _, k in usb_found if k == 1 and "12AppleUSBXHCI" in n} - set(xhci_bindings)):
        slot = xhci_slot_by_div.get(discriminator(name[1:]))
        require(slot is not None, f"{name}: original concrete AppleUSBXHCI slot")
        xhci_bindings[name] = xhci_slots[slot][0] + slide

    usb_bindings.update(xhci_bindings)
    usb_data = {"__ZN12AppleUSBXDCI10gMetaClassE", "__ZTV12AppleUSBXDCI", "__ZN12AppleUSBXHCI10gMetaClassE", "__ZTV12AppleUSBXHCI"}
    usb_text = ".text\n.p2align 2\n"
    usb_addrs = ""
    for name, va in sorted(usb_bindings.items()):
        if name in usb_data:
            usb_addrs += f".globl {name}\n.set {name}, {va:#x}\n"
        else:
            usb_addrs += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
            usb_text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
    (out / "usb-bindings.S").write_text(usb_text)
    (out / "usb-addresses.S").write_text(usb_addrs)
    for stem in ("usb-bindings", "usb-addresses"):
        subprocess.run(
            ["xcrun", "clang", "-target", triple, "-isysroot", str(sdk), "-c",
             str(out / (stem + ".S")), "-o", str(out / (stem + ".o"))],
            check=True,
        )

    # 5. Strip __mod_init_func so metaclasses register only after AppleUSBXDCI/XHCI kexts load
    dwc3_late = out / "PadUsbDwc3.late.o"
    subprocess.run(
        ["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
         "--globalize-symbol=__GLOBAL__sub_I_PadUsbDwc3.cpp",
         str(dwc3_obj), str(dwc3_late)],
        check=True,
    )
    print(f"OPD2404 USB DWC3: verified {len(usb_slots)} XDCI + {len(xhci_slots)} XHCI PAC slots", flush=True)
    return [dwc3_late, out / "usb-bindings.o", out / "usb-addresses.o", probe_obj]
