#!/usr/bin/env python3
"""Generate reviewed AppleUSBHostController + AppleUSBHostPort ABI fixture for macOS 27.3 (26C5035r)."""
import hashlib
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "sources/UniXNU/kits/XnuPrelink"))
from kc_image import Image

KC = ROOT / "out/build/ipsw/26C5035r/kernelcache.decompressed"
OUT = ROOT / "scripts/usb-uvc-26C5035r.json"
PURE_VIRTUAL = 0xFFFFFE000C494F84


def discriminator(name: str) -> int:
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
    key = bytes([0xB5, 0xD4, 0xC9, 0xEB, 0x79, 0x10, 0x4A, 0x79, 0x6F, 0xEC, 0x8B, 0x1B, 0x42, 0x87, 0x81, 0xD4])
    k0, k1 = struct.unpack("<2Q", key)
    v = [0x736F6D6570736575 ^ k0, 0x646F72616E646F6D ^ k1, 0x6C7967656E657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from("<Q", data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xFF; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xFFFF + 1


def find_name(cls: str, slot: int, mangled_params: str, want_div: int, is_const: bool = False) -> str:
    q = "K" if is_const else ""
    for n in range(4000000):
        name = f"uvc{slot}_{n}"
        sym = f"_ZN{q}{len(cls)}{cls}{len(name)}{name}E{mangled_params}"
        if discriminator(sym) == want_div:
            return name
    raise RuntimeError(f"No matching name for {cls} slot {slot} div {want_div:#x}")


def main():
    raw = KC.read_bytes()
    img = Image(raw)
    fix = img.fixups()

    # Collect symbols from both IOUSBHostFamily and AppleUSBCommon (AppleUSBRequest lives in AppleUSBCommon)
    va, off = img.entries["com.apple.iokit.IOUSBHostFamily"]
    kext = Image(raw, off)
    by_addr = {}
    by_name = {}
    for kname in ("com.apple.iokit.IOUSBHostFamily", "com.apple.driver.usb.AppleUSBCommon"):
        if kname not in img.entries:
            continue
        _, koff = img.entries[kname]
        for a, ns in Image(raw, koff).symbols().items():
            names = ns if isinstance(ns, list) else [ns]
            by_addr.setdefault(a, []).extend(names)
            for n in names:
                by_name[n] = a

    # Determine base_slots (IOService slots) from AppleUSBHostController vtable
    # In 26C5035r macOS 27.3, IOService has 272 slots (0..271); class-specific virtuals start at 272!
    BASE = 272

    def build_class(cls, vt_sym, inst_size, sigs, macros, extra_bindings):
        vt = by_name[vt_sym] + 16
        slots = []
        i = 0
        while (vt + 8 * i) in fix and fix[vt + 8 * i][1] == 1:
            t, _, _, d = fix[vt + 8 * i][:4]
            slots.append([hex(t), hex(d)])
            i += 1
        pure = [idx for idx, (t, _) in enumerate(slots) if int(t, 16) == PURE_VIRTUAL]
        # Verify IOService overrides below BASE
        iosvc_overrides = []
        for idx in range(BASE):
            t = int(slots[idx][0], 16)
            if t in by_addr:
                iosvc_overrides.append((idx, by_addr[t][0]))
        methods = {}
        for idx in range(BASE, len(slots)):
            want = int(slots[idx][1], 16)
            ret, params, mangled, is_const = sigs.get(idx, ("void", "", "v", False))
            name = find_name(cls, idx, mangled, want, is_const)
            methods[str(idx)] = {
                "name": name,
                "returns": ret,
                "parameters": params,
                "const": is_const,
            }
        bindings = {
            f"__ZN{len(cls)}{cls}C2EPK11OSMetaClass": hex(by_name[f"__ZN{len(cls)}{cls}C2EPK11OSMetaClass"]),
            f"__ZN{len(cls)}{cls}D2Ev": hex(by_name[f"__ZN{len(cls)}{cls}D2Ev"]),
            f"__ZN{len(cls)}{cls}10gMetaClassE": hex(by_name[f"__ZN{len(cls)}{cls}10gMetaClassE"]),
            f"__{vt_sym.lstrip('_')}": hex(by_name[vt_sym]),
        }
        for sym in extra_bindings:
            bindings[sym] = hex(by_name[sym])
        return {
            "class": cls,
            "vtable": hex(vt),
            "base_slots": BASE,
            "instance_size": hex(inst_size),
            "pure_slots": pure,
            "ioservice_overrides": iosvc_overrides,
            "slots": slots,
            "methods": methods,
            "macros": {str(k): v for k, v in macros.items()},
            "bindings": bindings,
        }

    # AppleUSBHostController signatures for slots we override or call
    hc_sigs = {
        297: ("IOService *", "uint32_t, uint32_t, uint32_t", "jjj", False),                   # createDevice
        298: ("IOReturn", "IOService *", "P9IOService", False),                               # destroyDevice
        299: ("IOService *", "uint32_t, uint16_t, uint32_t", "jtj", False),                   # createIOUSBHostDevice
        322: ("IOReturn", "void *, void **", "PvPS0_", False),                                # createPipeGated
        323: ("IOReturn", "void *", "Pv", False),                                             # ioGated
        324: ("IOReturn", "void *, IOReturn, IOService *", "PviP9IOService", False),          # abortPipeGated
        325: ("IOReturn", "void *", "Pv", False),                                             # clearPipeStallGated
        326: ("IOReturn", "void *", "Pv", False),                                             # suspendPipesGated
        327: ("IOReturn", "void *", "Pv", False),                                             # resumePipesGated
        328: ("IOReturn", "void *, void *", "PvS0_", False),                                  # adjustPipeGated
        329: ("IOReturn", "void *", "Pv", False),                                             # closePipeGated
        330: ("IOReturn", "void *", "Pv", False),                                             # enableStreamsGated
        331: ("IOReturn", "void *", "Pv", False),                                             # disableStreamsGated
        332: ("IOReturn", "void *, void *, uint32_t, void **", "PvS0_jPS0_", False),          # createStreamGated
        333: ("IOReturn", "void *, IOReturn", "Pvi", False),                                  # abortStreamGated
        334: ("IOReturn", "void *", "Pv", False),                                             # closeStreamGated
        336: ("void *", "uint32_t, uint32_t", "jj", False),                                   # getDMACommand
        360: ("IOReturn", "", "v", False),                                                    # createPorts
        361: ("bool", "void *", "Pv", False),                                                 # filterOccurred
        362: ("void", "void *, int", "Pvi", False),                                           # interruptOccurred
        381: ("uint64_t", "", "v", False),                                                    # getRawMicroFrameCount
        382: ("uint64_t", "uint64_t, uint64_t", "yy", True),                                  # makeMicroframeNumber const
        383: ("IOReturn", "uint64_t &", "Ry", False),                                         # generateRawReferenceMicroframe
    }
    hc_macros = {
        297: "HC_CREATE_DEVICE",
        298: "HC_DESTROY_DEVICE",
        299: "HC_CREATE_IOUSB_DEVICE",
        322: "HC_CREATE_PIPE_GATED",
        323: "HC_IO_GATED",
        324: "HC_ABORT_PIPE_GATED",
        325: "HC_CLEAR_PIPE_STALL_GATED",
        326: "HC_SUSPEND_PIPES_GATED",
        327: "HC_RESUME_PIPES_GATED",
        328: "HC_ADJUST_PIPE_GATED",
        329: "HC_CLOSE_PIPE_GATED",
        330: "HC_ENABLE_STREAMS_GATED",
        331: "HC_DISABLE_STREAMS_GATED",
        332: "HC_CREATE_STREAM_GATED",
        333: "HC_ABORT_STREAM_GATED",
        334: "HC_CLOSE_STREAM_GATED",
        336: "HC_GET_DMA_COMMAND",
        360: "HC_CREATE_PORTS",
        361: "HC_FILTER_OCCURRED",
        362: "HC_INTERRUPT_OCCURRED",
        381: "HC_GET_RAW_MICROFRAME",
        382: "HC_MAKE_MICROFRAME",
        383: "HC_GEN_REF_MICROFRAME",
    }

    port_sigs = {
        277: ("IOReturn", "uint32_t", "j", False),          # signalInterrupt
        279: ("uint32_t", "", "v", False),                  # getPortType
        305: ("IOReturn", "", "v", False),                  # powerOff
        306: ("IOReturn", "", "v", False),                  # powerOn
        307: ("IOReturn", "", "v", False),                  # suspend
        308: ("IOReturn", "", "v", False),                  # resume
        309: ("IOService *", "uint32_t", "j", False),       # resetAndCreateDevice
        315: ("IOService *", "uint32_t", "j", False),       # createDevice
        337: ("IOReturn", "uint32_t &", "Rj", False),       # getPortStatusGated
        338: ("uint32_t", "", "v", False),                  # getPortSpeed
    }
    port_macros = {
        277: "PORT_SIGNAL_INTERRUPT",
        279: "PORT_GET_PORT_TYPE",
        305: "PORT_POWER_OFF",
        306: "PORT_POWER_ON",
        307: "PORT_SUSPEND",
        308: "PORT_RESUME",
        309: "PORT_RESET_AND_CREATE_DEVICE",
        315: "PORT_CREATE_DEVICE",
        337: "PORT_GET_STATUS_GATED",
        338: "PORT_GET_SPEED",
    }

    # Direct non-virtual helper symbols we call from PadVirtualUvc.cpp (verified from AppleUSBIORequest)
    helper_syms = [
        "__ZNK17AppleUSBIORequest7getPipeEv",
        "__ZNK17AppleUSBIORequest9getDeviceEv",
        "__ZN17AppleUSBIORequest8completeEv",
        "__ZNK17AppleUSBIORequest9getBufferEv",
        "__ZNK17AppleUSBIORequest11getIOLengthEv",
        "__ZNK17AppleUSBIORequest10getRequestEv",
        "__ZN17AppleUSBIORequest9setStatusEi",
        "__ZN17AppleUSBIORequest19setBytesTransferredEj",
        "__ZN17AppleUSBIORequest12setTimeStampEy",
        "__ZNK15IOUSBHostDevice10getAddressEv",
        "__ZN13IOUSBHostPipe24withDescriptorsAndOwnersEPKN11StandardUSB18EndpointDescriptorEPKNS0_23ConfigurationDescriptorEP22AppleUSBHostControllerP15IOUSBHostDeviceP18IOUSBHostInterfaceht",
        "__ZN13IOUSBHostPipe21getEndpointDescriptorENS_29tGetEndpointDescriptorOptionsE",
        "__ZN16AppleUSBHostPort4initEP12OSDictionary",
        "__ZN16AppleUSBHostPort5resetEjNS_37AppleUSBHostPortTerminateDeviceReasonE",
    ]

    hc = build_class("AppleUSBHostController", "__ZTV22AppleUSBHostController", 0x600, hc_sigs, hc_macros, [])
    port = build_class("AppleUSBHostPort", "__ZTV16AppleUSBHostPort", 0x3F8, port_sigs, port_macros, [])

    abi = {
        "kernelcache_sha256": hashlib.sha256(raw).hexdigest(),
        "collection_slide": hex(0x1F000000000),
        "controller": hc,
        "port": port,
        "helpers": {s: hex(by_name[s]) for s in helper_syms},
    }
    OUT.write_text(json.dumps(abi, indent=1) + "\n")
    print(f"Wrote {OUT}: HC slots={len(hc['slots'])} ({len(hc['pure_slots'])} pure), Port slots={len(port['slots'])} ({len(port['pure_slots'])} pure), helpers={len(helper_syms)}")


if __name__ == "__main__":
    main()
