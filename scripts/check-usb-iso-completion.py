#!/usr/bin/env python3
"""Replay the retained 24A446 xHCI isoch filter/action on mocked ring endpoints."""
import argparse
import ast
import json
from pathlib import Path
import struct
import sys
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
from unicorn import Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn import arm64_const as reg

DEVICE = Path(__file__).resolve().parents[1]
ORIGIN = 0xFFFFFE0000000000
FILTER = 0xA8EC1CC
ACTION = 0xA8EC534
OBJ, RING, ENDPOINT, SOURCE = 0x50000000, 0x50010000, 0x50020000, 0x50030000
STUB = 0x50040000
STACK, END = 0x60000000, 0x60010000
MD = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)


def replay(raw, core, fixture, count, event_endpoint=2, run_filter=True):
    sys.path.insert(0, str(core / 'kits/XnuPrelink'))
    from kc_image import Image
    collection = Image(raw)
    image = Image(raw, collection.entries['com.apple.driver.usb.AppleUSBXHCI'][1])
    machine = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    lo, hi = FILTER & ~4095, (ACTION + 0x1000 + 4095) & ~4095
    machine.mem_map(lo, hi - lo)
    machine.mem_write(FILTER, image.read(ORIGIN + FILTER, 0xA8ECA3C - FILTER))
    machine.mem_map(0xA922000, 0x2000)
    machine.mem_map(0x8436000, 0x1000)
    machine.mem_map(OBJ, 0x50000)
    machine.mem_map(STACK, 0x20000)
    def get(i): return machine.reg_read(getattr(reg, f'UC_ARM64_REG_X{i}'))
    def put(i, value): machine.reg_write(getattr(reg, f'UC_ARM64_REG_X{i}'), value & ((1 << 64) - 1))
    def write32(at, value): machine.mem_write(at, struct.pack('<I', value & 0xFFFFFFFF))
    def read32(at): return struct.unpack('<I', machine.mem_read(at, 4))[0]
    def write64(at, value): machine.mem_write(at, struct.pack('<Q', value))
    def ret(value=0):
        put(0, value); machine.reg_write(reg.UC_ARM64_REG_PC, get(30))
    for obj, table in [(OBJ, OBJ + 0x8000), (RING, RING + 0x8000),
                       (ENDPOINT, ENDPOINT + 0x8000), (SOURCE, SOURCE + 0x8000)]:
        write64(obj, table)
    table = RING + 0x8000
    for offset, target in [(0xC0, STUB), (0xC8, STUB + 4), (0xA0, STUB + 8)]:
        write64(table + offset, target)
    table = ENDPOINT + 0x8000
    for offset, target in [(0x80, STUB + 12), (0x88, STUB + 16), (0xD8, STUB + 20), (0xB0, STUB + 24)]:
        write64(table + offset, target)
    write64(SOURCE + 0x8000 + 0x118, STUB + 28)
    write64(0x8436A58, OBJ + 0x7000)
    write32(OBJ + 0x2B0, 1)
    write64(OBJ + 0xEC8, RING)
    write64(OBJ + 0xF68, ENDPOINT)
    write64(OBJ + 0x6C8, ENDPOINT)
    state = dict(remaining=count, dequeued=0, dispatched=0, completed=0, signals=0, ring_batches=0)
    def code(_, pc, size, unused):
        if pc == 0xA922F74: ret(0); return  # ml_at_interrupt_context
        if pc == 0xA923064: ret(1); return  # interrupt masking boundary
        if pc in (0xA922AC4, 0xA922AD4): ret(); return  # spin lock boundary
        if pc == 0xA922FD4:
            write64(get(2), 100000); ret(); return
        if pc == 0xA922FF4: ret(100); return
        if pc == 0xA923004: ret(1); return
        if pc == 0xA922B04:
            write32(get(1), read32(get(1)) | get(0)); ret(); return
        if pc == 0xA922AF4:
            write32(get(1), read32(get(1)) & get(0)); ret(); return
        if STUB <= pc < STUB + 32:
            which = (pc - STUB) // 4
            if which == 0: ret(); return
            if which == 1: ret(1); return
            if which == 2:
                n = min(read32(get(2)), state['remaining'])
                for index in range(n):
                    event = struct.pack('<4I', 0x123400, 9, 1 << 24,
                                        1 << 24 | event_endpoint << 16 | 32 << 10 | 1)
                    machine.mem_write(get(1) + index * 16, event)
                write32(get(2), n)
                state['remaining'] -= n; state['dequeued'] += n; state['ring_batches'] += 1
                ret(); return
            if which == 3: ret(1); return
            if which == 4: ret(2); return
            if which == 5:
                state['dispatched'] += 1; ret(); return
            if which == 6:
                state['completed'] += state['dispatched'] - state['completed']; ret(); return
            if which == 7:
                state['signals'] += 1; ret(); return
        instruction = next(MD.disasm(machine.mem_read(pc, 4), pc))
        if instruction.mnemonic in ('pacibsp', 'autda', 'autibsp', 'xpacd', 'bti'):
            if instruction.mnemonic == 'xpacd': pass
            machine.reg_write(reg.UC_ARM64_REG_PC, pc + 4); return
        if instruction.mnemonic == 'retab':
            machine.reg_write(reg.UC_ARM64_REG_PC, get(30)); return
        if instruction.mnemonic == 'blraa':
            first = instruction.op_str.split(',')[0].strip()
            target = get(int(first[1:])); put(30, pc + 4)
            machine.reg_write(reg.UC_ARM64_REG_PC, target); return
    machine.hook_add(UC_HOOK_CODE, code)
    def call(at):
        machine.reg_write(reg.UC_ARM64_REG_SP, STACK + 0xF000)
        put(0, OBJ); put(1, SOURCE); put(2, 0); put(30, END)
        try: machine.emu_start(at, END, count=100000)
        except UcError as error:
            raise RuntimeError(f'original xHCI replay failed at {machine.reg_read(reg.UC_ARM64_REG_PC):#x}') from error
        assert machine.reg_read(reg.UC_ARM64_REG_PC) == END
    if run_filter: call(FILTER)
    call(ACTION)
    state['flags_after'] = read32(OBJ + 0xF40)
    return state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--core', type=Path, required=True)
    parser.add_argument('--kernelcache', type=Path, required=True)
    parser.add_argument('--output', type=Path)
    a = parser.parse_args()
    fixture = json.loads((DEVICE / 'scripts/usb-xhci-24A446.json').read_text())
    assert int(fixture['slots'][286][0], 16) == ORIGIN + FILTER
    assert int(fixture['slots'][287][0], 16) == ORIGIN + ACTION
    # Check the declared signature against the original arm64e vtable diversity.
    source = a.core / '../UniXNU-uke/scripts/build-native-legacy-display-27.py'
    tree = ast.parse(source.read_text())
    function = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == 'discriminator')
    namespace = {'struct': struct}
    exec(compile(ast.Module(body=[function], type_ignores=[]), str(source), 'exec'), namespace)
    signature = '_ZN12AppleUSBXHCI26isochronousFilterInterruptEP28IOFilterInterruptEventSource'
    assert namespace['discriminator'](signature) == int(fixture['slots'][286][1], 16)
    raw = a.kernelcache.read_bytes(); results = []
    for count in (0, 1, 7, 8, 16, 32):
        old = replay(raw, a.core, fixture, count, run_filter=False)
        new = replay(raw, a.core, fixture, count, run_filter=True)
        assert old['dequeued'] == old['completed'] == 0
        assert new['remaining'] == 0 and new['completed'] == count and new['flags_after'] == 0
        results.append(dict(events=count, original_action_only=old, filter_then_action=new))
    ignored = replay(raw, a.core, fixture, 8, event_endpoint=3)
    assert ignored['dequeued'] == 8 and ignored['dispatched'] == ignored['completed'] == 0
    report = dict(passed=True, original_functions=['isochronousFilterInterrupt', 'isochronousInterrupt'],
                  original_action_only_negative_control=True, filtered_event_counts=[0, 1, 7, 8, 16, 32],
                  unrelated_endpoint_ignored=True, signature_diversity='0x6a76', results=results,
                  scope='Original 24A446 machine code; ring, endpoint and kernel helper boundaries substituted; PAC control flow modeled.',
                  hardware_playback='pending')
    if a.output: a.output.write_text(json.dumps(report, indent=2) + '\n')
    print('PASS: original xHCI filter/action, six completion batches, unrelated endpoint and action-only negative control')


if __name__ == '__main__': main()
