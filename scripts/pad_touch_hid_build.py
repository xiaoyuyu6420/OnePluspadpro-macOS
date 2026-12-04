"""Bind the board digitizer, panel pointer and detachable keyboard to the macOS HID family ABI."""
import json


def build_touch_hid(device, tree, reference, namespace, root_image, pointers):
    fixture = json.loads(reference.with_name("hid-device-26C5035r.json").read_text())
    table = int(fixture["vtable"], 16)
    if "com.apple.iokit.IOHIDFamily" not in root_image.entries:
        raise SystemExit("The selected macOS kernelcache does not contain IOHIDFamily")
    slots = [(int(target, 16), int(diversity, 16)) for target, diversity in fixture["slots"]]
    for i, (target, diversity) in enumerate(slots):
        if pointers.get(table + i * 8) != (target, 1, 0, diversity, 1):
            raise SystemExit(f"IOHIDDevice ABI differs at slot {i}")
    out = tree / "build/opd2404-touch-hid"
    out.mkdir(parents=True, exist_ok=True)
    source = (device / "sources/ShengHidInput/NativeHidInput.cpp").read_text()
    changes = {
        "&& !__has_feature(ptrauth_calls)": "",  # ordinary digitizer reports on macOS
        "xs[i],30480":"xs[i],30000", "ys[i],20320":"ys[i],21200",
        # On macOS a DriverKit client may open IOHIDInterface without a kernel IOHIDEventDriver child.
        "        if(!self->hasEventDriverCached())return;\n        uint32_t before=native_touch_seq;":
            "        uint32_t before=native_touch_seq;",
        "Offline touch digitizer": "OPD2404 NT36532",
        'setProperty("OfflineInputProbe",true);':'',
    }
    for before, after in changes.items():
        if source.count(before) != 1:
            raise SystemExit(f"Review the updated HID component at {before}")
        source = source.replace(before, after)
    src = out / "NativeHidInput.cpp"
    src.write_text("\n".join((source, (device / "package/PadTouchPointer.inc").read_text(),
                              (device / "package/PadPanelPen.inc").read_text(),
                              (device / "package/PadPogoHid.inc").read_text())))
    hid = (tree / "refer/IOHIDFamily").resolve()
    headers = out / "include/IOKit"
    headers.mkdir(parents=True, exist_ok=True)
    for name, path in (("hid", hid / "IOHIDFamily"), ("hidsystem", hid / "IOHIDSystem/IOKit/hidsystem")):
        link = headers / name
        if not link.exists():
            link.symlink_to(path, target_is_directory=True)
    sdk_headers = device / ".cache/pad-metal-linux/sdk-extract/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk/System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
    if not (sdk_headers / "HIDDriverKit/IOHIDDevice.h").is_file():
        raise SystemExit("The generated IOHIDDevice interface is missing from the local Apple SDK")
    namespace["compile_cpp"](src, out / "NativeHidInput.o",
        ("-DNATIVE_HID_SOURCE_API=1", "-I", str(device / "package"), "-I", str(headers.parent), "-idirafter", str(sdk_headers)))
    ns = namespace.copy()
    ns.update(SRC=out, OUT=out, hid_abi=fixture, hid_slots=slots,
              hid_pure={i for i, (target, _) in enumerate(slots) if target == int(fixture["pure_target"], 16)})
    upstream = reference.read_text()
    start = upstream.index("hid_bindings = ")
    end = upstream.index("# The keyboard probe registers", start)
    recipe = upstream[start:end]
    objects = "(SRC / 'NativeHidInput.o', KEYBOARD_DIR / 'KeyboardCover.o')"
    if recipe.count(objects) != 1:
        raise SystemExit("Review the selected IOHIDDevice binding recipe")
    exec(compile(recipe.replace(objects, "(SRC / 'NativeHidInput.o',)"), str(reference), "exec"), ns)
    board = out / "PadTouchHid.o"
    namespace["compile_cpp"](device / "package/PadTouchHid.cpp", board)
    return [board, ns["hid_late"], out / "hid-bindings.o", out / "hid-addresses.o"]
