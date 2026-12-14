"""Run the built Windows RTT reader using only local API stand-ins."""

import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


ARCHITECTURES = {0x014C: ("x86", "-m32", "JLinkARM.dll"), 0x8664: ("x64", "-m64", "JLink_x64.dll")}


def architecture(binary):
    with binary.open("rb") as image:
        if image.read(2) != b"MZ":
            raise ValueError(f"{binary} is not a Windows executable")
        image.seek(0x3C)
        header, = struct.unpack("<I", image.read(4))
        image.seek(header)
        if image.read(4) != b"PE\0\0":
            raise ValueError(f"{binary} has no PE header")
        machine, = struct.unpack("<H", image.read(2))
    if machine not in ARCHITECTURES:
        raise ValueError(f"Unsupported PE machine 0x{machine:04x} in {binary}")
    return ARCHITECTURES[machine]


def have_installed_dll(dll_name):
    """Keep a red test from reaching an installed SEGGER library and an actual probe."""
    import winreg

    roots = {Path(r"C:\Program Files\SEGGER"), Path(r"C:\Program Files (x86)\SEGGER")}
    keys = (r"SOFTWARE\SEGGER\J-Link", r"SOFTWARE\Wow6432Node\SEGGER\J-Link")
    for hive in (winreg.HKEY_LOCAL_MACHINE, winreg.HKEY_CURRENT_USER):
        for key in keys:
            for view in (winreg.KEY_WOW64_32KEY, winreg.KEY_WOW64_64KEY):
                try:
                    with winreg.OpenKey(hive, key, access=winreg.KEY_READ | view) as handle:
                        location, _ = winreg.QueryValueEx(handle, "InstallPath")
                except FileNotFoundError:
                    continue
                except OSError as error:
                    if error.winerror == 87:  # The alternate registry view is absent on 32-bit Windows.
                        continue
                    raise
                install = Path(location)
                if (install / dll_name).is_file():
                    return True
                roots.add(install.parent)
    return any(any(dll.is_file() for dll in root.glob(f"JLink*/{dll_name}")) for root in roots)


def compile_mock(compiler, width, output, *, fallback=False):
    source = Path(__file__).with_name("mock_windows_jlink.c")
    # The mock requires no Windows SDK imports or CRT. lld-link uses the source's
    # undecorated export aliases on x86 to match the real library.
    command = [compiler, width, "-shared", "-nostdlib", "-fuse-ld=lld",
               "-Wl,/noentry", str(source), "-o", str(output)]
    if fallback:
        command.insert(2, "-DMOCK_FALLBACK")
    subprocess.run(command, check=True)


def expect_probe(binary, cwd, path, expected):
    env = {**os.environ, "PATH": str(path)}
    result = subprocess.run([binary], cwd=cwd, env=env, text=True, errors="replace",
                            capture_output=True, timeout=15)
    diagnostic = f"JLINK_Open failed: RTT TEST: {expected} mock probe opened"
    if result.returncode != 1 or diagnostic not in result.stderr:
        raise AssertionError(
            f"Expected probe message {diagnostic!r} and exit 1, got {result.returncode}:\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    print(diagnostic)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--arch", choices=("x86", "x64"))
    parser.add_argument("--compiler", default="clang")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("This test requires a native Windows process")

    arch, width, dll_name = architecture(args.binary)
    if args.arch and args.arch != arch:
        raise AssertionError(f"Expected {args.arch} reader, got {arch}")
    if have_installed_dll(dll_name):
        raise RuntimeError("Run on Windows without an installed SEGGER DLL to avoid accessing a physical probe")

    with tempfile.TemporaryDirectory(prefix="rtt-probe-") as temp:
        root = Path(temp)
        tool_dir = root / "离线 工具"
        cwd = root / "运行 目录"
        fallback_dir = root / "备用 工具"
        empty_path = root / "空 PATH"
        for directory in (tool_dir, cwd, fallback_dir, empty_path):
            directory.mkdir()

        binary = tool_dir / "rtt-shell.exe"
        shutil.copyfile(args.binary, binary)
        # Compile at ASCII names to avoid relying on a compiler's path encoding.
        standalone = root / dll_name
        replacement = root / ("fallback-" + dll_name)
        compile_mock(args.compiler, width, standalone)
        compile_mock(args.compiler, width, replacement, fallback=True)
        if architecture(standalone)[0] != arch or architecture(replacement)[0] != arch:
            raise AssertionError("Mock DLL did not match the reader architecture")
        sibling = tool_dir / dll_name
        shutil.move(standalone, sibling)
        shutil.move(replacement, fallback_dir / dll_name)

        expect_probe(binary, cwd, empty_path, "sibling")
        expect_probe(binary, cwd, fallback_dir, "sibling")
        sibling.unlink()
        expect_probe(binary, cwd, fallback_dir, "Unicode PATH")

    print(f"Windows {arch} RTT reader found its sibling DLL and retained the PATH fallback.")


if __name__ == "__main__":
    main()
