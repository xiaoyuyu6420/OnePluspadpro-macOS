# Linux arm64e compiler

`llvm-pad.patch` is a combined patch against LLVM
`58c46bae21181fb4240cf964461bea738d96d50e`. It includes the pinned UniXNU
`llvm-xnu-builtin-type.patch` and the board's host compiler compatibility work.
The existing Linux support tools remain unchanged under `/opt/unixnu-linux`.

Rebuild with `python3 toolchain/build.py --jobs 16`. It creates only
`sources/llvm-pad`, `.cache/llvm-pad-build` and `.cache/pad-toolchain`. LLVM and
Clang test suites are disabled as requested. Set `UNIXNU_TOOLCHAIN` to the
absolute `.cache/pad-toolchain` directory when invoking the project builder.

The fourth `__ptrauth` argument accepts `"authenticates-null-values"` on pointer
types. Null initialization signs zero using the destination's actual storage
address and discriminator. Pointer conversions preserve the source and target
null-authentication requirements; nonnull schema changes use the existing fused
resign operation. Unsupported options, integer uses and static objects requiring
authenticated-null initialization fail explicitly. This compiler supports the
contexts used by the selected XNU source; it is not a full replacement for every
Apple Clang extension. Hardware PAC execution remains unverified.

The wrapper keeps every arm64e kernel archive on the profile's deployment target,
macOS kernel configuration and function-pointer type-discrimination ABI. The macOS arm64e wrapper also enables signed block descriptors for both native block producers and XNU libclosure. The original IOHIDFamily uses that ABI when passing a block to OSAction. The
board's `scripts/linux/prepare-xnu.py` also applies the selected profile to the
upstream compiler-runtime object recipe.

LLVM's Mach-O writer stamps ABI version zero without the kernel ABI bit, even
for `-mkernel`. The OPD2404 prelink recipe checks the arm64e kernel compile
options before emitting the `com.apple.kernel` member with the pinned macOS
collection's kernel ABI subtype `0xc0000002`. This updates the member header
while preserving the emitted PAC instructions and chained fixup schemas.

## Linux macOS boot utility

`python3 toolchain/prepare_macos_boot_tools.py` builds the pinned project's ldid
signer for Linux with `ldid-pad.patch`. The patch retains the project's ad-hoc
signature flag fix, selects 16 KiB CodeDirectory pages, and rounds the rewritten
Mach-O header overlap to the same page size. Otherwise the first signed page
would hash bytes beyond the copied header buffer.

The current cctools linker supports arm64e but has no TAPI reader. The preparation
script reads the original SystemOS dyld cache through the pinned `ipsw` tool and
represents its two required libSystem exports in an `MH_DYLIB_STUB`. This is host
link metadata, contains no runtime implementation, and is never packaged. The
executable loads the original `/usr/lib/libSystem.B.dylib` on macOS. Public Apple
Libc/libpthread headers already fetched by the kernel preparation supply its C
declarations; this narrow interface is not a general macOS SDK.

`scripts/build_pad_boot_runtime.py` compiles the unchanged project
`apfs_boot_util.c`, links with cctools to preserve the stable arm64e ABI, signs
with the real isolated ldid, then checks its target, dependencies, CodeDirectory
and every code/special-slot hash before adding its CDHash to the existing owner
trust bundle. It does not invoke the host's kernel-only no-op `codesign` shim.
The rejected SDK package downloads are recorded separately and are not inputs.
