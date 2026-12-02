#!/usr/bin/env python3
"""Build the standalone EAGL regression with the workspace's default toolchain."""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
core = root.parent / 'UniXNU'
tools = core / '.cache/ios-toolchain/bin'
sdk = core / '.cache/iPhoneOS17.0.sdk'
out = root / 'build/gles-probe'
out.mkdir(parents=True, exist_ok=True)
binary = out / 'uke-gles-probe'
subprocess.run([str(tools / 'target-clang++'), '-target', 'arm64-apple-ios17.0',
                '-isysroot', str(sdk), '-std=c++17', '-fobjc-arc', '-O2',
                '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
                str(root / 'package/tests/UkeGlesProbe.mm'),
                '-framework', 'Foundation', '-framework', 'OpenGLES',
                '-o', str(binary)], check=True)
subprocess.run([str(tools / 'codesign'), '--force', '--sign', '-', '--pagesize', '4096',
                '--identifier', 'org.unixnu.gles-probe', str(binary)], check=True)
print(binary)
