#!/usr/bin/env python3
"""Test the iPadOS keyboard and trackpad HID driver with synchronous IOHID stubs."""
import os
from pathlib import Path
import subprocess
import tempfile

PACKAGE = Path(__file__).resolve().parents[1] / "package"

with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "keyboard-cover-host"
    subprocess.run(
        [
            os.environ.get("CXX", "c++"),
            "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
            "-fsanitize=address,undefined", "-pthread",
            "-I", str(PACKAGE / "tests/keyboard-hid"),
            str(PACKAGE / "tests/keyboard_cover_host.cpp"),
            "-o", str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
