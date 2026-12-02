#!/usr/bin/env python3
"""Replace the Uke GPU addon frontend and append the standalone bundle's CDHash."""

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import runpy
import subprocess
import sys

STEM = 'NativeAdrenoMetalV2'
AIR_WORKER = 'NativeAdrenoShaderCacheWorker'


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
    kept = {name: (mode, data) for name, mode, data in baseline if not old_gpu_entry(name)}
    files = [
        (f'addons/{STEM}.publish', 0o644, b'1\n'),
        *[(f'addons/{STEM}.bundle/{path.relative_to(bundle).as_posix()}',
           0o755 if path == bundle / STEM else 0o644, path.read_bytes())
          for path in sorted(bundle.rglob('*')) if path.is_file()],
    ]
    hashes = [metadata['cdhash']]
    launchd_report = None
    if air_worker := metadata.get('air_worker'):
        worker = build / AIR_WORKER
        if sha(worker) != air_worker['sha256']:
            sys.exit('Signed native cache worker differs from its build metadata')
        signing = runpy.run_path(str(Path(__file__).with_name('build-icon-service-cache.py')))
        cache = 'xpc/launchd.plist'
        mode, original = kept.pop(cache)
        sig_mode, template = kept.pop(cache + '.sig')
        signing['verify_signature'](original, template)
        data = signing['enable_air_worker'](original)
        signed = signing['sign_data'](data, template, 'org.unixnu.shader-cache.launchd-cache')
        launchd_report = dict(cdhash=signing['verify_signature'](data, signed),
                             sha256=hashlib.sha256(data).hexdigest(),
                             signature_sha256=hashlib.sha256(signed).hexdigest(),
                             worker_constraint_category=5)
        files.extend([(cache, mode, data), (cache + '.sig', sig_mode, signed)])
        files.append((f'addons/{AIR_WORKER}', 0o755, worker.read_bytes()))
        hashes.extend([air_worker['cdhash'], launchd_report['cdhash']])
    files[:0] = [(name, mode, data) for name, (mode, data) in kept.items()]
    if len({name for name, _, _ in files}) != len(files):
        sys.exit('Duplicate addon paths')

    out = args.output
    out.mkdir(parents=True, exist_ok=True)
    addon.write(out / 'gpuaddon.bin', files)
    if addon.read(out / 'gpuaddon.bin') != files:
        sys.exit('GPU addon readback mismatch')
    service_role = ['--system-service', air_worker['cdhash']] if air_worker else []
    subprocess.run([sys.executable, scripts / 'trust-append-module.py', args.base / 'owner-trust.bundle',
                    out / 'owner-trust.bundle', *hashes, *service_role], check=True)
    report = dict(
        metadata, addon_sha256=sha(out / 'gpuaddon.bin'), trust_sha256=sha(out / 'owner-trust.bundle'),
        preserved_addon_entries=len(kept), old_gpu_entries=[name for name, _, _ in baseline if old_gpu_entry(name)],
    )
    if launchd_report:
        report['air_worker_launchd'] = launchd_report
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
