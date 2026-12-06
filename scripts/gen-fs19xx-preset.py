#!/usr/bin/env python3
"""Generate UkeFs19xxPreset.h from Xiaomi Pad 7 (uke) stock ODM fs19xx.fsm.

Usage:
  python3 gen-fs19xx-preset.py /path/to/fs19xx.fsm output/UkeFs19xxPreset.h
  python3 gen-fs19xx-preset.py --empty output/UkeFs19xxPreset.h
"""
import struct
import sys
from pathlib import Path


def write_empty(dst: Path):
    dst.write_text(
        '#ifndef UKE_FS19XX_PRESET_H\n'
        '#define UKE_FS19XX_PRESET_H\n'
        '#include <stdint.h>\n'
        '#define UKE_FS19XX_PRESET_PRESENT 0\n'
        'struct UkeFs19xxUnit { uint16_t ctrl; uint16_t val; };\n'
        'static const UkeFs19xxUnit kUkeFs19xxCommon[51] = {};\n'
        'static const UkeFs19xxUnit kUkeFs19xxMusic[15] = {};\n'
        'struct UkeFs19xxDevOverride { uint8_t addr; uint16_t tcoef; uint16_t val24; uint16_t val25; };\n'
        'static const UkeFs19xxDevOverride kUkeFs19xxDevs[4] = {\n'
        '  {0x34u, 258u, 0u, 0u}, {0x35u, 258u, 0u, 0u}, {0x36u, 258u, 0u, 0u}, {0x37u, 258u, 0u, 0u},\n'
        '};\n'
        '#endif\n'
    )


def parse_fsm(data: bytes):
    if len(data) < 0x2c + 4 * 0x4ac:
        raise SystemExit(f"Invalid fs19xx.fsm size: {len(data)}")
    devs = {}
    for idx in range(4):
        off = struct.unpack_from('<I', data, 0x1c + idx * 4)[0]
        sec = data[off:off + 0x4ac]
        addr = sec[0x1e]
        if not (0x34 <= addr <= 0x37):
            raise SystemExit(f"Unexpected I2C address 0x{addr:02x} in section {idx}")
        c_pos = sec.find(struct.pack('<H', 0xf0bd))
        m_pos = sec.find(struct.pack('<H', 0xf020))
        if c_pos < 0 or m_pos < 0:
            raise SystemExit(f"Could not locate preset tables in section {idx}")
        common = [struct.unpack_from('<HH', sec, c_pos + i * 4) for i in range(51)]
        music = [struct.unpack_from('<HH', sec, m_pos + i * 6) for i in range(15)]
        devs[addr] = (addr, 258, common, music)
    return [devs[a] for a in (0x34, 0x35, 0x36, 0x37)]


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    if sys.argv[1] == '--empty':
        write_empty(Path(sys.argv[2]))
        return
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    devs = parse_fsm(src.read_bytes())
    common0, music0 = devs[0][2], devs[0][3]
    lines = [
        '#ifndef UKE_FS19XX_PRESET_H',
        '#define UKE_FS19XX_PRESET_H',
        '#include <stdint.h>',
        '#define UKE_FS19XX_PRESET_PRESENT 1',
        'struct UkeFs19xxUnit { uint16_t ctrl; uint16_t val; };',
        f'static const UkeFs19xxUnit kUkeFs19xxCommon[{len(common0)}] = {{',
        '  ' + ', '.join(f'{{0x{c:04x}u,0x{v:04x}u}}' for c, v in common0),
        '};',
        f'static const UkeFs19xxUnit kUkeFs19xxMusic[{len(music0)}] = {{',
        '  ' + ', '.join(f'{{0x{c:04x}u,0x{v:04x}u}}' for c, v in music0),
        '};',
        'struct UkeFs19xxDevOverride { uint8_t addr; uint16_t tcoef; uint16_t val24; uint16_t val25; };',
        'static const UkeFs19xxDevOverride kUkeFs19xxDevs[4] = {',
    ]
    for addr, tcoef, common, _ in devs:
        lines.append(f'  {{0x{addr:02x}u, {tcoef}u, 0x{common[24][1]:04x}u, 0x{common[25][1]:04x}u}},')
    lines += ['};', '#endif', '']
    dst.write_text('\n'.join(lines))


if __name__ == '__main__':
    main()
