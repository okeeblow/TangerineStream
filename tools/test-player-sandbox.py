"""Run a prepared player tree or integration test inside Sandboxie Plus.

Create a standard sandbox named TangerineStreamTests once in SandMan. Reserve
it for this runner, enable automatic deletion, and leave direct file, Registry
and window access rules off. Its contents are erased before and after each run.

python tools/test-player-sandbox.py "path/to/preview" winamp.exe /NEW
python tools/test-player-sandbox.py "path/to/fixture" integration-test.exe

The entry point runs from a disposable copy of the supplied directory. For UI
automation use a test driver that manages its private desktop. Set
SANDBOXIE_START to the full Start.exe path for a nonstandard installation.
"""

import argparse
import ctypes
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


BOX = "TangerineStreamTests"


def run_copy(source, entry, arguments):
    # Check from inside the process before creating files or launching a test.
    sandbox_dll = ctypes.windll.kernel32.GetModuleHandleW("SbieDll.dll")
    if not sandbox_dll:
        raise RuntimeError("Sandboxie did not load in the worker")
    with tempfile.TemporaryDirectory(prefix="tangerine-player-") as temp:
        copy = Path(temp) / "player"
        shutil.copytree(source, copy)
        return subprocess.run([str(copy / entry), *arguments], cwd=copy).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("source", type=Path)
    parser.add_argument("entry", type=Path)
    parser.add_argument("arguments", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    source = args.source.resolve(strict=True)
    entry = (source / args.entry).resolve(strict=True).relative_to(source)
    if args.worker:
        return run_copy(source, entry, args.arguments)

    start = Path(os.environ.get("SANDBOXIE_START",
                 r"C:\Program Files\Sandboxie-Plus\Start.exe"))
    if not start.is_file():
        parser.error("Sandboxie Plus is required. Install it or set SANDBOXIE_START.")

    # A named mutex is released by Windows even if the runner crashes.
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateMutexW.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_wchar_p]
    kernel.CreateMutexW.restype = ctypes.c_void_p
    mutex = kernel.CreateMutexW(None, False, "Global\\TangerineStreamTestsRunner")
    if not mutex or ctypes.get_last_error() == 183:
        parser.error("Cannot reserve the test sandbox. Check for another active run.")
    command = [str(start), "/box:" + BOX]

    def discard():
        subprocess.run([*command, "/terminate"], check=True)
        subprocess.run([*command, "delete_sandbox"], check=True)

    discard()
    try:
        return subprocess.run([*command, "/wait", sys.executable, "-B",
                               str(Path(__file__).resolve()), "--worker",
                               str(source), str(entry), *args.arguments]).returncode
    finally:
        discard()


if __name__ == "__main__":
    sys.exit(main())
