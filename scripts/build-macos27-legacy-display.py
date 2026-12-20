#!/usr/bin/env python3
"""Bind the owned GOP backend to the original IOMobileFramebufferLegacy of the macOS 27.3 (26C5035r) fileset.

Adapted for Xiaomi Pad 7 (uke) from UniXNU-sheng/scripts/build-gop-legacy-display-27.py.
Produces build/native-legacy-display/libNativeLegacyDisplay.late.a and build-report.json with
NativeLegacyDisplay, NativeGOPPresenter, LegacyDisplayProbe, LegacyDisplaySupport27,
KeyStoreProbe, and NativeKeyStoreEvents.
"""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from kernel_target import ARCH, TRIPLE, native_arguments

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '26C5035r'
MACOS = (BUILD == '26C5035r')
if ARCH != 'arm64e' or BUILD != '26C5035r':
    raise SystemExit(f'build-macos27-legacy-display.py requires arm64e 26C5035r (got {ARCH} {BUILD}).')

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))

ABI_PATH = Path(__file__).resolve().with_name(f'legacy-display-{BUILD}.json')
abi = json.loads(ABI_PATH.read_text())
BASE = abi.get('base_slots', 272)
slide = int(abi['collection_slide'], 16)
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R, N = abi['display'], abi['request'], abi.get('notify', {})


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


PROTOTYPES = abi['prototypes']
by_slot = {slot: name for name, slot in abi['methods'].items()}
PURE_TARGET = int(abi['pure_target'], 16) if 'pure_target' in abi else slots[214][0]
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])

MACOS_CONSTANTS = (
    '#define NATIVE_LEGACY_MACOS 1\n'
    f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
    f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
    f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
    f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n"
) if MACOS else ''

header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original macOS 27.3 ({BUILD}) class, generated from {ABI_PATH.name}.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
#define NATIVE_LEGACY_BOOT_SCANOUT_REQUESTED 1
{MACOS_CONSTANTS}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 // Ported from UniXNU-sheng@09c206b (build-gop-legacy-display-27.py): GopFramebuffer 96c1834 walks
 // the pending tail queue, and the link is the request's next field, not a vtable slot.
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
(OUT / 'LegacyDisplayOffsets27.h').write_text(
    '#pragma once\n' + ''.join(f'#define UKE_DISPLAY_{key.upper()} {value}u\n' for key, value in D.items()))
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')


def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(raw):
    im = macho(raw)
    st = next(p for c, p, _ in im['commands'] if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
    out = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
        out.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
    return out


def object_vtable(raw, found, vt_name, slot_count):
    im = macho(raw)
    vt = next(va for name, va, _ in found if name == vt_name)
    entries = {}
    for segment in im['segments']:
        for sec in segment['sections']:
            if sec['va'] <= vt < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0], word)
    return [entries.get(vt + 16 + i * 8) for i in range(slot_count)]


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi['family_text']))
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    target = f'{va:#x}'
    if name in DATA:
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
        text += (f'.globl {name}\n{name}:\n bti c\n'
                 f' adrp x16, {name}.slot@PAGE\n ldr x16, [x16, {name}.slot@PAGEOFF]\n br x16\n'
                 f'.p2align 3\n{name}.slot:\n .quad {name}.original\n.p2align 2\n')
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
llvm = (Path('/usr/bin') if sys.platform.startswith('linux')
        else Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin')
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
source = ROOT / 'kits/uke/LegacyDisplayProbe.cpp'


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], native_arguments(r['arguments']), 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unknown-warning-option', '-Wno-unused-parameter',
            '-Wno-unused-but-set-variable', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


c_record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))


def compile_c(src, dst, extra=(), record=None):
    rec = c_record if record is None else json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / record).read_text().strip().rstrip(','))
    cmd, args, i = [], native_arguments(rec['arguments']), 0
    while i < len(args):
        value = args[i]
        if value == rec['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Wno-unknown-warning-option', '-Wno-unused-parameter', *extra]
    run(cmd, cwd=rec['directory'])


KITS = ROOT / 'kits/uke'
adreno_enabled = os.environ.get('XNU_NATIVE_ADRENO', '0') == '1'
compile_cpp(source, OUT / 'LegacyDisplayProbe.o')
support = OUT / 'LegacyDisplaySupport27.cpp'
support_body = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-macos27-legacy-display.py.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("uke-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("uke-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
extern "C" {
char boot_progress_ext[8][48];
char boot_progress_ext_wide[2][112];
// native_gpu_dcvs[15] is now defined strongly by GpuPowerProbe.cpp.
}
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
'''
if not adreno_enabled:
    support_body += '''extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) {
    if(submitted)*submitted=0;
    if(retired)*retired=0;
    return false;
}
extern "C" bool native_adreno_fences_detail(uint32_t *a,uint32_t *b,uint32_t *c) {
    if(a)*a=0;
    if(b)*b=0;
    if(c)*c=0;
    return false;
}
extern "C" int native_gpu_trace_enabled(void) {return 0;}
extern "C" void native_gpu_trace_record(uint32_t,uint32_t,const uint64_t *,uint32_t) {}
extern "C" __attribute__((weak)) void sheng_gpu_power_probe(void) {}
'''
support.write_text(support_body)
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')

extra_objects = []

# Uke's source storage, display, remote processor and GPU code share these providers.
board_sources = {
    'DisplayCallTrace27.cpp': ('-I', str(OUT)),
    'DpuProbe.cpp': (),
    'NativeDisplayOptionalStubs.c': (),
    'GpuMemoryPool.cpp': (),
    'UkeSscBoot.cpp': (),
    'UkeSscPersistBoot.cpp': (),
    'UkeFastRpc.cpp': (),
    'UkeFastRpcDma.cpp': ('-I', str(ROOT / 'kits/ArmSmmu4K')),
    'BootLatencyTrace.c': (),
    'BootProcessProbe.c': (),
    'BootUiTraceProbe.c': (),
    'UkeGpuExport.c': (),
}
bsd_units = ('UkeSsc', 'UkeSscProtocol', 'UkeSscOemAssets', 'UkeSscPersist', 'UkeFastRpcCore', 'UkeFastRpcFiles')
for unit, flags in board_sources.items():
    obj = OUT / Path(unit).with_suffix('.o')
    compiler = compile_cpp if unit.endswith('.cpp') else compile_c
    compiler(KITS / unit, obj, ('-Oz', '-I', str(KITS), *flags))
    extra_objects.append(obj)
for stem in bsd_units:
    obj = OUT / f'{stem}.o'
    compile_c(KITS / f'{stem}.c', obj, ('-Oz',), 'bsd/DEVELOPMENT/kern_exec.o.json')
    extra_objects.append(obj)
eth_abi_path = Path(__file__).resolve().with_name(f'net-ether-{BUILD}.json')
ETH_OUT = OUT / 'ethernet'
ETH_OUT.mkdir(parents=True, exist_ok=True)
eth_abi = json.loads(eth_abi_path.read_text())
require(eth_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'Ethernet fixture of the same collection')
macsdk = run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
ionet = ROOT / '.cache/IONetworkingFamily-188'
if not (ionet / 'IONetworkController.h').is_file():
    subprocess.run(['git', 'clone', '-q', '--depth', '1', '--branch', 'IONetworkingFamily-188',
                    'https://github.com/apple-oss-distributions/IONetworkingFamily.git', str(ionet)], check=True)
ionet_include = ETH_OUT / 'include/IOKit'
ionet_include.mkdir(parents=True, exist_ok=True)
if not (ionet_include / 'network').exists():
    (ionet_include / 'network').symlink_to(ionet)
compile_cpp(KITS / 'ShengEthernet.cpp', ETH_OUT / 'ShengEthernet.o',
            ('-I', str(ETH_OUT / 'include'), '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers',
             f'-DSHENG_ETHERNET_CONTROLLER_SIZE={eth_abi["instance_size"]}',
             f'-DSHENG_ETHERNET_INTERFACE_SIZE={eth_abi["interface_instance_size"]}'))
eth_raw = (ETH_OUT / 'ShengEthernet.o').read_bytes()
eth_found = object_symbols(eth_raw)
eth_pure = int(eth_abi['pure_target'], 16)
eth_bindings = {n: int(v, 16) + slide for n, v in eth_abi['bindings'].items()}
family = tuple(f'{len(c)}{c}' for c in ('IONetworkController', 'IOEthernetController', 'IONetworkMedium', 'IONetworkInterface',
                                       'IOEthernetInterface', 'IOOutputQueue'))
eth_used = {n for n, _, k in eth_found if k == 1 and any(c in n for c in family)}


def family_vtable(cls, base, eth_slots_expected):
    vt = f'__ZTV{len(cls)}{cls}'
    own = (f'__ZN{len(cls)}{cls}', f'__ZNK{len(cls)}{cls}')
    entries_list = object_vtable(eth_raw, eth_found, vt, len(eth_slots_expected) + 1)
    require(all(entries_list[:len(eth_slots_expected)]) and not entries_list[len(eth_slots_expected)],
            f'{vt}: exactly the {len(eth_slots_expected)} {base} entries')
    override_slot = {}
    for i, (name, word) in enumerate(entries_list[:len(eth_slots_expected)]):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == eth_slots_expected[i][1],
                f'{vt} slot {i} ({name}) signed with the original diversity {eth_slots_expected[i][1]:#x}')
        if name.startswith(own):
            override_slot[name[len(own[0]) if name.startswith(own[0]) else len(own[1]):]] = i
        elif any(c in name for c in family):
            require(eth_slots_expected[i][0] != eth_pure, f'{vt} slot {i}: the abstract original slot is implemented')
            require(eth_bindings.setdefault(name, eth_slots_expected[i][0] + slide) == eth_slots_expected[i][0] + slide,
                    f'{vt} slot {i} ({name}) is the original entry')
        else:
            require(i < BASE, f'{vt} slot {i} ({name}) is a kernel method within the IOService slots')
    for name in sorted(eth_used - set(eth_bindings)):
        tail = next((name[len(q):] for q in (f'__ZN{len(base)}{base}', f'__ZNK{len(base)}{base}') if name.startswith(q)), None)
        if tail in override_slot:
            eth_bindings[name] = eth_slots_expected[override_slot[tail]][0] + slide
    eth_used.update(e[0] for e in entries_list[:len(eth_slots_expected)] if not e[0].startswith(own) and any(c in e[0] for c in family))
    return vt


eth_slots = [(int(t, 16), int(d, 16)) for t, d in eth_abi['slots']]
interface_slots = [(int(t, 16), int(d, 16)) for t, d in eth_abi['interface_slots']]
eth_vt = family_vtable('ShengEthernet', 'IOEthernetController', eth_slots)
interface_vt = family_vtable('ShengWifiInterface', 'IOEthernetInterface', interface_slots)
for name in sorted(eth_used - set(eth_bindings)):
    require(False, f'{name}: bound to the collection')
eth_text, eth_addresses = '.text\n.p2align 2\n', ''
for name in sorted(eth_used):
    va = eth_bindings[name]
    if name.endswith(('10gMetaClassE', '9metaClassE', '10superClassE')) or name.startswith('__ZTV'):
        eth_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        eth_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        eth_text += (f'.globl {name}\n{name}:\n bti c\n'
                     f' adrp x16, {name}.slot@PAGE\n ldr x16, [x16, {name}.slot@PAGEOFF]\n br x16\n'
                     f'.p2align 3\n{name}.slot:\n .quad {name}.original\n.p2align 2\n')
(ETH_OUT / 'eth-bindings.S').write_text(eth_text)
(ETH_OUT / 'eth-addresses.S').write_text(eth_addresses)
for stem in ('eth-bindings', 'eth-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', ETH_OUT / (stem + '.S'), '-o', ETH_OUT / (stem + '.o')])
eth_late = ETH_OUT / 'ShengEthernet.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_ShengEthernet.cpp',
     ETH_OUT / 'ShengEthernet.o', eth_late])
extra_objects += [eth_late, ETH_OUT / 'eth-bindings.o', ETH_OUT / 'eth-addresses.o']
print(f'Ethernet: {len(eth_used)} original bindings, {eth_vt} matches the original {len(eth_slots)} diversities, '
      f'{interface_vt} the {len(interface_slots)} of IOEthernetInterface')

if adreno_enabled:
    adreno_inc = tuple(x for d in (
        'drivers/Adreno740', 'kits/ArmSmmu4K', 'kits/AdrenoFirmware', 'kits/AdrenoPM4',
        'kits/Sm7675Platform', 'kits/uke', 'build/sheng-gmu', 'build/sheng-gpu-smmu', 'build/adreno740/include',
    ) for x in ('-I', str(ROOT / d)))
    compile_cpp(KITS / 'GpuPowerProbe.cpp', OUT / 'GpuPowerProbe.o', adreno_inc)
    extra_objects.append(OUT / 'GpuPowerProbe.o')
if (KITS / 'CpuFreqProbe.cpp').is_file():
    compile_cpp(KITS / 'CpuFreqProbe.cpp', OUT / 'CpuFreqProbe.o', ('-I', str(KITS)))
    extra_objects.append(OUT / 'CpuFreqProbe.o')
    print('CpuFreq(SM7675/EPSS): compiled CpuFreqProbe.cpp')

# NativeHidInput (IOHIDDevice on 26C5035r) + uke SM7675 Novatek NT36532 touchscreen (GENI SPI + TouchProbe).
hid_abi_path = Path(__file__).resolve().with_name(f'hid-device-{BUILD}.json')
if hid_abi_path.is_file():
    HID_OUT = OUT / 'hid-touch'
    HID_OUT.mkdir(parents=True, exist_ok=True)
    hid_abi = json.loads(hid_abi_path.read_text())
    require(hid_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'HID fixture of the same collection')
    hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
    hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == slots[214][0]}
    iohid_candidates = [
        ROOT / 'refer/IOHIDFamily',
        ROOT / '.cache/IOHIDFamily',
    ]
    iohid = next((p for p in iohid_candidates if (p / 'IOHIDFamily/IOHIDDevice.h').is_file()), None)
    if iohid is None:
        iohid = ROOT / '.cache/IOHIDFamily'
        subprocess.run(['git', 'clone', '-q', '--depth', '1',
                        'https://github.com/apple-oss-distributions/IOHIDFamily.git', str(iohid)], check=True)
    hid_inc = HID_OUT / 'include'
    for src_sub, dst_sub in ((iohid / 'IOHIDFamily', 'IOKit/hid'),
                             (iohid / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
        dst_dir = hid_inc / dst_sub
        dst_dir.mkdir(parents=True, exist_ok=True)
        for hdr in sorted(src_sub.glob('*.h')):
            target_hdr = dst_dir / hdr.name
            if not target_hdr.exists():
                target_hdr.symlink_to(hdr)
    if not (Path(macsdk) / 'System/Library/Frameworks/Kernel.framework/Headers/IOKit/graphics/IOGraphicsTypes.h').is_file():
        gfx_dir = hid_inc / 'IOKit/graphics'
        gfx_dir.mkdir(parents=True, exist_ok=True)
        (gfx_dir / 'IOGraphicsTypes.h').write_text(
            '#pragma once\n#include <IOKit/IOTypes.h>\n'
            'typedef struct IOGPoint { SInt16 x; SInt16 y; } IOGPoint;\n'
            'typedef struct IOGSize { SInt16 width; SInt16 height; } IOGSize;\n'
            'typedef struct IOGBounds { SInt16 minx; SInt16 maxx; SInt16 miny; SInt16 maxy; } IOGBounds;\n'
        )
    if not (Path(macsdk) / 'System/Library/Frameworks/Kernel.framework/Headers/HIDDriverKit/IOHIDDevice.h').is_file():
        hdk_dir = hid_inc / 'HIDDriverKit'
        hdk_dir.mkdir(parents=True, exist_ok=True)
        for hdr_name in ('IOHIDDeviceTypes.h', 'IOHIDKeys.h', 'IOHIDUsageTables.h'):
            src_hdr = iohid / 'IOHIDFamily' / hdr_name
            dst_hdr = hdk_dir / hdr_name
            if src_hdr.is_file() and not dst_hdr.exists():
                dst_hdr.symlink_to(src_hdr)
        import shutil as _shutil
        # A portable Linux IIG install may include the generated HID interface
        # next to bin/. Keep both files paired with the configured generator.
        iig = os.environ.get('IIG')
        pac = Path(iig).parent.parent if iig else None
        if sys.platform.startswith('linux') and pac and all((pac / n).is_file() for n in ('IOHIDDevice.h', 'IOHIDDevice.iig.cpp')):
            _shutil.copy2(pac / 'IOHIDDevice.h', hdk_dir / 'IOHIDDevice.h')
            _shutil.copy2(pac / 'IOHIDDevice.iig.cpp', HID_OUT / 'IOHIDDevice.iig.cpp')
        else:
            iig_bin = iig or 'iig'
            iig_cmd = [iig_bin] if iig else ['xcrun', 'iig']
            run(iig_cmd + ['--def', iohid / 'HIDDriverKit/IOHIDDevice.iig',
                 '--header', hdk_dir / 'IOHIDDevice.h', '--impl', HID_OUT / 'IOHIDDevice.iig.cpp'])
        hdk_lines = (hdk_dir / 'IOHIDDevice.h').read_text().splitlines()
        import re as _re
        in_args = False
        for li, line in enumerate(hdk_lines):
            if line.startswith('#define ') and '_Args' in line:
                in_args = True
            if in_args:
                hdk_lines[li] = _re.sub(r'\s*=\s*[^,)\\]+', '', line)
                if not line.rstrip().endswith('\\'):
                    in_args = False
        (hdk_dir / 'IOHIDDevice.h').write_text('\n'.join(hdk_lines) + '\n')
    dev_root = Path(os.environ.get('UNIXNU_DEVICE', '')) if os.environ.get('UNIXNU_DEVICE') else None
    hid_cpp = next(p for p in (
        ROOT / 'drivers/ShengHidInput/NativeHidInput.cpp',
        (dev_root / 'drivers/ShengHidInput/NativeHidInput.cpp') if dev_root else Path('/nonexistent'),
    ) if p.is_file())
    compile_cpp(hid_cpp, HID_OUT / 'NativeHidInput.o',
                ('-I', str(hid_inc), '-idirafter', f'{macsdk}/usr/include',
                 '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers',
                 '-DNATIVE_HID_SOURCE_API=1', '-Wno-unused-private-field', '-Wno-deprecated-declarations'))
    kb_enabled = (KITS / 'KeyboardCover.cpp').is_file() and (KITS / 'KeyboardProbe.cpp').is_file()
    hid_objects = [HID_OUT / 'NativeHidInput.o']
    hid_late_objects = []
    for stem in ['UkeMotionHid'] + (['KeyboardCover'] if kb_enabled else []):
        obj = HID_OUT / f'{stem}.o'
        late_obj = HID_OUT / f'{stem}.late.o'
        compile_cpp(KITS / f'{stem}.cpp', obj,
                    ('-Oz', '-I', str(hid_inc), '-I', str(KITS), '-idirafter', f'{macsdk}/usr/include',
                     '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers',
                     '-DXNU_TARGET_OS_OSX=1', '-DNATIVE_HID_SOURCE_API=1',
                     '-Wno-unused-private-field', '-Wno-deprecated-declarations'))
        run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
             f'--globalize-symbol=__GLOBAL__sub_I_{stem}.cpp', obj, late_obj])
        hid_objects.append(obj)
        hid_late_objects.append(late_obj)
    hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
    by_div = {}
    for idx, (_, div) in enumerate(hid_slots):
        by_div.setdefault(div, []).append(idx)
    hid_vtables_all = []
    slot_of = {}
    hid_undefined = set()
    for hid_obj in hid_objects:
        hid_raw = hid_obj.read_bytes()
        hid_found = object_symbols(hid_raw)
        obj_vtables = [n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]
        hid_vtables_all.extend(obj_vtables)
        for vt_name in obj_vtables:
            for idx, entry in enumerate(object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))):
                if entry and '11IOHIDDevice' in entry[0]:
                    require(slot_of.setdefault(entry[0], idx) == idx, f'{entry[0]}: one slot in every owned vtable')
        hid_undefined.update(n for n, _, k in hid_found if k == 1 and '11IOHIDDevice' in n)
    for name in sorted(hid_undefined - set(hid_bindings)):
        if name in slot_of:
            slot = slot_of[name]
        else:
            matches = by_div.get(discriminator(name[1:]), [])
            require(len(matches) == 1, f'{name}: one original IOHIDDevice slot with its discriminator')
            slot = matches[0]
        require(slot not in hid_pure, f'{name}: not an abstract original slot')
        hid_bindings[name] = hid_slots[slot][0] + slide
    for hid_obj in hid_objects:
        hid_raw = hid_obj.read_bytes()
        hid_found = object_symbols(hid_raw)
        for vt_name in [n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]:
            entries = object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))
            require(all(entries), f'{vt_name}: at least the {len(hid_slots)} IOHIDDevice entries')
            for idx, (name, word) in enumerate(entries):
                require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hid_slots[idx][1],
                        f'{vt_name} slot {idx} ({name}) signed with the original diversity {hid_slots[idx][1]:#x}')
                if '11IOHIDDevice' in name:
                    require(hid_bindings.get(name) == hid_slots[idx][0] + slide,
                            f'{vt_name} slot {idx} ({name}) is the original entry')
    hid_vtables = hid_vtables_all
    HID_DATA = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
    hid_text, hid_addresses = '.text\n.p2align 2\n', ''
    for name, va in sorted(hid_bindings.items()):
        if name in HID_DATA:
            hid_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            hid_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            hid_text += (f'.globl {name}\n{name}:\n bti c\n'
                         f' adrp x16, {name}.slot@PAGE\n ldr x16, [x16, {name}.slot@PAGEOFF]\n br x16\n'
                         f'.p2align 3\n{name}.slot:\n .quad {name}.original\n.p2align 2\n')
    (HID_OUT / 'hid-bindings.S').write_text(hid_text)
    (HID_OUT / 'hid-addresses.S').write_text(hid_addresses)
    for stem in ('hid-bindings', 'hid-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', HID_OUT / (stem + '.S'), '-o', HID_OUT / (stem + '.o')])
    hid_late = HID_OUT / 'NativeHidInput.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp',
         HID_OUT / 'NativeHidInput.o', hid_late])
    compile_cpp(KITS / 'HidInputProbe.cpp', HID_OUT / 'HidInputProbe.o')
    # uke SM7675 Novatek NT36532 touch panel (GENI SPI + NvtProtocol + NvtTouchCore + NvtFirmware).
    nvt_dir = next(p for p in (
        ROOT / 'drivers/NativeNovatekTouch',
        (dev_root / 'drivers/NativeNovatekTouch') if dev_root else Path('/nonexistent'),
        ROOT / 'drivers/ShengNovatekTouch',
    ) if (p / 'NvtTouchCore.c').is_file())
    spi_dir = ROOT / 'drivers/QcomGeniSpi'
    # The shared frame ABI is vendored with the device package so this macOS
    # build does not depend on selecting the iPadOS-only FocusPenPro driver.
    require((KITS / 'UkePenFrames.h').is_file(), 'package/UkePenFrames.h is required by the touch HID bridge')
    run(['python3', ROOT / 'scripts/gen-touch-firmware.py'])
    compile_cpp(KITS / 'TouchProbe.cpp', HID_OUT / 'TouchProbe.o',
                ('-I', str(spi_dir), '-I', str(nvt_dir), '-I', str(KITS)))
    for c_src, c_name in ((spi_dir / 'GeniSpi.c', 'GeniSpi.o'),
                          (nvt_dir / 'NvtProtocol.c', 'NvtProtocol.o'),
                          (nvt_dir / 'NvtTouchCore.c', 'NvtTouchCore.o'),
                          (ROOT / 'build/native-touch/NvtFirmware.c', 'NvtFirmware.o')):
        compile_c(c_src, HID_OUT / c_name, ('-I', str(spi_dir), '-I', str(nvt_dir)))
    extra_objects += [
        hid_late, *hid_late_objects, HID_OUT / 'hid-bindings.o', HID_OUT / 'hid-addresses.o', HID_OUT / 'HidInputProbe.o',
        HID_OUT / 'TouchProbe.o', HID_OUT / 'GeniSpi.o', HID_OUT / 'NvtProtocol.o',
        HID_OUT / 'NvtTouchCore.o', HID_OUT / 'NvtFirmware.o',
    ]
    if kb_enabled:
        kb_remoteproc = ROOT / 'kits/Sm7675Platform/remoteproc'
        if not kb_remoteproc.is_dir():
            kb_remoteproc = Path(KITS).resolve().parent / 'kits/Sm7675Platform/remoteproc'
        compile_cpp(KITS / 'KeyboardProbe.cpp', HID_OUT / 'KeyboardProbe.o',
                    ('-I', str(kb_remoteproc), '-I', str(KITS), '-DXNU_TARGET_OS_OSX=1'))
        # GeniI2c.o is already linked via libQcomDwc3.a; only compile Wn8030.c here to avoid duplicate symbols.
        compile_c(KITS / 'Wn8030.c', HID_OUT / 'Wn8030.o', ('-I', str(KITS),))
        kb_fw_candidates = [
            ROOT / '.cache/firmware/nanosic/MCU_Upgrade.bin',
        ]
        kb_fw_bin = next((p for p in kb_fw_candidates if p.is_file()), None)
        kb_fw_bytes = kb_fw_bin.read_bytes() if kb_fw_bin else b''
        kb_fw_c = HID_OUT / 'KeyboardFirmware.c'
        if kb_fw_bytes:
            hex_rows = [', '.join(f'0x{b:02x}' for b in kb_fw_bytes[i:i + 16]) for i in range(0, len(kb_fw_bytes), 16)]
            kb_fw_c.write_text(
                '#include <stdint.h>\n'
                '__attribute__((section("__DATA_CONST,__const")))\n'
                f'const uint8_t native_keyboard_firmware[{len(kb_fw_bytes)}] = {{\n  ' + ',\n  '.join(hex_rows) + '\n};\n'
                '__attribute__((section("__DATA_CONST,__const")))\n'
                f'const uint32_t native_keyboard_firmware_size = {len(kb_fw_bytes)}u;\n'
            )
        else:
            kb_fw_c.write_text(
                '#include <stdint.h>\n'
                '__attribute__((section("__DATA_CONST,__const")))\n'
                'const uint8_t native_keyboard_firmware[1] = {0};\n'
                '__attribute__((section("__DATA_CONST,__const")))\n'
                'const uint32_t native_keyboard_firmware_size = 0u;\n'
            )
        compile_c(kb_fw_c, HID_OUT / 'KeyboardFirmware.o')
        kb_auth_objs = []
        if (KITS / 'UkeKeyboardAuth.cpp').is_file() and (KITS / 'KeyboardAuthFirmware.json').is_file():
            import importlib.util as _ilu
            kb_dev = Path(KITS).resolve().parent
            ka_path = kb_dev / 'scripts/keyboard-auth-assets.py'
            auth_c = HID_OUT / 'UkeKeyboardAuthFirmware.c'
            if ka_path.is_file() and (kb_dev / '.cache/firmware/devauth/devauth.mdt').is_file():
                _spec = _ilu.spec_from_file_location('keyboard_auth_assets', str(ka_path))
                _ka = _ilu.module_from_spec(_spec)
                _spec.loader.exec_module(_ka)
                _info = _ka.generate(kb_dev, auth_c)
                print(f'KeyboardAuth(QTEE/devauth): staged {_info["bytes"]} B (mdt {_info["mdt_bytes"]} B, sha256 {_info["sha256"][:16]})')
            else:
                auth_c.write_text('#include <stdint.h>\nconst uint32_t uke_devauth_mdt_size = 0;\nconst uint32_t uke_devauth_image_size = 0;\nconst uint8_t uke_devauth_image[1] __attribute__((section("__DATA_CONST,__const"))) = {0};\n')
            compile_c(auth_c, HID_OUT / 'UkeKeyboardAuthFirmware.o')
            compile_cpp(KITS / 'UkeKeyboardAuth.cpp', HID_OUT / 'UkeKeyboardAuth.o',
                        ('-I', str(kb_remoteproc), '-I', str(KITS)))
            kb_auth_objs = [HID_OUT / 'UkeKeyboardAuthFirmware.o', HID_OUT / 'UkeKeyboardAuth.o']
        extra_objects += [
            HID_OUT / 'KeyboardProbe.o',
            HID_OUT / 'Wn8030.o', HID_OUT / 'KeyboardFirmware.o', *kb_auth_objs,
        ]
        print(f'Keyboard(WN8030/I2C): compiled KeyboardCover, KeyboardProbe, Wn8030, firmware={len(kb_fw_bytes)} B, auth={len(kb_auth_objs)} objs')
    print(f'HID+Touch: {len(hid_bindings)} IOHIDDevice bindings, vtables {hid_vtables} match {BUILD} diversities')

# SM7675 ADSP + Battery + Charging + PMIC GLINK / UCSI (reads ADSP firmware from modem_a over UFS).
remoteproc = ROOT / 'kits/Sm7675Platform/remoteproc'
# The tree links only the kits its catalog knows (Sm8550Platform here); the SM7675 remoteproc kit is a
# directory of the device repository, reachable through the kits/uke symlink (-> <device>/package).
if not remoteproc.is_dir():
    device_kit = Path(KITS).resolve().parent / 'kits/Sm7675Platform/remoteproc'   # kits/uke -> <device>/package
    if device_kit.is_dir():
        remoteproc = device_kit
if (KITS / 'AdspProbe.cpp').is_file() and (remoteproc / 'Sm7675RemoteProc.cpp').is_file():
    BATT_OUT = OUT / 'adsp-battery'
    BATT_OUT.mkdir(exist_ok=True)
    # ShengBattery.cpp includes drivers/QcomDwc3/QcomUcsi.h. The tree links only the kits its catalog knows,
    # so the USB driver's directory is resolved the same way the SM7675 kit is: tree first, device second.
    device_root = Path(KITS).resolve().parent
    usb_drivers = ROOT / 'drivers/QcomDwc3'
    if not (usb_drivers / 'QcomUcsi.h').is_file():
        usb_drivers = device_root / 'drivers/QcomDwc3'
    rp_inc = ('-I', str(remoteproc), '-I', str(KITS), '-I', str(usb_drivers))
    compile_cpp(remoteproc / 'Sm7675RemoteProc.cpp', BATT_OUT / 'Sm7675RemoteProc.o', rp_inc)
    compile_cpp(remoteproc / 'Sm7675Scm.cpp', BATT_OUT / 'Sm7675Scm.o', rp_inc)
    compile_cpp(KITS / 'AdspProbe.cpp', BATT_OUT / 'AdspProbe.o', rp_inc)
    compile_cpp(KITS / 'BatteryProbe.cpp', BATT_OUT / 'BatteryProbe.o', rp_inc)
    compile_cpp(KITS / 'ShengBattery.cpp', BATT_OUT / 'ShengBattery.o',
                (*rp_inc, '-I', str(usb_drivers), '-I', str(ROOT / 'drivers/GopFramebuffer')))
    battery_late = BATT_OUT / 'ShengBattery.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_ShengBattery.cpp',
         BATT_OUT / 'ShengBattery.o', battery_late])
    extra_objects += [
        BATT_OUT / 'Sm7675RemoteProc.o', BATT_OUT / 'Sm7675Scm.o',
        BATT_OUT / 'AdspProbe.o', BATT_OUT / 'BatteryProbe.o', battery_late,
    ]
    for stem in ('ShengGpr', 'ShengAudioReach', 'ShengBattmgr', 'ShengChargeAuth', 'ShengQrtr'):
        compile_c(KITS / (stem + '.c'), BATT_OUT / (stem + '.o'), rp_inc)
        extra_objects.append(BATT_OUT / (stem + '.o'))
    if (KITS / 'UkeAudioProbe.cpp').is_file():
        compile_cpp(KITS / 'UkeAudioProbe.cpp', BATT_OUT / 'UkeAudioProbe.o', ('-Oz', *rp_inc))
        extra_objects.append(BATT_OUT / 'UkeAudioProbe.o')
    if (KITS / 'ShengAudioService.cpp').is_file():
        compile_cpp(KITS / 'ShengAudioService.cpp', BATT_OUT / 'ShengAudioService.o', ('-Oz', '-DXNU_TARGET_OS_OSX=1', *rp_inc))
        audio_svc_late = BATT_OUT / 'ShengAudioService.late.o'
        run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
             '--globalize-symbol=__GLOBAL__sub_I_ShengAudioService.cpp',
             BATT_OUT / 'ShengAudioService.o', audio_svc_late])
        extra_objects.append(audio_svc_late)
    # QcomRpmh.c uses sm7675_rp_* namespaced symbols so it never collides with libQcomDwc3.a's 8-arg QcomRpmh.o.
    for stem in ('QcomMdt', 'QcomSmem', 'QcomSmp2p', 'QcomGlink', 'QcomQmp', 'QcomRpmh', 'QcomQrtr', 'FatVolume'):
        compile_c(remoteproc / (stem + '.c'), BATT_OUT / (stem + '.o'), rp_inc)
        extra_objects.append(BATT_OUT / (stem + '.o'))
    compile_c(KITS / 'AdspFirmware.c', BATT_OUT / 'AdspFirmware.o',
              (*rp_inc, '-I', str(ROOT / 'drivers/Ath12kWifi/include')), record='bsd/DEVELOPMENT/kern_exec.o.json')
    extra_objects.append(BATT_OUT / 'AdspFirmware.o')
    print('ADSP+Battery+PMIC-GLINK: compiled Sm7675 remoteproc, AdspProbe, ShengBattery, ShengBattmgr, AdspFirmware')

# SM7675 WCN6750 / WPSS / ath11k Wi-Fi (reads WPSS/regdb/bdf firmware from modem_a over UFS).
qmi_module = ROOT / 'drivers/Ath12kWifi'
if (KITS / 'WifiProbe.cpp').is_file() and (qmi_module / 'tools/stage-wcn6750-qmi.py').is_file():
    WIFI_OUT = OUT / 'wcn6750-wifi'
    WIFI_OUT.mkdir(exist_ok=True)
    wifi_inc = ('-I', str(remoteproc), '-I', str(KITS), '-I', str(ROOT / 'kits/ArmSmmu4K'), '-I', str(qmi_module / 'include'))
    compile_cpp(KITS / 'WifiAth11k.cpp', WIFI_OUT / 'WifiAth11k.o', wifi_inc)
    compile_cpp(KITS / 'WifiProbe.cpp', WIFI_OUT / 'WifiProbe.o', wifi_inc)
    compile_cpp(KITS / 'WifiNet.cpp', WIFI_OUT / 'WifiNet.o', wifi_inc)
    wifi_net_late = WIFI_OUT / 'WifiNet.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_WifiNet.cpp',
         WIFI_OUT / 'WifiNet.o', wifi_net_late])
    extra_objects += [WIFI_OUT / 'WifiAth11k.o', WIFI_OUT / 'WifiProbe.o', wifi_net_late]
    for stem in ('WifiQrtr', 'WifiQmiSupport'):
        compile_c(KITS / (stem + '.c'), WIFI_OUT / (stem + '.o'), wifi_inc, record='bsd/DEVELOPMENT/kern_exec.o.json')
        extra_objects.append(WIFI_OUT / (stem + '.o'))
    ath11k_output = OUT / 'ath11k-wifi'
    ath11k_lines = run(['python3', str(ROOT / 'scripts/build-ath11k-wifi.py'), str(qmi_module), str(ath11k_output), '--target', TRIPLE], text=True)
    ath11k_objects = [Path(line[4:]) for line in ath11k_lines.splitlines() if line.startswith('OBJ ')]
    if not ath11k_objects:
        ath11k_objects = sorted(ath11k_output.glob('*.o'))
    require(len(ath11k_objects) > 90, f'ath11k stack objects present ({len(ath11k_objects)})')
    qmi_output = OUT / 'wcn6750-qmi'
    qmi_lines = run(['python3', str(ROOT / 'scripts/build-wcn6750-qmi.py'), str(qmi_module), str(qmi_output), '--target', TRIPLE], text=True)
    qmi_objects = [Path(line[4:]) for line in qmi_lines.splitlines() if line.startswith('OBJ ')]
    require(len(qmi_objects) == 2, f'Both WCN6750 QMI objects present ({len(qmi_objects)})')
    extra_objects += qmi_objects + ath11k_objects
    print(f'WiFi(WCN6750/ath11k): compiled WifiProbe, WifiAth11k, WifiNet, {len(ath11k_objects)} ath11k + {len(qmi_objects)} QMI objects')

# build-qca-bluetooth.py owns the UART, controller and Bluetooth front end.

# Panel backlight (two KTZ8866 I2C drivers, late-registered as AppleARMBacklight) and PMIC physical buttons.
if (KITS / 'AppleARMBacklight.cpp').is_file() and (KITS / 'BacklightProbe.cpp').is_file():
    BL_OUT = OUT / 'backlight'
    BL_OUT.mkdir(exist_ok=True)
    compile_cpp(KITS / 'BacklightProbe.cpp', BL_OUT / 'BacklightProbe.o', ('-I', str(KITS)))
    compile_cpp(KITS / 'AppleARMBacklight.cpp', BL_OUT / 'AppleARMBacklight.o', ('-Oz', '-I', str(KITS)))
    bl_late = BL_OUT / 'AppleARMBacklight.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_AppleARMBacklight.cpp',
         BL_OUT / 'AppleARMBacklight.o', bl_late])
    extra_objects += [BL_OUT / 'BacklightProbe.o', bl_late]
    print('Backlight(KTZ8866/AppleARMBacklight): compiled BacklightProbe + late AppleARMBacklight')

if (KITS / 'ButtonProbe.cpp').is_file():
    BTN_OUT = OUT / 'buttons'
    BTN_OUT.mkdir(exist_ok=True)
    compile_cpp(KITS / 'ButtonProbe.cpp', BTN_OUT / 'ButtonProbe.o', ('-Oz', '-I', str(KITS)))
    extra_objects.append(BTN_OUT / 'ButtonProbe.o')
    print('Buttons(SPMI/PDC): compiled ButtonProbe')

# Platform sleep & lid wake coordinator (UkeSleep.cpp -> ArmCpuSleep.h + ButtonProbe + KeyboardProbe + Backlight).
if (KITS / 'UkeSleep.cpp').is_file():
    SLEEP_OUT = OUT / 'sleep'
    SLEEP_OUT.mkdir(exist_ok=True)
    armcpu_inc = ROOT / 'drivers/ArmCpu'
    if not (armcpu_inc / 'ArmCpuSleep.h').is_file():
        armcpu_inc = KITS.resolve().parent / 'drivers/ArmCpu'
    compile_cpp(KITS / 'UkeSleep.cpp', SLEEP_OUT / 'UkeSleep.o', ('-Oz', '-I', str(KITS), '-I', str(armcpu_inc)))
    extra_objects.append(SLEEP_OUT / 'UkeSleep.o')
    print('Sleep(UkeSleep): compiled UkeSleep')

# SM7675 TSENS v2 thermal sensor probe + AppleSMCSensorDispatcher (mTPL) thermal pressure level.
if (KITS / 'ThermalProbe.cpp').is_file():
    THM_OUT = OUT / 'thermal'
    THM_OUT.mkdir(exist_ok=True)
    compile_cpp(KITS / 'ThermalProbe.cpp', THM_OUT / 'ThermalProbe.o', ('-Oz', '-I', str(KITS)))
    extra_objects.append(THM_OUT / 'ThermalProbe.o')
    if (KITS / 'ThermalLevel.cpp').is_file():
        compile_cpp(KITS / 'ThermalLevel.cpp', THM_OUT / 'ThermalLevel.o', ('-Oz', '-I', str(KITS)))
        thm_late = THM_OUT / 'ThermalLevel.late.o'
        run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
             '--globalize-symbol=__GLOBAL__sub_I_ThermalLevel.cpp',
             THM_OUT / 'ThermalLevel.o', thm_late])
        extra_objects.append(thm_late)
    print('Thermal(SM7675/TSENS): compiled ThermalProbe + late ThermalLevel')

# Opt-in MinimalAppleACM skeleton (strictly disabled unless uke-minimal-acm=1|2 or acm=1|2).
acm_dir = KITS / 'minimal-appleacm'
if (acm_dir / 'MinimalAppleACM.cpp').is_file() and (acm_dir / 'MinimalAppleACMProbe.cpp').is_file():
    ACM_OUT = OUT / 'minimal-appleacm'
    ACM_OUT.mkdir(exist_ok=True)
    acm_inc = ('-Oz', '-I', str(KITS), '-I', str(acm_dir))
    compile_cpp(acm_dir / 'MinimalAppleACMProbe.cpp', ACM_OUT / 'MinimalAppleACMProbe.o', acm_inc)
    compile_c(acm_dir / 'MinimalAppleACMRegistry.c', ACM_OUT / 'MinimalAppleACMRegistry.o', ('-Oz', '-I', str(acm_dir)))
    compile_cpp(acm_dir / 'MinimalAppleACM.cpp', ACM_OUT / 'MinimalAppleACM.o', acm_inc)
    acm_late = ACM_OUT / 'MinimalAppleACM.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_MinimalAppleACM.cpp',
         ACM_OUT / 'MinimalAppleACM.o', acm_late])
    extra_objects += [ACM_OUT / 'MinimalAppleACMProbe.o', ACM_OUT / 'MinimalAppleACMRegistry.o', acm_late]
    print('MinimalAppleACM: compiled MinimalAppleACMProbe + Registry + late MinimalAppleACM')

# Opt-in MinimalAppleSEP companion vault & AKS audit bridge (strictly disabled unless sep=1|2|3).
sep_dir = KITS / 'minimal-applesep'
if (sep_dir / 'MinimalAppleSEP.cpp').is_file() and (sep_dir / 'MinimalAppleSEPProbe.cpp').is_file():
    SEP_OUT = OUT / 'minimal-applesep'
    SEP_OUT.mkdir(exist_ok=True)
    sep_inc = ('-Oz', '-I', str(KITS), '-I', str(sep_dir), '-I', str(remoteproc))
    sep_bridge = sep_dir / 'uke/MinimalAppleSEPUkeBridge.cpp'
    sep_reg_flags = ('-Oz', '-I', str(sep_dir), '-DMINIMAL_SEP_HAVE_PLATFORM_BRIDGE=1', '-DMINIMAL_SEP_HAVE_QTEE_BRIDGE=1') if sep_bridge.is_file() else ('-Oz', '-I', str(sep_dir))
    compile_cpp(sep_dir / 'MinimalAppleSEPProbe.cpp', SEP_OUT / 'MinimalAppleSEPProbe.o', sep_inc)
    compile_c(sep_dir / 'MinimalAppleSEPRegistry.c', SEP_OUT / 'MinimalAppleSEPRegistry.o', sep_reg_flags)
    compile_cpp(sep_dir / 'MinimalAppleSEP.cpp', SEP_OUT / 'MinimalAppleSEP.o', sep_inc)
    sep_late = SEP_OUT / 'MinimalAppleSEP.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_MinimalAppleSEP.cpp',
         SEP_OUT / 'MinimalAppleSEP.o', sep_late])
    extra_objects += [SEP_OUT / 'MinimalAppleSEPProbe.o', SEP_OUT / 'MinimalAppleSEPRegistry.o', sep_late]
    if sep_bridge.is_file():
        compile_cpp(sep_bridge, SEP_OUT / 'MinimalAppleSEPUkeBridge.o', sep_inc)
        extra_objects.append(SEP_OUT / 'MinimalAppleSEPUkeBridge.o')
    print('MinimalAppleSEP: compiled MinimalAppleSEPProbe + Registry + late MinimalAppleSEP + UkeBridge')

# SM7675 Iris 3.0 VPU (QcomIris + Sm7675VideoCc + Sm8550AppsSmmu + UkeVideoProbe + VideoToolboxProbe + VtParavirt).
iris_dir = ROOT / 'drivers/QcomIris'
if not (iris_dir / 'src/IrisCore.c').is_file():
    iris_dir = KITS.resolve().parent / 'drivers/QcomIris'
video_fw = ROOT / '.cache/firmware/uke-video-4.0.4/vpu30_2v.mbn'
if (KITS / 'UkeVideoProbe.cpp').is_file() and (iris_dir / 'src/IrisCore.c').is_file() and video_fw.is_file():
    IRIS_OUT = OUT / 'qcom-iris'
    IRIS_OUT.mkdir(exist_ok=True)
    iris_linux = iris_dir / 'deps/linux/drivers/media/platform/qcom/iris'
    require((iris_linux / 'iris_vpu_buffer.c').is_file(),
            f'missing {iris_linux / "iris_vpu_buffer.c"} — run drivers/QcomIris/tools/fetch-sources.py')
    iris_flags = (
        '-Oz', '-I', str(iris_dir / 'include'), '-I', str(iris_dir / 'kernel'),
        '-I', str(iris_dir / 'shim'), '-I', str(iris_linux),
        '-I', str(ROOT / 'kits/ArmSmmu4K'), '-I', str(remoteproc), '-I', str(KITS),
    )
    iris_c = [
        *sorted((iris_dir / 'src').glob('*.c')),
        iris_linux / 'iris_vpu_buffer.c',
        KITS / 'Sm7675VideoCc.c',
        KITS / 'Sm8550AppsSmmu.c',
    ]
    for src in iris_c:
        obj = IRIS_OUT / (src.stem + '.o')
        compile_c(src, obj, (*iris_flags, '-Wno-unused-parameter', '-Wno-sign-compare'))
        extra_objects.append(obj)
    for src in (KITS / 'UkeVideoProbe.cpp', KITS / 'VideoToolboxProbe.cpp',
                iris_dir / 'kernel/IrisMedia.cpp', iris_dir / 'kernel/VtHost.cpp'):
        obj = IRIS_OUT / (src.stem + '.o')
        compile_cpp(src, obj, iris_flags)
        extra_objects.append(obj)
    compile_cpp(iris_dir / 'kernel/VtParavirt.cpp', IRIS_OUT / 'VtParavirt.o', iris_flags)
    vtpv_late = IRIS_OUT / 'VtParavirt.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_VtParavirt.cpp',
         IRIS_OUT / 'VtParavirt.o', vtpv_late])
    extra_objects.append(vtpv_late)
    video_asm = IRIS_OUT / 'video-firmware.S'
    video_asm.write_text(
        '.section __UNIXNU_RO,__firmware\n.p2align 4\n'
        '.globl _uke_video_firmware, _uke_video_firmware_size\n_uke_video_firmware:\n'
        f'.incbin {json.dumps(str(video_fw))}\n'
        '_uke_video_firmware_size:\n.long . - _uke_video_firmware\n'
    )
    video_fw_obj = IRIS_OUT / 'video-firmware.o'
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', video_asm, '-o', video_fw_obj])
    extra_objects.append(video_fw_obj)
    print(f'Video(SM7675/QcomIris): compiled {len(iris_c)} C + 5 C++ + firmware ({video_fw.stat().st_size} B, sha256={sha(video_fw)[:16]})')

keystore_source = ROOT / 'kits/uke/KeyStoreProbe.cpp'
compile_cpp(keystore_source, OUT / 'KeyStoreProbe.o', ('-I', str(ROOT / 'drivers/AppleKeyStoreState')))
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     keyevents / 'NativeKeyStoreEvents.o', keyevents_late])

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop / 'NativeGOPPresenter.o', gop_late])

# Move board-driver read-only tables out of __TEXT,__const into __UNIXNU_RO,__const so native
# __TEXT and __DATA_CONST stay comfortably inside kernelcache hole budgets on 26C5035r.
for _obj in extra_objects:
    _b = bytearray(Path(_obj).read_bytes())
    if len(_b) < 32 or _b[:4] != b'\xcf\xfa\xed\xfe':
        continue
    _ncmds = struct.unpack_from('<I', _b, 16)[0]
    _off, _changed = 32, False
    for _ in range(_ncmds):
        _cmd, _cmdsize = struct.unpack_from('<II', _b, _off)
        if _cmd == 0x19:
            _nsects = struct.unpack_from('<I', _b, _off + 64)[0]
            _soff = _off + 72
            for _ in range(_nsects):
                _sname = _b[_soff:_soff + 16].split(b'\0')[0]
                _segname = _b[_soff + 16:_soff + 32].split(b'\0')[0]
                if _segname == b'__TEXT' and _sname == b'__const':
                    _b[_soff + 16:_soff + 32] = b'__UNIXNU_RO'.ljust(16, b'\0')
                    _changed = True
                _soff += 80
        _off += _cmdsize
    if _changed:
        Path(_obj).write_bytes(_b)

archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o', OUT / 'original-addresses.o',
     OUT / 'LegacyDisplayProbe.o', OUT / 'LegacyDisplaySupport27.o', gop_late,
     OUT / 'KeyStoreProbe.o', keyevents_late, *extra_objects])

sources = [*(KITS / unit for unit in board_sources), *(KITS / f'{stem}.c' for stem in bsd_units),
    KITS / 'UkeMotionHid.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
    ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
    ROOT / 'drivers/GopFramebuffer/NativeHalfCodes.h',
    ROOT / 'drivers/GopFramebuffer/NativeLatchSchedule.h',
    ROOT / 'drivers/GopFramebuffer/NativeScanReturn.h',
    ROOT / 'drivers/GopFramebuffer/NativeSnapshotPin.h',
    ROOT / 'drivers/GopFramebuffer/NativeTimedPresent.h',
    source,
    ROOT / 'scripts' / ABI_PATH.name,
    keystore_source,
    ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
    KITS / 'ShengEthernet.cpp',
    eth_abi_path,
]
if adreno_enabled:
    sources += [KITS / 'GpuPowerProbe.cpp', KITS / 'GpuPowerBoard.h']


def source_name(path):
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={source_name(p): sha(p) for p in sources if Path(p).is_file()},
    generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'],
    compiled_object_sha256=sha(obj),
    archive_sha256=sha(archive),
    bindings={n: hex(v) for n, v in bindings.items()},
    virtual_entries=len(slots),
    owned_entries=owned,
    inherited_native_entries=native,
    original_bindings='fixed-collection-addresses',
    original_instructions_modified=False,
), indent=2) + '\n')
print(f'Built the owned Legacy backend on the {BUILD} class: {len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
