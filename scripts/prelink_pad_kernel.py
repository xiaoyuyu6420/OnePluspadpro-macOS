#!/usr/bin/env python3
"""Run the pinned prelinker with OPD2404 kernel ABI and crypto settings."""
import json
from pathlib import Path
import runpy
import sys
import types


tree = Path(__file__).resolve().parents[1]
kit = tree / "kits/XnuPrelink"
sys.path.insert(0, str(kit))
path = kit / "fileset_segmented.py"
source = path.read_text()
record = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json"
compile_args = json.loads(record.read_text().rstrip().removesuffix(","))["arguments"]
required = {"-mkernel", "-fptrauth-function-pointer-type-discrimination", "-fptrauth-block-descriptor-pointers"}
board_defines = {arg[2:] for arg in compile_args if arg.startswith("-D") and len(arg) > 2}
board_defines.update(value for flag, value in zip(compile_args, compile_args[1:]) if flag == "-D")
if (not required <= set(compile_args) or "XNU_BOARD_OPD2404=1" not in board_defines
        or not any(arg.startswith("--target=arm64e-apple-") for arg in compile_args)):
    raise SystemExit("The native OPD2404 kernel requires verified arm64e kernel compile options")
header_anchor = "        # corecrypto authenticates the relocated __text bytes in a fileset.\n"
kernel_subtype = '''        # LLVM's MachObjectWriter tags version-zero arm64e objects as user
        # ABI even under -mkernel. The recorded native build uses the kernel
        # discriminator options. Emit its member with the collection's kernel
        # ABI marker, without changing code, fixup schemas, or the original KC.
        subtype, = struct.unpack_from('<I', self.data, self.fileoff + 8)
        collection_subtype, = struct.unpack_from('<I', self.cache.data, 8)
        if collection_subtype != 0xc0000002 or subtype not in (0x80000002, collection_subtype):
            raise ValueError('Unexpected OPD2404 arm64e kernel ABI version')
        struct.pack_into('<I', self.data, self.fileoff + 8, collection_subtype)
        self.report['native_kernel_input_cpu_subtype'] = hex(subtype)
        self.report['native_kernel_member_cpu_subtype'] = hex(collection_subtype)
'''
guard = '''        # This board starts the retained original crypto provider. A native
        # source-provider HMAC exists only if that provider was actually linked.
        if not any(s['name'] == '__fips_hmacs' for s in self.native.sections):
            names = {name for values in self.native.symbols().values() for name in values}
            if any('fipspost' in name or 'corecrypto_kext_start' in name for name in names):
                raise ValueError('Native crypto code has no FIPS integrity field')
            if self.closure is not None and 'com.apple.kec.corecrypto' not in self.closure:
                raise ValueError('Prelinked mode requires the original crypto provider')
            if 'com.apple.kec.corecrypto' not in self.cache.entries:
                raise ValueError('Original crypto provider missing from kernelcache')
            self.report['native_crypto_provider'] = 'absent; retained original provider'
            return
'''
rebind_anchor = "        if native is None:\n            native = self.pairs.get(target)\n"
fairplay_interior = '''        if native is None:
            native = self.pairs.get(target)
        if native is None and self.owner(site) == 'com.apple.driver.FairPlayIOKit':
            # FairPlayIOKit's __DATA_CONST table holds two interior +4 pointers
            # into 8-byte vm_map_t globals (_ipc_kernel_map and _kernel_map).
            # Verify the base symbol name in both original and native kernels.
            base_native = self.pairs.get(target - 4)
            if base_native is not None:
                if not hasattr(self, '_pad_orig_syms'):
                    self._pad_orig_syms = self.old.symbols()
                    self._pad_native_syms = self.native.symbols()
                orig_names = set(self._pad_orig_syms.get(target - 4, ()))
                native_names = set(self._pad_native_syms.get(base_native, ()))
                if (orig_names & native_names) & {'_ipc_kernel_map', '_kernel_map'}:
                    native = base_native + 4
                    self.report['fairplay_interior_pointer_pairs'] += 1
'''
if source.count(header_anchor) != 1 or source.count(rebind_anchor) != 1:
    raise SystemExit("Review the changed upstream native integrity-field or rebind recipe")
# Every original-provider integrity check and all strict missing-symbol errors
# remain in the pinned implementation. No experimental allow-missing mode.
module = types.ModuleType("fileset_segmented")
module.__file__ = str(path)
sys.modules[module.__name__] = module
patched = source.replace(rebind_anchor, fairplay_interior, 1).replace(
    header_anchor, kernel_subtype + guard + header_anchor, 1
)
exec(compile(patched, str(path), "exec"), module.__dict__)
runpy.run_path(str(kit / "emit_prelink.py"), run_name="__main__")
