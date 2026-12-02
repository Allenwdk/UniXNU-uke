#!/usr/bin/env python3
"""Exercise the production renderer properties against the 24A446 consumer."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'package/GpuPowerProbe.cpp').read_text()
publish = source[source.index('void publishMetal() {'):source.index('// Rows refreshed by the heartbeat')]
assert publish.index('ukePublishGlesRenderer(accelerator)') < publish.index('accelerator->registerService()')
with tempfile.TemporaryDirectory(prefix='uke-gles-') as tmp:
    executable = Path(tmp) / 'discovery'
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-g',
                    str(root / 'package/tests/uke_gles_discovery_host.cpp'), '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
print('PASS: missing-provider regression, both preference overrides, Metal identity, boolean type, three allocation failures, publish ordering')
