#!/usr/bin/env python3
"""Replay the matching 24A446 VirtualAudio wired-port policy with Unicorn."""
import argparse
from pathlib import Path
import struct
import json
import tomllib
from unicorn import Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn import arm64_const as reg

UUID = '6776a3c82bff39188faa0a284018eb88'
OFFSET = 0x1213A4
BEFORE = bytes.fromhex('45d5fb976000003732d5fb97a0000034')
AFTER = bytes.fromhex('45d5fb978002003732d5fb97a0000034')
FIXUP = f'VirtualAudio,{OFFSET:x},{BEFORE.hex()},{AFTER.hex()}'


def image(path):
    data = path.read_bytes()
    assert data[:4] == bytes.fromhex('cffaedfe')
    segments = []; uuid = None; at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, at)
        if command == 0x1B:
            uuid = data[at + 8:at + 24].hex()
        if command == 0x19:
            segments.append(struct.unpack_from('<16s4Q', data, at + 8))
        at += size
    assert uuid == UUID, uuid
    assert data[OFFSET:OFFSET + len(BEFORE)] == BEFORE
    assert len(BEFORE) == len(AFTER) == 16
    return data, segments


def replay(data, segments, patched, virtual, telephony_usb, picker, feature, device_class):
    machine = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    for _, va, size, offset, count in segments:
        if not size: continue
        base = va & ~4095
        machine.mem_map(base, ((va + size + 4095) & ~4095) - base)
        if count: machine.mem_write(va, data[offset:offset + count])
    if patched: machine.mem_write(OFFSET, AFTER)
    stack = 0x10000000
    machine.mem_map(stack, 0x10000)
    end = stack + 0x100
    def get(index): return machine.reg_read(getattr(reg, f'UC_ARM64_REG_X{index}'))
    def put(index, value): machine.reg_write(getattr(reg, f'UC_ARM64_REG_X{index}'), value)
    def returned(value):
        put(0, value)
        machine.reg_write(reg.UC_ARM64_REG_PC, get(30))
    hooks = {0x168B8: virtual, 0x16874: telephony_usb, 0x73B14: picker,
             0x56023C: feature, 0x55F96C: device_class}
    def code(_, address, size, user):
        if address in hooks:
            returned(hooks[address]); return
        if address == 0x56014C:
            returned(1); return
        if address == 0x56015C:
            machine.mem_write(get(0), b'\x01'); returned(0); return
        word = struct.unpack('<I', machine.mem_read(address, 4))[0]
        if word & 0xFFFFFC00 == 0x38BFC000:  # LDAPRB: byte load; single-thread replay has no ordering peers.
            target, source = word & 31, (word >> 5) & 31
            put(target, machine.mem_read(get(source), 1)[0])
            machine.reg_write(reg.UC_ARM64_REG_PC, address + 4)
        elif word == 0xD503237F:  # PACIBSP: preserve control-flow testing without a PAC key model.
            machine.reg_write(reg.UC_ARM64_REG_PC, address + 4)
        elif word == 0xD65F0FFF:  # RETAB
            machine.reg_write(reg.UC_ARM64_REG_PC, get(30))
    machine.hook_add(UC_HOOK_CODE, code)
    results = []
    for _ in range(2):
        machine.reg_write(reg.UC_ARM64_REG_SP, stack + 0xF000)
        put(30, end)
        try:
            machine.emu_start(0x121360, end, count=10000)
        except UcError as error:
            raise RuntimeError(f"policy emulation at {machine.reg_read(reg.UC_ARM64_REG_PC):#x}") from error
        assert machine.reg_read(reg.UC_ARM64_REG_PC) == end
        results.append(get(0))
    assert results[0] == results[1], 'cached policy differs'
    return results[0]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--virtualaudio', type=Path, required=True)
    p.add_argument('--output', type=Path)
    a = p.parse_args(); data, segments = image(a.virtualaudio)
    board = tomllib.loads((Path(__file__).resolve().parents[1] / "board.toml").read_text())
    assert board["payload"]["text_fixups"].count(FIXUP) == 1
    results = []
    for virtual in (0, 1):
        for usb in (0, 1):
            for picker in (0, 1):
                for feature in (0, 1):
                    for device_class in (1, 3):
                        args = (virtual, usb, picker, feature, device_class)
                        old = replay(data, segments, False, *args)
                        new = replay(data, segments, True, *args)
                        expected = 1 if ((virtual or usb) and picker) else (feature and (device_class == 3) and (virtual or usb))
                        assert old == expected, (args, old, expected)
                        assert new == (0 if virtual else old), (args, new)
                        results.append(dict(virtual=virtual, telephony_usb=usb, picker=picker,
                                            feature=feature, device_class=device_class, original=old, repaired=new))
    result = dict(passed=True, cases=len(results), calls=len(results) * 4,
                  original_virtual_picker_true=1, repaired_virtual_picker_true=0,
                  nonvirtual_behavior_preserved=True, cached_behavior_verified=True,
                  image_uuid=UUID, fixup=FIXUP,
                  scope='Original arm64e policy, external environment queries substituted; PACIBSP/RETAB and single-thread LDAPRB modeled for emulator control flow.',
                  hardware_routing='pending', results=results)
    if a.output: a.output.write_text(json.dumps(result, indent=2) + '\n')
    print(f'PASS: {len(results)} policy cases, {len(results)*4} original/repaired and cached calls')


if __name__ == '__main__': main()
