#!/usr/bin/env python3
"""Emulate WeChat callbacks with the 4 KiB layout used by its real allocator.

Requires Python unicorn. --ipa additionally runs the private IPA's allocator
machine code, checks its vm_page_size import and validates the entire template.
"""
import argparse
import json
from pathlib import Path
import struct
import tomllib
import zipfile

import unicorn
from unicorn import Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn import arm64_const as reg

DEVICE = Path(__file__).resolve().parents[1]
TABLE_OFFSET = 0x160B0000
TEMPLATE_SIZE = 0x4000
PAGE = 0x1000
ORIGINAL = bytes.fromhex('cc2300d18c1140d1fe030daa8d0140f9ebff9f926b3140918c010b8a8c0140f980011fd61f2003d5')
SLOTS = range(len(ORIGINAL), PAGE, 8)
FIXUPS = [
    'WeChat,160b0000,cc2300d18c1140d1fe030daa8d0140f9,cc2300d18c0540d1fe030daa8d0140f9',
    'WeChat,160b0010,ebff9f926b3140918c010b8a,8c7fff101f2003d51f2003d5',
]
PRIOR_FIXUP = 'WeChat,160b0010,ebff9f926b3140918c010b8a,8cfffd101f2003d51f2003d5'


def get(machine, index):
    return machine.reg_read(getattr(reg, f'UC_ARM64_REG_X{index}'))


def put(machine, index, value):
    machine.reg_write(getattr(reg, f'UC_ARM64_REG_X{index}'), value)


def u64(machine, address):
    return struct.unpack('<Q', machine.mem_read(address, 8))[0]


def table_bytes():
    code = bytearray(ORIGINAL)
    for slot in range(len(ORIGINAL), TEMPLATE_SIZE, 8):
        code += struct.pack('<II', 0xAA1E03ED, 0x94000000 | ((-(slot + 4) // 4) & 0x3FFFFFF))
    return bytes(code)


def patched(code, fixups):
    code = bytearray(code)
    for fixup in fixups:
        _, offset, before, after = fixup.split(',')
        offset = int(offset, 16) - TABLE_OFFSET
        before, after = bytes.fromhex(before), bytes.fromhex(after)
        assert code[offset:offset + len(before)] == before
        assert len(before) == len(after) <= 16
        code[offset:offset + len(before)] = after
    return bytes(code)


def check_ipa(path, template):
    with zipfile.ZipFile(path) as archive:
        image = archive.read('Payload/WeChat.app/WeChat')
    assert image[:4] == bytes.fromhex('cffaedfe')
    cursor = 32
    image_uuid = None
    for _ in range(struct.unpack_from('<I', image, 16)[0]):
        command, size = struct.unpack_from('<II', image, cursor)
        if command == 0x1B:
            image_uuid = image[cursor + 8:cursor + 24].hex()
        if command == 0x80000034:
            fixup_base = struct.unpack_from('<I', image, cursor + 8)[0]
        cursor += size
    assert image_uuid == '7e4a81715acc3a72a76a3ace52d3d895'
    assert image[TABLE_OFFSET:TABLE_OFFSET + TEMPLATE_SIZE] == template
    header = struct.unpack_from('<7I', image, fixup_base)
    assert header[5] == 1
    for offset, expected in [(0x1D74D398, b'_mach_task_self_'), (0x1D74DD30, b'_vm_page_size')]:
        pointer = struct.unpack_from('<Q', image, offset)[0]
        index = pointer & 0xFFFFFF
        binding = struct.unpack_from('<I', image, fixup_base + header[2] + index * 4)[0]
        name = fixup_base + header[3] + (binding >> 9)
        assert image[name:image.index(b'\0', name)] == expected
    return image, image_uuid


def synthetic(code, phase):
    machine = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    data = 0x100008000 + phase
    text = data + PAGE  # The allocator uses vm_page_size, not the template size.
    target = text + PAGE
    machine.mem_map(data - 0x4000, 0x7000)
    poison = struct.pack('<Q', 0x2A2B33332B2A34F7)
    machine.mem_write(data - 0x4000, poison * (0x4000 // 8))
    machine.mem_write(text, code[:PAGE])
    machine.mem_write(data, struct.pack('<Q', target))
    return machine, data, text, target


def actual_allocator(image, code, phase):
    machine = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    # Only private allocator instructions are loaded; no private asset is saved.
    for address, size in [(0x1160ED000, PAGE), (0x1160B0000, PAGE),
                          (0x11D74D000, PAGE), (0x11FC22000, PAGE),
                          (0x116E5D000, PAGE), (0x116E5A000, PAGE),
                          (0x500000000, PAGE), (0x600000000, 0x100000),
                          (0x700000000, PAGE)]:
        machine.mem_map(address, size)
    machine.mem_write(0x1160ED7D4, image[0x160ED7D4:0x160EDA50])
    machine.mem_write(0x1160B0000, code[:PAGE])
    machine.mem_write(0x11D74D398, struct.pack('<Q', 0x500000000))
    machine.mem_write(0x11D74DD30, struct.pack('<Q', 0x500000008))
    machine.mem_write(0x500000000, struct.pack('<QQ', 42, PAGE))
    data = 0x300000000 + phase
    text = data + PAGE
    calls = []
    heap = 0x600000000

    def api(uc, address, size, user):
        nonlocal heap
        if address == 0x116E5DF48:  # vm_allocate
            assert get(uc, 0) == 42 and get(uc, 2) == 2 * PAGE and get(uc, 3) == 1
            uc.mem_map(data, 2 * PAGE)
            uc.mem_write(get(uc, 1), struct.pack('<Q', data))
            calls.append('vm_allocate:8192')
            value = 0
        elif address == 0x116E5DF60:  # vm_deallocate
            assert get(uc, 1) == text and get(uc, 2) == PAGE
            uc.mem_unmap(text, PAGE)
            calls.append('vm_deallocate:4096')
            value = 0
        elif address == 0x116E5DFC0:  # vm_remap
            assert u64(uc, get(uc, 1)) == text and get(uc, 2) == PAGE
            assert get(uc, 4) == 0 and get(uc, 6) == 0x1160B0000 and get(uc, 7) == 0
            uc.mem_map(text, PAGE)
            uc.mem_write(text, bytes(uc.mem_read(get(uc, 6), PAGE)))
            calls.append('vm_remap:4096')
            value = 0
        elif address == 0x116E5A114:  # calloc
            size = get(uc, 0) * get(uc, 1)
            value = heap
            heap += (size + 15) & ~15
            assert heap < 0x600100000
        else:
            raise AssertionError(f'unexpected imported call {address:#x}')
        put(uc, 0, value)
        uc.reg_write(reg.UC_ARM64_REG_PC, get(uc, 30))

    machine.hook_add(UC_HOOK_CODE, api, begin=0x116E5D000, end=0x116E5DFFF)
    machine.hook_add(UC_HOOK_CODE, api, begin=0x116E5A000, end=0x116E5AFFF)
    machine.reg_write(reg.UC_ARM64_REG_SP, 0x6000FF000)
    put(machine, 30, 0x700000000)
    machine.emu_start(0x1160ED7D4, 0x700000000, count=100000)
    assert calls == ['vm_allocate:8192', 'vm_deallocate:4096', 'vm_remap:4096']
    descriptor = get(machine, 0)
    assert u64(machine, descriptor) == data and u64(machine, descriptor + 8) == text
    count = struct.unpack('<H', machine.mem_read(descriptor + 16, 2))[0]
    assert count == len(SLOTS) == 507
    assert u64(machine, data) == 0x1160B40A0
    slots = u64(machine, descriptor + 0x20)
    for index, slot in enumerate(SLOTS):
        assert u64(machine, slots + index * 24) == text + slot
    # Stop at the real common callback entry, preserving the header populated by
    # the real allocator. Only the per-slot callback context is test-provided.
    return machine, data, text, 0x1160B40A0


def exercise(machine, data, text, target):
    preserved = [*range(0, 11), *range(14, 30)]
    for slot in SLOTS:
        machine.mem_write(data + slot, struct.pack('<Q', 0x41410000 + slot))
        for index in preserved:
            put(machine, index, 0x5000 + index)
        put(machine, 30, 0x12345678)
        machine.reg_write(reg.UC_ARM64_REG_SP, 0x6000FF000)
        machine.emu_start(text + slot, target, count=16)
        assert machine.reg_read(reg.UC_ARM64_REG_PC) == target
        assert get(machine, 13) == 0x41410000 + slot
        assert get(machine, 30) == 0x12345678
        assert machine.reg_read(reg.UC_ARM64_REG_SP) == 0x6000FF000
        for index in preserved:
            assert get(machine, index) == 0x5000 + index
    return len(SLOTS)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ipa', type=Path)
    args = parser.parse_args()
    configured = tomllib.loads((DEVICE / 'board.toml').read_text())['payload']['text_fixups']
    assert [f for f in configured if f.startswith('WeChat,')] == FIXUPS
    template = table_bytes()
    code = patched(template, FIXUPS)
    rejected = []
    for name, old in [('original', template), ('first_candidate', patched(template, [PRIOR_FIXUP]))]:
        for phase in range(0, TEMPLATE_SIZE, PAGE):
            machine, data, text, target = synthetic(old, phase)
            put(machine, 30, 0x12345678)
            try:
                machine.emu_start(text + 0xB8, target, count=16)
            except UcError:
                pass
            assert machine.reg_read(reg.UC_ARM64_REG_PC) != target
        rejected.append(name)
    cases = sum(exercise(*synthetic(code, phase)) for phase in range(0, TEMPLATE_SIZE, PAGE))
    report = dict(result='PASS', rejected_candidates=rejected, alignment_phases=4,
                  system_page_bytes=PAGE, template_bytes=TEMPLATE_SIZE,
                  slots_per_phase=len(SLOTS), synthetic_cases=cases, fixups=FIXUPS,
                  arguments_and_return_address_preserved=True, unicorn_version=unicorn.__version__)
    if args.ipa:
        image, image_uuid = check_ipa(args.ipa, template)
        for name, old in [('original', template), ('first_candidate', patched(template, [PRIOR_FIXUP]))]:
            for phase in range(0, TEMPLATE_SIZE, PAGE):
                machine, data, text, target = actual_allocator(image, old, phase)
                put(machine, 30, 0x12345678)
                try:
                    machine.emu_start(text + 0xB8, target, count=16)
                except UcError:
                    pass
                assert machine.reg_read(reg.UC_ARM64_REG_PC) != target, name
        report['rejected_using_actual_allocator'] = rejected
        report['actual_allocator_cases'] = sum(exercise(*actual_allocator(image, code, phase))
                                               for phase in range(0, TEMPLATE_SIZE, PAGE))
        report.update(ipa_uuid=image_uuid, ipa_full_table_match=True,
                      allocator_import='_vm_page_size', allocator_bytes=2 * PAGE,
                      remap_bytes=PAGE, actual_data_code_distance=PAGE)
    report['emulated_cases'] = cases + report.get('actual_allocator_cases', 0)
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
