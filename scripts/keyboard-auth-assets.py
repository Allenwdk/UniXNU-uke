#!/usr/bin/env python3
"""Reconstruct the signed ELF at its original offsets for the QTEE loader."""
import hashlib
import json
from pathlib import Path
import struct

def pack(root, manifest):
    names=manifest['files']; data={}
    for name,digest in names.items():
        if '/' in name or '\\' in name or name not in {'devauth.mdt',*(f'devauth.b{i:02}' for i in range(9))}:
            raise ValueError('unexpected TA input name')
        raw=(root/name).read_bytes()
        if not raw or hashlib.sha256(raw).hexdigest()!=digest: raise ValueError(f'TA hash mismatch: {name}')
        data[name]=raw
    mdt=data['devauth.mdt']
    if mdt[:6]!=b'\x7fELF\x02\x01':raise ValueError('expected signed ELF64 TA')
    phoff=struct.unpack_from('<Q',mdt,32)[0];ents,num=struct.unpack_from('<HH',mdt,54)
    if ents!=56 or num!=9 or phoff+ents*num>len(mdt):raise ValueError('invalid TA headers')
    image=bytearray(mdt)
    occupied=[]
    for i in range(num):
        offset=struct.unpack_from('<Q',mdt,phoff+i*ents+8)[0]
        size=struct.unpack_from('<Q',mdt,phoff+i*ents+32)[0]
        if len(data[f'devauth.b{i:02}'])!=size:raise ValueError('TA segment size mismatch')
        if offset+size>1024*1024:raise ValueError('TA segment outside bound')
        segment=data[f'devauth.b{i:02}']
        for begin,end,raw in occupied:
            lo,hi=max(begin,offset),min(end,offset+size)
            if lo<hi and raw[lo-begin:hi-begin]!=segment[lo-offset:hi-offset]:
                raise ValueError('inconsistent overlapping TA segments')
        if len(image)<offset+size:image.extend(bytes(offset+size-len(image)))
        image[offset:offset+size]=segment
        occupied.append((offset,offset+size,segment))
    return bytes(image),len(mdt)

def generate(device, output):
    manifest=json.loads((device/'package/KeyboardAuthFirmware.json').read_text())
    raw,mdt=pack(device/'.cache/firmware/devauth',manifest)
    output.write_text('#include <stdint.h>\n'+f'const uint32_t uke_devauth_mdt_size={mdt};\n'+
                      f'const uint32_t uke_devauth_image_size={len(raw)};\n'+
                      'const uint8_t uke_devauth_image[] __attribute__((section("__DATA_CONST,__const")))={'+','.join(map(str,raw))+'};\n')
    return dict(bytes=len(raw),mdt_bytes=mdt,sha256=hashlib.sha256(raw).hexdigest(),files=manifest['files'])
