This board package is reserved for OPD2404 hardware integration.

`KernelSupport.c` supplies optional sleep/exit callbacks and an explicitly
unaccepted owner-root state while storage auditing is disabled. It never
authorizes a root volume. The audited storage path supplies its own states
when enabled. Shared components come from the pinned UniXNU sources. The
macOS root and cryptex images retain the project's standard layout and trust
policy.

`SourceStorage.cpp`, `SourceRootPolicies.cpp` and `SourceRootBinding.cpp`
reuse UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af`'s
public storage-class and verified-root integration. This board's startup glue
contains the class registration and UFS/Data startup paths. It has no persistent
log or reset path until this tablet's storage ranges and hardware ownership are
qualified. Source policies and binding code retain the original authentication
checks. The archive builds for arm64e/macOS and remains disabled in the initial
kernel configuration; hardware storage and display bring-up remain pending.

`PadPlatformPower.cpp` supplies the guarded macOS 27 PMGR board interface.
The actual original PMGR nub/factory/default AON methods remain in use. The
generated provider preserves all 544 method authentication schemas, rejects
unsupported hardware operations, and performs no Snapdragon register access.

`PadLegacyDisplay.cpp` reuses the project's generic GOP lifecycle with this
tablet's measured pitch. It excludes the reference board's peripheral probes,
old private-offset logs and userclient interposition. The existing framebuffer
backend/presenter sources stay unchanged. Their runtime activation is held for
the documented UEFI handoff checkpoint.
