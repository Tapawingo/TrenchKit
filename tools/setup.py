"""
Fetch TrenchKit's build dependencies on Windows or Linux: a trimmed prebuilt Qt kit and vcpkg.

Usage:
    python tools/setup.py [--qt-dir D:/Qt] [--vcpkg-dir D:/vcpkg]

Defaults to the root of the current drive on Windows and the home directory on Linux.
Anything already present is left alone. The other libraries (vcpkg.json) are built by
vcpkg during CMake configure. Qt is prebuilt because vcpkg would compile Qt WebEngine
(Chromium) from source, which takes hours.
"""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

AQT_VERSION = "3.3.0"
QT_VERSION = "6.10.1"
WINDOWS = os.name == "nt"
QT_HOST, QT_ARCH, QT_KIT_DIR = (
    ("windows", "win64_msvc2022_64", "msvc2022_64") if WINDOWS else ("linux", "linux_gcc_64", "gcc_64")
)
QT_MODULES = ("qtwebengine", "qtwebchannel", "qtpositioning", "qtwebsockets")
VCPKG_URL = "https://github.com/microsoft/vcpkg.git"


def run(cmd: list) -> None:
    print(f"$ {' '.join(str(c) for c in cmd)}", flush=True)
    subprocess.run(cmd, check=True)


def install_qt(qt_dir: Path) -> Path:
    kit = qt_dir / QT_VERSION / QT_KIT_DIR
    # WebEngine is a separate archive, so check it as well as the base kit.
    needed = [kit / "lib/cmake" / name for name in ("Qt6", "Qt6WebEngineWidgets", "Qt6WebSockets")]
    if all(path.exists() for path in needed):
        print(f"==> Qt {QT_VERSION} already installed: {kit}")
        return kit
    # A throwaway venv: system Pythons may refuse pip installs, and aqt also logs to its working directory.
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        run([sys.executable, "-m", "venv", tmp])
        python = Path(tmp) / ("Scripts/python.exe" if WINDOWS else "bin/python")
        run([python, "-m", "pip", "install", "--quiet", f"aqtinstall=={AQT_VERSION}"])
        cmd = [python, "-m", "aqt", "install-qt", QT_HOST, "desktop", QT_VERSION, QT_ARCH,
               "--outputdir", qt_dir, "-m", *QT_MODULES]
        print(f"$ {' '.join(str(c) for c in cmd)}", flush=True)
        subprocess.run(cmd, check=True, cwd=tmp)
    return kit


def install_vcpkg(vcpkg_dir: Path) -> None:
    if not (vcpkg_dir / ".git").exists():
        run(["git", "clone", VCPKG_URL, vcpkg_dir])
    if not (vcpkg_dir / ("vcpkg.exe" if WINDOWS else "vcpkg")).exists():
        run([vcpkg_dir / ("bootstrap-vcpkg.bat" if WINDOWS else "bootstrap-vcpkg.sh"), "-disableMetrics"])


def main() -> int:
    if not WINDOWS and not sys.platform.startswith("linux"):
        print("tools/setup.py only supports Windows and Linux.", file=sys.stderr)
        return 1
    base = Path(Path(__file__).resolve().anchor) if WINDOWS else Path.home()
    parser = argparse.ArgumentParser(description="Fetch TrenchKit's build dependencies.")
    parser.add_argument("--qt-dir", type=Path, default=base / "Qt")
    parser.add_argument("--vcpkg-dir", type=Path, default=base / "vcpkg")
    args = parser.parse_args()

    kit = install_qt(args.qt_dir.resolve())
    vcpkg_dir = args.vcpkg_dir.resolve()
    install_vcpkg(vcpkg_dir)

    if WINDOWS:
        print("\nDone. Set these once, then open a new Visual Studio developer prompt:")
        print(f'  setx QT_ROOT_DIR "{kit}"')
        print(f'  setx VCPKG_ROOT "{vcpkg_dir}"')
    else:
        print("\nDone. Add these to your shell profile:")
        print(f'  export QT_ROOT_DIR="{kit}"')
        print(f'  export VCPKG_ROOT="{vcpkg_dir}"')
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
