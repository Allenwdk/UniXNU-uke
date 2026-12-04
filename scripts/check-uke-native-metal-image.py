#!/usr/bin/env python3
"""Read the release image back through Android vendor_boot and the UEFI FAT transport."""

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import runpy
import struct
import subprocess
import sys
import tempfile
import tomllib

STEM = 'NativeAdrenoMetalV2'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def load_addon(core):
    spec = importlib.util.spec_from_file_location('addon', core / 'scripts/addon-add-dir.py')
    addon = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(addon)
    return addon


def signature(data, file_type=8):
    magic, cpu, subtype, filetype, commands = struct.unpack_from('<5I', data)
    assert (magic, cpu, subtype & 0xffffff, filetype) == (0xfeedfacf, 0x100000c, 2, file_type)
    position = 32
    platform = None
    code_directory = None
    dylibs = []
    chained = False
    for _ in range(commands):
        command, size = struct.unpack_from('<II', data, position)
        if command == 0x32:  # LC_BUILD_VERSION
            platform = struct.unpack_from('<II', data, position + 8)
        if command == 0x80000034:  # LC_DYLD_CHAINED_FIXUPS
            _, length = struct.unpack_from('<II', data, position + 8)
            chained = length > 0
        if command in (0xc, 0x80000018, 0x8000001f, 0x20, 0x80000023):
            name_offset = struct.unpack_from('<I', data, position + 8)[0]
            dylibs.append(data[position + name_offset:position + size].split(b'\0', 1)[0].decode())
        if command == 0x1d:  # LC_CODE_SIGNATURE
            offset, length = struct.unpack_from('<II', data, position + 8)
            superblob = data[offset:offset + length]
            magic, total, count = struct.unpack_from('>III', superblob)
            assert magic == 0xfade0cc0 and total <= length
            for index in range(count):
                kind, start = struct.unpack_from('>II', superblob, 12 + 8 * index)
                if kind == 0:
                    magic, length = struct.unpack_from('>II', superblob, start)
                    assert magic == 0xfade0c02
                    code_directory = superblob[start:start + length]
                    hash_offset, _, _, slots, limit = struct.unpack_from('>5I', code_directory, 16)
                    hash_size, hash_type, _, page_shift = code_directory[36:40]
                    assert (hash_size, hash_type, page_shift) == (32, 2, 12)
                    assert 0 < limit <= offset and slots == (limit + 4095) // 4096
                    for slot in range(slots):
                        left = slot * 4096
                        expected = code_directory[hash_offset + slot * 32:hash_offset + (slot + 1) * 32]
                        assert hashlib.sha256(data[left:min(left + 4096, limit)]).digest() == expected
                    break
        position += size
    assert platform == (2, 27 << 16) and chained and code_directory is not None
    assert all(name.startswith(('/System/Library/', '/usr/lib/')) for name in dylibs)
    assert not any(re.search(r'vulkan|metal2vulkan|turnip|libllvm', name, re.I) for name in dylibs)
    return sha(code_directory)[:40], dylibs


def trust_modules(data):
    count = struct.unpack_from('<I', data)[0]
    starts = [*struct.unpack_from(f'<{count}I', data, 4), len(data)]
    return [data[start:end] for start, end in zip(starts, starts[1:])]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--core', required=True, type=Path)
    parser.add_argument('--stock', required=True, type=Path)
    parser.add_argument('--uefi', required=True, type=Path)
    parser.add_argument('--baseline', required=True, type=Path)
    parser.add_argument('--allow-updated-boot', action='store_true',
                        help='Allow boot.img sha256 to differ from the baseline verification record')
    parser.add_argument('release', type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str(args.core / 'scripts'))
    from unixnu import driver_args, ramdisk, vendor_boot

    release = args.release
    runtime = json.loads((release / 'runtime/report.json').read_text())
    report = json.loads((release / 'payload.json').read_text())
    baseline_verification = json.loads((args.baseline / 'verification.json').read_text())
    image = (release / 'vendor_boot.img').read_bytes()
    boot_hash = sha((release / 'boot.img').read_bytes())
    assert baseline_verification['passed'] and (
        args.allow_updated_boot or boot_hash == baseline_verification['boot_sha256']
    )
    assert len(image) < 96 * 1024 * 1024
    packed = vendor_boot.parse(image)
    stock = vendor_boot.parse(args.stock.read_bytes())
    for key in ('dtb', 'bootconfig', 'vbmeta', 'ramdisk_address', 'table_entry'):
        assert packed[key] == stock[key], key
    assert len(packed['table']) == len(stock['table'])
    for offset in range(0, len(packed['table']), packed['table_entry']):
        end = offset + packed['table_entry']
        assert packed['table'][offset + 8:end] == stock['table'][offset + 8:end]
    assert sha(packed['ramdisk']) == report['transport_sha256']

    with tempfile.TemporaryDirectory(prefix='uke-native-metal-readback-') as tmp:
        temporary = Path(tmp)
        transport = temporary / 'payload.uefi'
        fat = temporary / 'payload.img'
        transport.write_bytes(packed['ramdisk'])
        subprocess.run([ramdisk.compressor(args.core, args.uefi), '-d', '--uefi',
                        '-o', fat, transport], check=True, capture_output=True)
        with fat.open('rb') as stream:
            assert hashlib.file_digest(stream, 'sha256').hexdigest() == report['payload_sha256']

        def extract(name, directory='Payloads/'):
            dest = temporary / name
            subprocess.run(['mcopy', '-i', fat, f'::/EFI/UniXNU/{directory}{name}', dest],
                           check=True, capture_output=True)
            return dest

        adt = extract('kernel.macho.adt').read_bytes()
        assert sha(adt) == report['adt_sha256']
        arguments = report['kernel_args'].encode()
        config = tomllib.loads(extract('unixnu.toml', '').read_text())
        entry = next(entry for entry in config['entry'] if entry['id'] == config['boot']['default'])
        assert entry['args'].encode() == arguments
        assert len(arguments) <= 1000 and b'sheng-gpu-metal=2' in arguments.split()
        parse_adt = runpy.run_path(str(Path(__file__).with_name('check-sheng-root-release.py')))['parse_adt']
        chosen = parse_adt(adt)['/device-tree/chosen']
        assert chosen['display-rotation'] == struct.pack('<I', 270)
        driver_defaults = chosen['unixnu-driver-args']
        assert driver_defaults == report['adt_driver_args'].encode() + b'\0'
        effective = driver_args.report(arguments.decode(), driver_defaults[:-1].decode())['driver_args_effective']
        expected = {'offline-legacy-gop': '1', 'offline-legacy-unit-scale': '2',
                    'sheng-dpu-scanout': '2', 'sheng-vsync': '120', 'sheng-vsync-fixed': '1'}
        assert all(effective[name]['value'] == value for name, value in expected.items())
        if report.get('data_ramdisk_sha256'):
            with extract('scratch-data.img').open('rb') as stream:
                assert hashlib.file_digest(stream, 'sha256').hexdigest() == report['data_ramdisk_sha256']
        kernel_hash = hashlib.sha256()
        discovery = False
        for part in report['payload_kernel_parts']:
            data = extract(part['name']).read_bytes()
            assert sha(data) == part['sha256']
            kernel_hash.update(data)
            discovery |= b'NativeAdrenoMetalV2.bundle/Info.plist\0' in data
        assert kernel_hash.hexdigest() == report['payload_kernel_complete_sha256'] and discovery

        addon_path = extract('kernel.macho.gpuaddon')
        trust_path = extract('kernel.macho.trustcache')
        assert sha(addon_path.read_bytes()) == report['gpu_addon_sha256'] == runtime['addon_sha256']
        assert sha(trust_path.read_bytes()) == report['trust_cache_sha256'] == runtime['trust_sha256']
        if report.get('ssc_assets_sha256'):
            assert sha(extract('kernel.macho.sscassets').read_bytes()) == report['ssc_assets_sha256']
        addon = load_addon(args.core)
        entries = {name: (mode, body) for name, mode, body in addon.read(addon_path)}
        old_entries = {name: (mode, body) for name, mode, body in addon.read(args.baseline / 'runtime/gpuaddon.bin')}
        kept = {name: entry for name, entry in old_entries.items() if name not in runtime['old_gpu_entries']}
        launchd = runtime.get('air_worker_launchd')
        if launchd:
            for name in ('xpc/launchd.plist', 'xpc/launchd.plist.sig'):
                del kept[name]
        native_entries = {name: entry for name, entry in entries.items() if name not in kept}
        assert len(kept) == runtime['preserved_addon_entries']
        assert all(entries[name] == entry for name, entry in kept.items())
        replacements = {'addons/NativeAdrenoShaderCacheWorker'} if runtime.get('air_worker') else set()
        assert not (set(runtime['old_gpu_entries']) - replacements).intersection(entries)
        assert not any(re.search(r'vulkan|metal2vulkan|turnip|libllvm', name, re.I) for name in native_entries)
        assert native_entries[f'addons/{STEM}.publish'] == (0o644, b'1\n')
        prefix = f'addons/{STEM}.bundle/'
        info = plistlib.loads(native_entries[prefix + 'Info.plist'][1])
        assert info['CFBundleExecutable'] == STEM and info['NSPrincipalClass'] == f'{STEM}Device'
        seed = runtime.get('air_seed')
        if seed:
            seed_prefix = prefix + 'air-cache/'
            names = sorted(name for name in native_entries if name.startswith(seed_prefix))
            assert len(names) == seed['entry_count']
            manifest = hashlib.sha256()
            for name in names:
                mode, data = native_entries[name]
                assert mode == 0o644 and name.endswith('.nmir3')
                manifest.update(name.removeprefix(seed_prefix).encode())
                manifest.update(hashlib.sha256(data).digest())
            assert manifest.hexdigest() == seed['manifest_sha256']
        mode, plugin = native_entries[prefix + STEM]
        assert mode == 0o755 and sha(plugin) == runtime['executable_sha256']
        cdhash, dylibs = signature(plugin)
        hashes = [cdhash]
        assert cdhash == runtime['cdhash']
        if worker := runtime.get('air_worker'):
            mode, executable = native_entries['addons/NativeAdrenoShaderCacheWorker']
            assert mode == 0o755 and sha(executable) == worker['sha256']
            worker_cdhash, _ = signature(executable, 2)
            assert worker_cdhash == worker['cdhash']
            hashes.append(worker_cdhash)
        if launchd:
            assert worker
            signing = runpy.run_path(str(Path(__file__).with_name('build-icon-service-cache.py')))
            cache = 'xpc/launchd.plist'
            mode, data = native_entries[cache]
            old_mode, old_data = old_entries[cache]
            sig_mode, signed = native_entries[cache + '.sig']
            old_sig_mode, old_signature = old_entries[cache + '.sig']
            assert mode == old_mode and sig_mode == old_sig_mode
            signing['verify_signature'](old_data, old_signature)
            assert data == signing['enable_air_worker'](old_data)
            assert sha(data) == launchd['sha256'] and sha(signed) == launchd['signature_sha256']
            assert signing['verify_signature'](data, signed) == launchd['cdhash']
            hashes.append(launchd['cdhash'])
        modules = trust_modules(trust_path.read_bytes())
        original = trust_modules((args.baseline / 'runtime/owner-trust.bundle').read_bytes())
        assert modules[:-1] == original
        added = modules[-1]
        version, _, count = struct.unpack_from('<I16sI', added)
        assert (version, count, len(added)) == (2, len(hashes), 24 * (1 + len(hashes)))
        roles = {digest: 0 for digest in hashes}
        if launchd and 'worker_constraint_category' in launchd:
            assert launchd['worker_constraint_category'] == 5
            roles[worker_cdhash] = 5
        assert [added[at:at + 24] for at in range(24, len(added), 24)] == [
            bytes.fromhex(digest) + bytes([2, 0, roles[digest], 0]) for digest in sorted(hashes)]

    prelink = json.loads((release / 'prelink.json').read_text())
    previous_prelink = json.loads((args.baseline / 'prelink.json').read_text())
    for key in ('closure', 'missing', 'stubbed'):
        assert prelink[key] == previous_prelink[key], key
    hashes = {'boot.img': boot_hash, 'vendor_boot.img': sha(image)}
    (release / 'SHA256SUMS').write_text(''.join(f'{digest}  {name}\n' for name, digest in hashes.items()))
    verification = dict(
        passed=True, hardware_tested=False, hashes=hashes, vendor_boot_bytes=len(image),
        kernel_sha256=kernel_hash.hexdigest(), kernel_args_bytes=len(arguments),
        chip_id=runtime['chip_id'], native_metal_commit=runtime['native_metal_commit'],
        mesa_commit=runtime['mesa_commit'], cdhash=cdhash, dylibs=dylibs, signature_page_bytes=4096,
        unchanged_addon_entries=len(kept), preserved_trust_modules=len(original),
        kernel_parts_verified=True, panel_rotation=270, panel_default_args=expected,
        rollback_release=args.baseline.name,
    )
    if seed:
        verification['air_seed_entries'] = seed['entry_count']
        verification['air_seed_manifest_sha256'] = seed['manifest_sha256']
    if launchd:
        verification['air_worker_cdhash'] = worker_cdhash
        verification['air_worker_launchd_cdhash'] = launchd['cdhash']
        verification['air_worker_constraint_category'] = roles[worker_cdhash]
    (release / 'verification.json').write_text(json.dumps(verification, indent=2) + '\n')
    print(json.dumps(verification, indent=2))


if __name__ == '__main__':
    main()
