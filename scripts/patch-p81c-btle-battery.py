# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Let the Uke pen daemon own the P81c battery record on 24A446."""

import hashlib
from pathlib import Path
import runpy


BASE = 0x100000000
BASE_SHA256 = 'af60809592a903fac9d3e7c732f1a4401b89fdbd4f5264d83d6f0d946c55d1a1'
PUBLISH = 0x10006C53C
IOPS_SET_DETAILS = 0x1000816C4
CF_DICTIONARY_GET_VALUE = 0x100081474
CF_NUMBER_GET_VALUE = 0x1000814F4

# Executable padding between __TEXT.__unwind_info and __DATA_CONST.
PATCH = 0x1000C2F00
PATCH_END = 0x1000C4000
IDENTITY_KEYS = (
    (0x1000C9E20, 1),       # Vendor ID Source: Bluetooth SIG
    (0x1000C9E40, 0x0022),  # Vendor ID
    (0x1000C9E60, 0x5081),  # Product ID
)


def patch(data, compiler='clang'):
    if hashlib.sha256(data).hexdigest() != BASE_SHA256:
        raise ValueError('require the original 24A446 BTLEServer')
    sibling = Path(__file__).with_name('patch-p81c-bluetooth-interval.py')
    branch = runpy.run_path(str(sibling))['branch']
    offset = PUBLISH - BASE
    reserve = PATCH - BASE
    if (data[offset:offset + 4] != branch(PUBLISH, IOPS_SET_DETAILS, True)
            or any(data[reserve:PATCH_END - BASE])):
        raise ValueError('BTLEServer publication call or executable reserve differs')

    # BatteryClientService has already read and validated DIS PnP ID here.
    # The standard Battery Service reads and notifications continue normally.
    # Only the final powerd publication of this pen has a new owner.
    identity = '\n'.join(f'''
    mov x0, x20
    adrp x1, {(key & ~4095) - (PATCH & ~4095)}
    add x1, x1, #{key & 4095}
    mov w2, #{value}
    bl matchesNumber
    cbz w0, publishStock
''' for key, value in IDENTITY_KEYS)
    source = f'''
    .text
    .arch armv8.3-a
    pacibsp
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    mov x19, x0
    mov x20, x1
    {identity}
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    mov w0, #0
    retab

publishStock:
    mov x0, x19
    mov x1, x20
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    autibsp
    brk #0x753

matchesNumber:
    pacibsp
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp wzr, w2, [sp, #16]
    brk #0x751
    cbz x0, numberDone
    mov w1, #3
    add x2, sp, #16
    brk #0x752
    cbz w0, numberDone
    ldp w8, w9, [sp, #16]
    cmp w8, w9
    cset w0, eq
numberDone:
    ldp x29, x30, [sp], #32
    retab
'''
    assemble = runpy.run_path(str(Path(__file__).with_name('patch-p81c-bluetooth-profile-floor.py')))['assemble']
    code = assemble(source, compiler, PATCH, PATCH_END, (
        (0x751, CF_DICTIONARY_GET_VALUE, True),
        (0x752, CF_NUMBER_GET_VALUE, True),
        (0x753, IOPS_SET_DETAILS, False),
    ))
    result = bytearray(data)
    result[offset:offset + 4] = branch(PUBLISH, PATCH, True)
    result[reserve:reserve + len(code)] = code
    return bytes(result)


def fixups(data, compiler='clang'):
    patched = patch(data, compiler)
    end = PATCH_END - BASE
    while end > PATCH - BASE and patched[end - 4:end] == bytes(4):
        end -= 4
    offsets = [(offset, min(16, end - offset)) for offset in range(PATCH - BASE, end, 16)]
    offsets.append((PUBLISH - BASE, 4))
    if any(offset // 4096 != (offset + size - 1) // 4096 for offset, size in offsets):
        raise ValueError('BTLEServer fixup crosses a 4 KiB page')
    return [f'BTLEServer,{offset:x},{data[offset:offset + size].hex()},{patched[offset:offset + size].hex()}'
            for offset, size in offsets]
