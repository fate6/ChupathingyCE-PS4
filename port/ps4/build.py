"""The PS4 build: `ninja ps4`.

The port runs the game as the Android port does (32-bit pointers, as the
game's data formats require) inside a 64-bit process. On the PS4's x86-64 that
is x32 code: clang's x86_64-linux-gnux32 target, a fixed-address image, and a
PS4 host (port/ps4/host) that loads it.

This file is what the game's configure.py loads for a console port
(--console-port port/ps4; tools/console_build.py); the rules themselves are
tools/ps4_build.py.
"""

from pathlib import Path
from typing import Any, List

from tools.console_build import ConsolePort


def add_arguments(parser: Any) -> None:
    """the port's options"""
    parser.add_argument(
        "--ps4-gl-include",
        metavar="DIR",
        type=Path,
        help="the Khronos OpenGL ES headers (GLES3/, GLES2/, KHR/) for `ninja ps4`, such as Mesa's include/; "
        "without it the PS4 build is not generated",
    )
    parser.add_argument(
        "--ps4-guest-cc",
        type=str,
        help="clang with the x86_64-linux-gnux32 target for the PS4 guest (default: clang)",
    )
    parser.add_argument(
        "--ps4-guest-ld",
        type=str,
        help="ld.lld for the PS4 guest image (default: ld.lld)",
    )
    parser.add_argument(
        "--ps4-guest-ar",
        type=str,
        help="llvm-ar for the PS4 guest's C library (default: llvm-ar)",
    )


def configure_inputs(port: ConsolePort) -> List[Path]:
    from tools import ps4_build
    return ps4_build.ps4_configure_inputs()


def generate(n: Any, sln: Any, port: ConsolePort) -> None:
    from tools import ps4_build
    # our options by name, as tools/ps4_build.py reads them by name from sln
    options = getattr(sln, "args", None)
    for name in ("ps4_gl_include", "ps4_guest_cc", "ps4_guest_ld", "ps4_guest_ar"):
        if not hasattr(sln, name):
            setattr(sln, name, getattr(options, name, None) if options is not None else None)
    ps4_build.generate_ps4_build(n, sln)
