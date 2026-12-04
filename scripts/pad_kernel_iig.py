#!/usr/bin/env python3
"""Adapt Linux IIG's member callbacks for this arm64e kernel build."""

from pathlib import Path
import subprocess
import sys


UNION_FALLBACK = """#else
#define SimpleMemberFunctionCast(cfnty, self, func) ({ union { typeof(func) memfun; cfnty cfun; } pair; pair.memfun = func; pair.cfun; })
"""

KERNEL_THUNK = r"""#elif KERNEL && defined(__arm64e__)
// Call the member through its original type and let Clang sign the IORPC callback.
#define SimpleMemberFunctionCast(cfnty, self, func) \
    static_cast<cfnty>([](OSMetaClassBase *target, auto... args) -> decltype(auto) { \
        return (static_cast<decltype(&(self))>(target)->*func)(args...); \
    })
"""


def main():
    generator, *arguments = sys.argv[1:]
    subprocess.run([generator, *arguments], check=True)
    if '--impl' in arguments:
        implementation = Path(arguments[arguments.index('--impl') + 1])
        source = implementation.read_text()
        if UNION_FALLBACK in source:
            implementation.write_text(source.replace(UNION_FALLBACK, KERNEL_THUNK + UNION_FALLBACK))
        elif 'SimpleMemberFunctionCast(' in source:
            raise SystemExit(f'Unrecognized IIG member callback in {implementation}')


if __name__ == '__main__':
    main()
