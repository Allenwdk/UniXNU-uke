#!/usr/bin/env python3
"""Replace the Uke GPU addon frontend and append the standalone bundle's CDHash."""

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import subprocess
import sys

STEM = 'NativeAdrenoMetalV2'


def old_gpu_entry(name):
    return (name.startswith(('addons/NativeAdrenoMetal.bundle/', 'addons/NativeAdrenoMetal.'))
            or name in {'addons/NativeAdrenoShaderCacheWorker', 'tu_debug'}
            or name.endswith('/adrenoprobed'))


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--core', type=Path, required=True)
    parser.add_argument('--base', type=Path, required=True, help='Qualified Uke release runtime directory')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    scripts = args.core / 'scripts'
    spec = importlib.util.spec_from_file_location('addon', scripts / 'addon-add-dir.py')
    addon = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(addon)
    build = args.core / 'build/native-metal-ios27'
    bundle = build / f'{STEM}.bundle'
    metadata = json.loads((build / 'trust.json').read_text())
    if sha(bundle / STEM) != metadata['executable_sha256']:
        sys.exit('Signed native plugin differs from its build metadata')
    info = plistlib.loads((bundle / 'Info.plist').read_bytes())
    if info['CFBundleExecutable'] != STEM or info['NSPrincipalClass'] != f'{STEM}Device':
        sys.exit('Unexpected iPadOS Metal discovery identifiers')

    baseline = addon.read(args.base / 'gpuaddon.bin')
    kept = [entry for entry in baseline if not old_gpu_entry(entry[0])]
    files = [
        *kept, (f'addons/{STEM}.publish', 0o644, b'1\n'),
        *[(f'addons/{STEM}.bundle/{path.relative_to(bundle).as_posix()}',
           0o755 if path == bundle / STEM else 0o644, path.read_bytes())
          for path in sorted(bundle.rglob('*')) if path.is_file()],
    ]
    if len({name for name, _, _ in files}) != len(files):
        sys.exit('Duplicate addon paths')

    out = args.output
    out.mkdir(parents=True, exist_ok=True)
    addon.write(out / 'gpuaddon.bin', files)
    if addon.read(out / 'gpuaddon.bin') != files:
        sys.exit('GPU addon readback mismatch')
    subprocess.run([sys.executable, scripts / 'trust-append-module.py', args.base / 'owner-trust.bundle',
                    out / 'owner-trust.bundle', metadata['cdhash']], check=True)
    (out / 'report.json').write_text(json.dumps(dict(
        metadata, addon_sha256=sha(out / 'gpuaddon.bin'), trust_sha256=sha(out / 'owner-trust.bundle'),
        preserved_addon_entries=len(kept), old_gpu_entries=[name for name, _, _ in baseline if old_gpu_entry(name)],
    ), indent=2) + '\n')


if __name__ == '__main__':
    main()
