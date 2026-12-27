"""
Fetch TrenchKit's Windows build dependencies: a trimmed prebuilt Qt kit and vcpkg.

Usage:
    python tools/setup.py [--qt-dir D:/Qt] [--vcpkg-dir D:/vcpkg]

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
QT_ARCH = "win64_msvc2022_64"
QT_KIT_DIR = "msvc2022_64"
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
        python = Path(tmp) / "Scripts" / "python.exe"
        run([python, "-m", "pip", "install", "--quiet", f"aqtinstall=={AQT_VERSION}"])
        cmd = [python, "-m", "aqt", "install-qt", "windows", "desktop", QT_VERSION, QT_ARCH,
               "--outputdir", qt_dir, "-m", *QT_MODULES]
        print(f"$ {' '.join(str(c) for c in cmd)}", flush=True)
        subprocess.run(cmd, check=True, cwd=tmp)
    return kit


def install_vcpkg(vcpkg_dir: Path) -> None:
    if not (vcpkg_dir / ".git").exists():
        run(["git", "clone", VCPKG_URL, vcpkg_dir])
    if not (vcpkg_dir / "vcpkg.exe").exists():
        run([vcpkg_dir / "bootstrap-vcpkg.bat", "-disableMetrics"])


def main() -> int:
    if os.name != "nt":
        print("tools/setup.py only supports Windows; see README.md for Linux.", file=sys.stderr)
        return 1
    drive = Path(__file__).resolve().anchor
    parser = argparse.ArgumentParser(description="Fetch TrenchKit's Windows build dependencies.")
    parser.add_argument("--qt-dir", type=Path, default=Path(drive) / "Qt")
    parser.add_argument("--vcpkg-dir", type=Path, default=Path(drive) / "vcpkg")
    args = parser.parse_args()

    kit = install_qt(args.qt_dir.resolve())
    vcpkg_dir = args.vcpkg_dir.resolve()
    install_vcpkg(vcpkg_dir)

    print("\nDone. Set these once, then open a new Visual Studio developer prompt:")
    print(f'  setx QT_ROOT_DIR "{kit}"')
    print(f'  setx VCPKG_ROOT "{vcpkg_dir}"')
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
