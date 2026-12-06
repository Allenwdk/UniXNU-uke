#!/usr/bin/env python3
"""Bind the owned GOP backend to the original IOMobileFramebufferLegacy of the iPadOS 27 (24A446) fileset.

The class ABI (vtable targets and diversities, instance size, field offsets, original bindings) comes from the reviewed fixture
legacy-display-24A446.json. The kernel is arm64e: every vtable entry of the owned subclass must carry the diversity the original
callers authenticate with, so every original slot is declared under a name whose discriminator is that slot's diversity. Original
code is bound at its fileset address plus the collection slide; no original instruction or vtable is changed.
"""
import hashlib
import importlib.util
import os
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tomllib
from kernel_target import ARCH, IOS_VERSION, TRIPLE
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27':
    raise SystemExit('This Legacy display builder only supports arm64e iPadOS 27 (24A446).')
ROOT = Path(__file__).resolve().parents[1]
PEN = ROOT / 'drivers/NativeFocusPenPro'
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)


def load_helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
ABI_PATH = Path(__file__).resolve().with_name('legacy-display-24A446.json')
abi = json.loads(ABI_PATH.read_text())
slide = int(abi['collection_slide'], 16)
# Original functions/data have fixed collection addresses. The upstream emitter
# recomputes each N_ABS BTI/B adapter branch after placing the native segments.
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R = abi['display'], abi['request']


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


# Prototypes of the original slots the owned backend overrides or calls; every other slot is an opaque dispatch target.
PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'getFramebufferID': 'uint32_t getFramebufferID()',
    'setDisplayMode': 'IOReturn setDisplayMode(uint32_t,uint32_t)',
    'readExternalMode': 'IOReturn readExternalMode(void *,uint32_t,uint32_t,const uint64_t *,uint32_t,void *,uint32_t)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'completionClock': 'uint64_t completionClock()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    # Slot 366: swap_wait_gated calls it (this only, result logged) after a swap waited 5 s, then cancels its own queue (slot 367).
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    # Slot 316 initializes optional family state and returns void; x0 is not an IOSurface result.
    'create_default_fb_surface': 'void create_default_fb_surface()'}
by_slot = {slot: name for name, slot in abi['methods'].items()}
pure = {i for i, (t, _) in enumerate(slots) if t == slots[214][0]}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original iPadOS 27 (24A446) class, generated from {ABI_PATH.name}. Each original slot is declared
// under a name whose pointer-authentication discriminator is the original slot's diversity (the names below), so original
// callers authenticate the owned subclass's entries. Only qualified base prototypes may be called from source.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
#define NATIVE_LEGACY_BOOT_SCANOUT_REQUESTED 1
#define NATIVE_LEGACY_EXTERNAL_DISPLAY 1
#define NATIVE_LEGACY_SURFACE_ID 1
#define NATIVE_LEGACY_COMPLETION_CLOCK 1
static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
static constexpr unsigned kLegacyDigitalState={D['digital_state']}, kLegacyHpdClients={D['hpd_clients']};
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
  // Transfer the factory reference to the family; its stop path releases this field.
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 bool replaceDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *previous=nullptr,*root=nullptr;
  uint32_t oldWidth=0,oldHeight=0;
  memcpy(&previous,self+kLegacyDefaultSurface,sizeof(previous));
  memcpy(&oldWidth,self+{D['width']},sizeof(oldWidth));
  memcpy(&oldHeight,self+{D['height']},sizeof(oldHeight));
  if(previous && oldWidth==width && oldHeight==height)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  OSObject *surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  if(previous)previous->release();
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+{R['next']},sizeof(next));
  return next;
 }}
 // Tail queue: head {D['head']}, tail pointer {D['tail']}, each request's next {R['next']} and previous-link {R['prev']}; the head moves
 // to the current-swap slot {D['current']} for the original completion body.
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
for i in range(168, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
(OUT / 'LegacyDisplayOffsets27.h').write_text(
    '// Generated from the reviewed 24A446 original-class fixture.\n#pragma once\n' +
    ''.join(f'#define UKE_DISPLAY_{key.upper()} {value}u\n' for key, value in D.items()))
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
                # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(0xfffffe000a27c000, 0xfffffe000a29a000)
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
        require(i < 168 and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
# Absolute symbols get no fixup: a pointer to one is neither signed nor moved. Every original function is therefore reached through
# an owned stub in kernel text (the vtable signs and moves it like any native code), whose branch lands on the original. Data
# symbols are reached through GOT entries, which keep their absolute value.
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    target = f'{va:#x}'
    if name in DATA:
        # Reached through GOT entries: plain pointers that the emitter does not move.
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        # The absolute target lives in the other object, so the branch stays a relocation the linker resolves.
        addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
# llvm-objcopy: the Linux toolchain's LLVM on this host, Homebrew's on macOS.
llvm = Path(os.environ.get('UNIXNU_TOOLCHAIN', '/opt/unixnu-linux')) / 'llvm/bin'
if not (llvm / 'llvm-objcopy').is_file():
    found = shutil.which('llvm-objcopy')
    llvm = Path(found).parent if found else Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

# The board probe and the owned support code, compiled with the kernel's own C++ flags.
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
source = ROOT / 'kits/uke/LegacyDisplayProbe.cpp'



def run_compile(cmd, cwd, name):
    """Compile one probe; the assertion/build output of a failing compiler goes to the log."""
    result = subprocess.run([str(x) for x in cmd], cwd=cwd, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        log = OUT / (name + '.compile.log')
        log.write_text(result.stdout)
        raise SystemExit(f'{name}: compile failed\n{result.stdout[-6000:]}')


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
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
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run_compile(cmd, r['directory'], Path(dst).stem)


def compile_c(src, dst, recipe='osfmk/DEVELOPMENT/startup.o.json', extra=()):
    """A C board core with the flags of one kernel C file (osfmk for the cores, bsd for the VFS readers)."""
    rc = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / recipe).read_text().strip().rstrip(','))
    cmd, args, i = [], rc['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rc['file']:
            cmd.append(str(src))
        elif value in ('-o', '-MF', '-MT', '-MJ'):
            if value == '-o':
                cmd += ['-o', str(dst)]
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only', '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(ROOT / 'kits/uke'),
            '-I', str(ROOT / 'kits/Sm7675Platform/remoteproc'), '-I', str(ROOT / 'drivers/Ath12kWifi/include')]
    run_compile([*cmd, *extra], rc['directory'], Path(dst).stem)


compile_cpp(source, OUT / 'LegacyDisplayProbe.o', ('-I', str(OUT)))
compile_cpp(ROOT / 'kits/uke/DisplayCallTrace27.cpp', OUT / 'DisplayCallTrace27.o', ('-I', str(OUT)))
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-gop-legacy-display-27.py. The iPadOS 27 IOSurface has no allocation-size getter: bound the copy by the
// surface's memory descriptor instead. Board probes not yet built for iPadOS 27 start nothing.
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
// The board diagnostic page is not drawn on iPadOS 27: the keystore service's extension rows go nowhere.
extern "C" {char boot_progress_ext[8][48];}
// No boot progress animation runs on iPadOS 27: the scanout is always free and no pulse anchors to the framebuffer.
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
''')
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')
# The keystore state service (AppleKeyStoreState) and its probe, unchanged from iPadOS 17.
keystore_source = ROOT / 'kits/uke/KeyStoreProbe.cpp'
compile_cpp(keystore_source, OUT / 'KeyStoreProbe.o')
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
# Keyboard, buttons and touch, the iPadOS 17 drivers: their source-API objects (public IOHIDFamily headers, so every IOHIDDevice
# virtual keeps its real name and pointer-authentication discriminator), linked against the original IOHIDDevice of this fileset.
# The source HID driver is compiled by component:ShengHidInput (build-sheng-hid-input.py's arm64e path)
# against the public IOHIDFamily headers. This builder binds the original IOHIDDevice of the fileset and
# Shared by the HID and USB adapters to verify their signed vtable relocations.
def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    """[(symbol, signed word)] of the first count entries of vtable name (authenticated pointer relocations)."""
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]

SRC = ROOT / 'build/sheng-hid-input'
hid_probe = ROOT / 'kits/uke/HidInputProbe.cpp'
motion_source = ROOT / 'kits/uke/UkeMotionHid.cpp'
keyboard_source = ROOT / 'kits/uke/KeyboardCover.cpp'
HID_SOURCE = (SRC / 'NativeHidInput.o').is_file() and (SRC / 'NativeHidInput.late.o').is_file()
if HID_SOURCE:
    hid_abi = json.loads(Path(__file__).resolve().with_name('hid-device-24A446.json').read_text())
    hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
    hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == slots[214][0]}


    motion_obj = OUT / 'UkeMotionHid.o'
    motion_late = OUT / 'UkeMotionHid.late.o'
    hid_kernel_headers = Path(sdk) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
    compile_cpp(motion_source, motion_obj, ('-Oz', '-I', str(SRC / 'headers/include'),
                                           '-idirafter', str(hid_kernel_headers)))
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_UkeMotionHid.cpp', motion_obj, motion_late])
    keyboard_obj = OUT / 'KeyboardCover.o'
    keyboard_late = OUT / 'KeyboardCover.late.o'
    compile_cpp(keyboard_source, keyboard_obj, ('-Oz', '-I', str(SRC / 'headers/include'),
                                               '-idirafter', str(hid_kernel_headers)))
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_KeyboardCover.cpp', keyboard_obj, keyboard_late])
    hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
    by_diversity = {}
    for i, (_, d) in enumerate(hid_slots):
        by_diversity.setdefault(d, []).append(i)
    hid_vtables = {}
    hid_imports = set()
    for hid_obj in (SRC / 'NativeHidInput.o', motion_obj, keyboard_obj):
        hid_raw = hid_obj.read_bytes()
        hid_found = object_symbols(hid_raw)
        hid_imports.update(n for n, _, k in hid_found if k == 1 and '11IOHIDDevice' in n)
        for name, _, kind in hid_found:
            if name.startswith('__ZTV') and kind != 1 and '9MetaClassE' not in name:
                hid_vtables[name] = object_vtable(hid_raw, hid_found, name, len(hid_slots))
    # An original method in an owned vtable is bound to the original entry of that slot (a base-class override signs with the
    # discriminator of the introducing IOService declaration, so its own name does not identify the slot); any other import by
    # the slot whose discriminator its name has.
    slot_of = {}
    for entries in hid_vtables.values():
        for i, entry in enumerate(entries):
            if entry and '11IOHIDDevice' in entry[0]:
                require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: one slot in every owned vtable')
    for name in sorted(hid_imports - set(hid_bindings)):
        if name in slot_of:
            slot = slot_of[name]
        else:
            matches = by_diversity.get(discriminator(name[1:]), [])
            require(len(matches) == 1, f'{name}: one original IOHIDDevice slot with its discriminator')
            slot = matches[0]
        require(slot not in hid_pure, f'{name}: not an abstract original slot')
        hid_bindings[name] = hid_slots[slot][0] + slide
    for vt_name, entries in hid_vtables.items():
        require(all(entries), f'{vt_name}: at least the {len(hid_slots)} IOHIDDevice entries')
        for i, (name, word) in enumerate(entries):
            require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hid_slots[i][1],
                    f'{vt_name} slot {i} ({name}) signed with the original diversity {hid_slots[i][1]:#x}')
            if '11IOHIDDevice' in name:
                require(hid_bindings.get(name) == hid_slots[i][0] + slide, f'{vt_name} slot {i} ({name}) is the original entry')
    HID_DATA = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
    hid_text, hid_addresses = '.text\n.p2align 2\n', ''
    for name, va in sorted(hid_bindings.items()):
        if name in HID_DATA:
            hid_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            hid_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            hid_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT / 'hid-bindings.S').write_text(hid_text)
    (OUT / 'hid-addresses.S').write_text(hid_addresses)
    for stem in ('hid-bindings', 'hid-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])
    hid_late = SRC / 'NativeHidInput.late.o'
    hid_probe = ROOT / 'kits/uke/HidInputProbe.cpp'
    compile_cpp(hid_probe, OUT / 'HidInputProbe.o')
    input_objects = [hid_late, motion_late, keyboard_late, OUT / 'hid-bindings.o', OUT / 'hid-addresses.o', OUT / 'HidInputProbe.o']
    print(f'HID: {len(hid_bindings)} original IOHIDDevice bindings, vtables {list(hid_vtables)} match the original diversities')
else:
    # The source HID driver needs the DriverKit HID headers, which this Linux SDK does not carry; weak
    # stubs keep the display archive linkable and touch waits for the macOS/GHA step.
    compile_cpp(ROOT / 'kits/uke/HidInputProbe.cpp', OUT / 'HidInputProbe.o')
    compile_c(ROOT / 'kits/uke/HidInputStubs.c', OUT / 'HidInputStubs.o')
    input_objects = [OUT / 'HidInputProbe.o', OUT / 'HidInputStubs.o']
    print('HID: source driver absent; weak stubs only (touch deferred)')
# The uke board drivers: CPU frequency, the Novatek touch panel through GENI SPI, the read-only DPU probe,
# the boot process/trace probes and the panic-screen stubs. Their classes derive from xnu's own, so the
# kernel's C++ flags give them the kernel ABI.
board_dir = OUT / 'board'
board_dir.mkdir(exist_ok=True)
KITS = ROOT / 'kits/uke'
board_objects = []
bluetooth_module = ROOT / 'drivers/QcaBluetooth'
require((bluetooth_module / 'include/qbt.h').is_file(), 'QcaBluetooth component checkout')
run([sys.executable, bluetooth_module / 'tools/prepare-linux.py'])
bluetooth_flags = tuple('-I' + str(bluetooth_module / folder)
                        for folder in ('include', 'src', 'shim', 'out/linux'))
bluetooth_sources = [bluetooth_module / name for name in (
    'src/qbt_core.c', 'src/qbt_linux.c', 'src/qbt_geni.c', 'src/qbt_transport.c', 'out/linux/btqca.c')]
bluetooth_sources += [KITS / name for name in (
    'BluetoothProbe.cpp', 'BluetoothFirmware.c', 'BluetoothFirmware.h',
    'WcnPower.h', 'UkeBluetoothClock.c', 'UkeBluetoothClock.h')]
for bt_source in bluetooth_sources:
    if bt_source.name == 'BluetoothFirmware.c':
        continue  # The source-storage archive owns VFS firmware readers.
    obj = board_dir / (bt_source.stem + '.o')
    if bt_source.suffix == '.c':
        compile_c(bt_source, obj, 'bsd/DEVELOPMENT/kern_exec.o.json',
                  (*bluetooth_flags, '-Wno-sign-compare', '-Wno-unused-function', '-Wno-unused-parameter'))
    elif bt_source.suffix == '.cpp':
        compile_cpp(bt_source, obj, ('-I', str(bluetooth_module / 'include')))
    else:
        continue
    board_objects.append(obj)
# Optional Uke FS19xx speaker amplifier preset (ODM /firmware/fs19xx.fsm).
audio_preset = board_dir / 'UkeFs19xxPreset.h'
fs19xx_fw = ROOT / '.cache/firmware/uke-audio/fs19xx.fsm'
if fs19xx_fw.is_file():
    pin_prefix = '-uke-audio/fs19xx.fsm|'
    audio_pin = next((line.split('|', 1)[1].strip()
                      for line in (ROOT / 'proprietary-files.txt').read_text().splitlines()
                      if line.startswith(pin_prefix)), None)
    audio_hash = hashlib.sha256(fs19xx_fw.read_bytes()).hexdigest()
    require(audio_hash == audio_pin, f'{fs19xx_fw}: expected the pinned Uke FS19xx preset')
    run([sys.executable, str(ROOT / 'scripts/gen-fs19xx-preset.py'), str(fs19xx_fw), str(audio_preset)])
else:
    print('Audio: optional Uke FS19xx preset absent; building Stage-1 readiness fallback')
    run([sys.executable, str(ROOT / 'scripts/gen-fs19xx-preset.py'), '--empty', str(audio_preset)])
for stem, extra in [('CpuFreqProbe', ('-I', str(ROOT / 'kits/Sm7675Platform/remoteproc'))),
                    ('GpuMemoryPool', ()),
                    ('AdspProbe', ('-Oz', '-I', str(ROOT / 'kits/Sm7675Platform/remoteproc'))),
                    ('UkeSscBoot', ('-Oz',)),
                    ('UkeSscPersistBoot', ('-Oz',)),
                    ('UkeFastRpc', ('-Oz',)),
                    ('UkeFastRpcDma', ('-Oz', '-I', str(ROOT / 'kits/ArmSmmu4K'))),
                    ('BatteryProbe', ()),
                    ('UkeAudioProbe', ('-Oz', '-I', str(board_dir))),
                    ('WifiAth11k', ('-I', str(ROOT / 'drivers/Ath12kWifi/include'))),
                    # Keep the board control paths within 24A446's fixed executable mapping.
                    ('WifiProbe', ('-Oz', '-I', str(ROOT / 'kits/Sm7675Platform/remoteproc'), '-I', str(ROOT / 'kits/ArmSmmu4K'))),
                    ('TouchProbe', ('-I', str(ROOT / 'drivers/QcomGeniSpi'),
                                    '-I', str(ROOT / 'drivers/ShengNovatekTouch'),
                                    '-I', str(PEN), '-DUKE_TOUCH_FIRMWARE_ZLIB')),
                    ('DpuProbe', ()), ('ButtonProbe', ('-Oz',)), ('BacklightProbe', ()),
                    ('UkeSleep', ('-I', str(ROOT / 'drivers/ArmCpu'))),
                    ('GpuPowerProbe', tuple(x for d in ('drivers/Adreno740', 'kits/ArmSmmu4K', 'kits/AdrenoFirmware', 'kits/AdrenoPM4', 'kits/Sm7675Platform', 'build/sheng-gmu', 'build/sheng-gpu-smmu') for x in ('-I', str(ROOT / d))))]:
    compile_cpp(KITS / (stem + '.cpp'), board_dir / (stem + '.o'), extra)
    board_objects.append(board_dir / (stem + '.o'))
# Reuse sheng's late-registered brightness service and its event-driven GENI core.
compile_cpp(KITS / 'AppleARMBacklight.cpp', board_dir / 'AppleARMBacklight.o', ('-Oz',))
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_AppleARMBacklight.cpp',
     board_dir / 'AppleARMBacklight.o', board_dir / 'AppleARMBacklight.late.o'])
board_objects.append(board_dir / 'AppleARMBacklight.late.o')
compile_c(KITS / 'GeniI2c.c', board_dir / 'GeniI2c.o')
board_objects.append(board_dir / 'GeniI2c.o')
keyboard_firmware_report = None
keyboard_auth_firmware_report = None
if HID_SOURCE:
    compile_cpp(KITS / 'KeyboardProbe.cpp', board_dir / 'KeyboardProbe.o',
                ('-Oz', '-I', str(ROOT / 'kits/Sm7675Platform/remoteproc')))
    compile_c(KITS / 'Wn8030.c', board_dir / 'Wn8030.o', extra=('-Oz',))
    device = Path(os.environ.get('UNIXNU_DEVICE', ROOT))
    import runpy
    auth_assets = runpy.run_path(str(device / 'scripts/keyboard-auth-assets.py'))
    auth_source = board_dir / 'UkeKeyboardAuthFirmware.c'
    keyboard_auth_firmware_report = auth_assets['generate'](device, auth_source)
    compile_c(auth_source, board_dir / 'UkeKeyboardAuthFirmware.o')
    compile_cpp(KITS / 'UkeKeyboardAuth.cpp', board_dir / 'UkeKeyboardAuth.o',
                ('-Oz', '-I', str(ROOT / 'kits/Sm7675Platform/remoteproc')))
    board_objects.extend(board_dir / f'{stem}.o' for stem in ('UkeKeyboardAuthFirmware', 'UkeKeyboardAuth'))
    firmware_name = 'nanosic/MCU_Upgrade.bin'
    firmware = device / '.cache/firmware' / firmware_name
    firmware_bytes = firmware.read_bytes() if firmware.is_file() else b''
    if firmware.is_file():
        pin_prefix = f'-{firmware_name}|'
        firmware_pin = next((line.removeprefix(pin_prefix).strip()
                             for line in (device / 'proprietary-files.txt').read_text().splitlines()
                             if line.startswith(pin_prefix)), None)
        firmware_hash = hashlib.sha256(firmware_bytes).hexdigest()
        require(firmware_hash == firmware_pin, f'{firmware}: expected the pinned Uke WN8030 firmware')
        keyboard_firmware_report = {'bytes': len(firmware_bytes), 'sha256': firmware_hash}
    else:
        print('Keyboard: optional Uke WN8030 RAM image absent; using the running controller firmware only')
    firmware_source = board_dir / 'Wn8030Firmware.c'
    firmware_source.write_text('#include <stdint.h>\n'
                               f'const uint32_t native_keyboard_firmware_size = {len(firmware_bytes)};\n'
                               'const uint8_t native_keyboard_firmware[] = {' +
                               ','.join(str(byte) for byte in firmware_bytes or b'\0') + '};\n')
    compile_c(firmware_source, board_dir / 'Wn8030Firmware.o')
    board_objects.extend(board_dir / f'{stem}.o' for stem in ('KeyboardProbe', 'Wn8030', 'Wn8030Firmware'))
# WifiNet.cpp (the OS network side: en0 + Apple80211). Its IO80211/IONetwork*
# classes register late, so the board runs __GLOBAL__sub_I_WifiNet.cpp inside a
# preModLoad/postModLoad window: globalise that constructor and drop the
# automatic init-func entry, exactly like the other owned late classes.
compile_cpp(KITS / 'WifiNet.cpp', board_dir / 'WifiNet.o', ('-I', str(ROOT / 'drivers/Ath12kWifi/include')))
wifi_net_late = board_dir / 'WifiNet.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_WifiNet.cpp', board_dir / 'WifiNet.o', wifi_net_late])
board_objects.append(wifi_net_late)
# WCN6750 WPSS: the upstream protocol cores live in the SoC kit; board
# firmware access uses the actual BSD ABI and reads modem_a/modem_b only.
remoteproc = ROOT / 'kits/Sm7675Platform/remoteproc'
compile_cpp(remoteproc / 'Sm7675RemoteProc.cpp', board_dir / 'Sm7675RemoteProc.o')
board_objects.append(board_dir / 'Sm7675RemoteProc.o')
compile_cpp(remoteproc / 'Sm7675Scm.cpp', board_dir / 'Sm7675Scm.o')
board_objects.append(board_dir / 'Sm7675Scm.o')
compile_cpp(KITS / 'ShengBattery.cpp', board_dir / 'ShengBattery.o',
            ('-Oz', '-I', str(ROOT / 'drivers/QcomDwc3'), '-I', str(ROOT / 'drivers/GopFramebuffer'), '-I', str(PEN)))
battery_late = board_dir / 'ShengBattery.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_ShengBattery.cpp', board_dir / 'ShengBattery.o', battery_late])
board_objects.append(battery_late)
audio_svc_flags = ('-Oz', '-DXNU_TARGET_OS_OSX=1') if os.environ.get('UNIXNU_XNU_TARGET') == 'macosx' else ('-Oz',)
compile_cpp(KITS / 'ShengAudioService.cpp', board_dir / 'ShengAudioService.o', audio_svc_flags)
audio_svc_late = board_dir / 'ShengAudioService.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_ShengAudioService.cpp',
     board_dir / 'ShengAudioService.o', audio_svc_late])
board_objects.append(audio_svc_late)
# Keep the coalesced ADSP client code inside the 24A446 executable mapping.
for stem in ('ShengGpr', 'ShengAudioReach', 'ShengBattmgr'):
    compile_c(KITS / (stem + '.c'), board_dir / (stem + '.o'), extra=('-Oz',))
    board_objects.append(board_dir / (stem + '.o'))
compile_c(KITS / 'ShengQrtr.c', board_dir / 'ShengQrtr.o', extra=('-Oz',))
board_objects.append(board_dir / 'ShengQrtr.o')
for stem in ('QcomMdt', 'QcomSmem', 'QcomSmp2p', 'QcomGlink', 'QcomQmp', 'QcomRpmh', 'QcomQrtr', 'FatVolume'):
    compact = ('-Oz',) if stem in ('QcomGlink', 'QcomQrtr') else ()
    compile_c(remoteproc / (stem + '.c'), board_dir / (stem + '.o'), extra=compact)
    board_objects.append(board_dir / (stem + '.o'))
for stem in ('AdspFirmware', 'WifiQrtr', 'WifiQmiSupport'):
    compile_c(KITS / (stem + '.c'), board_dir / (stem + '.o'), 'bsd/DEVELOPMENT/kern_exec.o.json')
    board_objects.append(board_dir / (stem + '.o'))
for stem in ('UkeSsc', 'UkeSscProtocol', 'UkeSscOemAssets', 'UkeSscPersist', 'UkeFastRpcCore', 'UkeFastRpcFiles'):
    compile_c(KITS / (stem + '.c'), board_dir / (stem + '.o'), 'bsd/DEVELOPMENT/kern_exec.o.json', ('-Oz',))
    board_objects.append(board_dir / (stem + '.o'))
qmi_module = ROOT / 'drivers/Ath12kWifi'
require((qmi_module / 'tools/stage-wcn6750-qmi.py').is_file(), 'WCN6750 identity codec source (select/pin Ath12kWifi)')
ath11k_output = OUT / 'ath11k-wifi'
ath11k_lines = run(['python3', str(ROOT / 'scripts/build-ath11k-wifi.py'), str(ROOT / 'drivers/Ath12kWifi'), str(ath11k_output), '--target', TRIPLE], text=True)
ath11k_objects = [Path(line[4:]) for line in ath11k_lines.splitlines() if line.startswith('OBJ ')]
if not ath11k_objects:
    ath11k_objects = sorted(ath11k_output.glob('*.o'))
require(len(ath11k_objects) > 90, 'ath11k stack objects present')
qmi_output = OUT / 'wcn6750-qmi'
qmi_lines = run(['python3', ROOT / 'scripts/build-wcn6750-qmi.py', qmi_module, qmi_output, '--target', TRIPLE], text=True)
qmi_objects = [Path(line[4:]) for line in qmi_lines.splitlines() if line.startswith('OBJ ')]
require(len(qmi_objects) == 2, 'Both original QMI codec and descriptor objects')
board_objects += qmi_objects
board_objects += ath11k_objects
# Leave room below the fixed 24A446 collection data mapping as board drivers grow.
for stem in ('UkeGpuExport', 'BootLatencyTrace', 'BootProcessProbe', 'BootUiTraceProbe', 'LegacyDisplayStubs'):
    compile_c(KITS / (stem + '.c'), board_dir / (stem + '.o'), extra=('-Oz',))
    board_objects.append(board_dir / (stem + '.o'))
compile_c(PEN / 'UkePenFrameSysctl.c', board_dir / 'UkePenFrameSysctl.o', 'bsd/DEVELOPMENT/kern_exec.o.json')
board_objects.append(board_dir / 'UkePenFrameSysctl.o')
if HID_SOURCE:
    compile_cpp(PEN / 'UkePenBleBridge.cpp', board_dir / 'UkePenBleBridge.o',
                ('-I', str(SRC / 'headers/include')))
    board_objects.append(board_dir / 'UkePenBleBridge.o')
# Touch transport, protocol and the vendor firmware object generated from the device cache.
# Keep the embedded image within the contiguous __PRELINK_TEXT range on 24A446.
print(run(['python3', ROOT / 'scripts/gen-touch-firmware.py', '--compress'], text=True), end='')
for source in (ROOT / 'drivers/QcomGeniSpi/GeniSpi.c', ROOT / 'drivers/ShengNovatekTouch/NvtProtocol.c',
               ROOT / 'drivers/ShengNovatekTouch/NvtTouchCore.c', ROOT / 'build/native-touch/NvtFirmware.c'):
    obj = board_dir / (source.stem + '.o')
    compile_c(source, obj)
    board_objects.append(obj)
iris = ROOT / 'drivers/QcomIris'
iris_linux = iris / 'deps/linux/drivers/media/platform/qcom/iris'
iris_out = board_dir / 'iris'
iris_out.mkdir(exist_ok=True)
run([sys.executable, iris / 'tools/fetch-sources.py'])
iris_flags = ('-Oz', '-I', str(iris / 'include'), '-I', str(iris / 'kernel'),
              '-I', str(iris / 'shim'), '-I', str(iris_linux),
              '-I', str(ROOT / 'kits/ArmSmmu4K'), '-I', str(remoteproc))
iris_c = [*sorted((iris / 'src').glob('*.c')), iris_linux / 'iris_vpu_buffer.c',
          KITS / 'Sm7675VideoCc.c', KITS / 'Sm8550AppsSmmu.c']
iris_cpp = [KITS / 'UkeVideoProbe.cpp', KITS / 'VideoToolboxProbe.cpp',
            *(iris / 'kernel' / name for name in ('IrisMedia.cpp', 'VtHost.cpp', 'VtParavirt.cpp'))]
for src in iris_c:
    compile_c(src, iris_out / (src.stem + '.o'), extra=(*iris_flags, '-Wno-unused-parameter'))
for src in iris_cpp:
    compile_cpp(src, iris_out / (src.stem + '.o'), iris_flags)
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_VtParavirt.cpp',
     iris_out / 'VtParavirt.o', iris_out / 'VtParavirt.late.o'])
iris_objects = [iris_out / (src.stem + '.o') for src in [*iris_c, *iris_cpp[:-1]]]
iris_objects.append(iris_out / 'VtParavirt.late.o')
# The GPU board object owns the manifest/status state. Keep its enlarged code
# and writable storage (alongside pure-C ath11k driver objects) in the same
# independently relocated mappings as Iris so native __TEXT_EXEC stays well below collection __DATA.
for obj_path in [*iris_objects, *ath11k_objects, board_dir / 'GpuPowerProbe.o']:
    # Keep section ordinals and relocations intact while choosing a separate executable mapping.
    raw = bytearray(obj_path.read_bytes())
    magic, cpu, _, kind, count = struct.unpack_from('<5I', raw)
    require((magic, cpu, kind) == (0xfeedfacf, 0x0100000c, 1), f'{obj_path}: expected ARM64 Mach-O object')
    at, moved, already_moved, changed = 32, 0, 0, False
    for _ in range(count):
        command, length = struct.unpack_from('<2I', raw, at)
        if command == 0x19:  # LC_SEGMENT_64
            sections, = struct.unpack_from('<I', raw, at + 64)
            for section in range(at + 72, at + 72 + 80 * sections, 80):
                name = raw[section:section + 16].rstrip(b'\0')
                segment = raw[section + 16:section + 32].rstrip(b'\0')
                if (segment, name) == (b'__TEXT', b'__text'):
                    raw[section + 16:section + 32] = b'__UNIXNU_EXEC'.ljust(16, b'\0')
                    moved += 1
                    changed = True
                elif (segment, name) == (b'__UNIXNU_EXEC', b'__text'):
                    already_moved += 1
                elif segment == b'__DATA' and name in (b'__data', b'__bss', b'__common'):
                    raw[section + 16:section + 32] = b'__UNIXNU_RW'.ljust(16, b'\0')
                    changed = True
        at += length
    require(moved + already_moved == 1, f'{obj_path}: expected one compiled text section')
    if changed:
        obj_path.write_bytes(raw)
board_objects.extend(iris_objects)

video_device = Path(os.environ['UNIXNU_DEVICE'])
with (video_device / 'board.toml').open('rb') as board_file:
    video_firmware_pin = tomllib.load(board_file)['video']['firmware']
video_firmware = video_device / video_firmware_pin['path']
require(video_firmware.is_file(), f'extract the Uke VPU firmware to {video_firmware}')
require(video_firmware.stat().st_size == video_firmware_pin['bytes'] and sha(video_firmware) == video_firmware_pin['sha256'],
        f'{video_firmware}: pinned firmware size or SHA-256 differs')
video_asm = iris_out / 'video-firmware.S'
video_asm.write_text('.section __UNIXNU_RO,__firmware\n.p2align 4\n'
                     '.globl _uke_video_firmware, _uke_video_firmware_size\n_uke_video_firmware:\n'
                     f'.incbin {json.dumps(str(video_firmware))}\n'
                     '_uke_video_firmware_size:\n.long . - _uke_video_firmware\n')
video_object = iris_out / 'video-firmware.o'
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', video_asm, '-o', video_object])
board_objects.append(video_object)
input_objects += board_objects
# USB device mode: the Qualcomm subclass of the original AppleUSBXDCI of this fileset.
usb_abi = json.loads(Path(__file__).resolve().with_name('usb-xdci-24A446.json').read_text())
usb_slots = [(int(t, 16), int(d, 16)) for t, d in usb_abi['slots']]
usb_methods = {int(k): v for k, v in usb_abi['methods'].items()}
usb_pure = {i for i, (t, _) in enumerate(usb_slots) if t == slots[214][0]}
USB = ROOT / 'drivers/QcomDwc3'
require((USB / 'QcomDwc3.cpp').exists(), 'QcomDwc3 module directory')
USB_OUT = board_dir / 'qcom-dwc3'
USB_OUT.mkdir(parents=True, exist_ok=True)
usb_names = ({int(k): v for k, v in usb_abi['macros'].items()} if 'macros' in usb_abi else
             {179: 'XDCI_KEEP_CONFIGURATIONS', 197: 'XDCI_CONNECTION_DONE', 227: 'XDCI_DESIRED_POWER',
              258: 'XDCI_UPDATE_REGISTER_FIELD',
              267: 'XDCI_TRANSPORT_ACTIVE', 268: 'XDCI_POWER_ON',
              269: 'XDCI_POWER_OFF', 270: 'XDCI_PARAMETERS', 275: 'XDCI_CONTROLLER_RESET', 277: 'XDCI_PERIODIC_USAGE',
              278: 'XDCI_PERIODIC_SET'})
usb_header = '''// Generated from the reviewed AppleUSBXDCI fixture; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
'''
for slot, macro in usb_names.items():
    usb_header += f'#define {macro} {usb_methods[slot]["name"]}\n'
usb_header += f'''class AppleUSBXDCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXDCI)
 unsigned char originalPrivate[{usb_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool terminate(IOOptionBits options=0) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
for i in range(usb_abi.get('base_slots', 168), len(usb_slots)):
    m = usb_methods[i]
    suffix = '=0' if i in usb_pure else ''
    usb_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]}){suffix};\n'
usb_header += f'}};\nstatic_assert(sizeof(AppleUSBXDCI)=={usb_abi["instance_size"]},"Original controller instance size");\n'
(USB_OUT / 'OriginalUsbXdciABI.h').write_text(usb_header)
# Host mode: the native subclass of the original AppleUSBXHCI, in the same object. IOService slots the original overrides are declared so
# that the native vtable reaches them.
xhci_abi = json.loads(Path(__file__).resolve().with_name('usb-xhci-24A446.json').read_text())
xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi['slots']]
xhci_methods = {int(k): v for k, v in xhci_abi['methods'].items()}
xhci_names = ({int(k): v for k, v in xhci_abi['macros'].items()} if 'macros' in xhci_abi else
              {188: 'XHCI_DESIRED_POWER', 315: 'XHCI_READ64', 317: 'XHCI_WRITE64'})
xhci_header = '''// Generated from the reviewed AppleUSBXHCI fixture; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
class IOFilterInterruptEventSource;
'''
for slot, macro in xhci_names.items():
    xhci_header += f'#define {macro} {xhci_methods[slot]["name"]}\n'
xhci_header += f'''class AppleUSBXHCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXHCI)
 unsigned char originalPrivate[{xhci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool didTerminate(IOService *,IOOptionBits,bool *) override;
 void systemWillShutdown(IOOptionBits) override;
 void registerService(IOOptionBits options=0) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
 void close(IOService *,IOOptionBits options=0) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool terminate(IOOptionBits options=0) override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 bool attach(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
 void PMstop() override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
for i in range(xhci_abi.get('base_slots', 168), len(xhci_slots)):
    m = xhci_methods[i]
    xhci_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
xhci_header += f'}};\nstatic_assert(sizeof(AppleUSBXHCI)=={xhci_abi["instance_size"]},"Original controller instance size");\n'
(USB_OUT / 'OriginalUsbXhciABI.h').write_text(xhci_header)
require(all(fixture['kernelcache_sha256'] == abi['kernelcache_sha256'] and
            int(fixture['collection_slide'], 16) == slide for fixture in (usb_abi, xhci_abi)),
        'USB ABI fixtures must match the 24A446 display fileset and slide')
usb_flags = ('-DQCOM_DWC3_UKE_USB2', '-I', str(USB_OUT), '-I', str(USB), '-I', str(KITS),
             '-I', str(remoteproc))
compile_cpp(USB / 'QcomDwc3.cpp', USB_OUT / 'QcomDwc3.o', usb_flags)
compile_cpp(KITS / 'UsbProbe.cpp', USB_OUT / 'UsbProbe.o', usb_flags)
compile_cpp(KITS / 'UkeUsbBoard.cpp', USB_OUT / 'UkeUsbBoard.o',
            (*usb_flags, '-I', str(ROOT / 'drivers/GopFramebuffer')))
usb_raw = (USB_OUT / 'QcomDwc3.o').read_bytes()
usb_found = object_symbols(usb_raw)
usb_bindings = {n: int(v, 16) + slide for n, v in usb_abi['bindings'].items()}
usb_vt = '__ZTV12QcomDwc3Xdci'
usb_entries = object_vtable(usb_raw, usb_found, usb_vt, len(usb_slots))
require(all(usb_entries), f'{usb_vt}: at least the {len(usb_slots)} AppleUSBXDCI entries')
for i, (name, word) in enumerate(usb_entries):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == usb_slots[i][1],
            f'{usb_vt} slot {i} ({name}) signed with the original diversity {usb_slots[i][1]:#x}')
    if '12AppleUSBXDCI' in name:
        require(i not in usb_pure, f'{usb_vt} slot {i} ({name}) implements an abstract original slot')
        require(usb_bindings.setdefault(name, usb_slots[i][0] + slide) == usb_slots[i][0] + slide, f'{name}: one original address')
    elif not name.startswith(('__ZN12QcomDwc3Xdci', '__ZNK12QcomDwc3Xdci')):
        require(i < usb_abi.get('base_slots', 168), f'{usb_vt} slot {i} ({name}) is inherited from IOService')
usb_slot_by_diversity = {d: i for i, (_, d) in enumerate(usb_slots)}
for name in sorted({n for n, _, k in usb_found if k == 1 and '12AppleUSBXDCI' in n} - set(usb_bindings)):
    slot = usb_slot_by_diversity.get(discriminator(name[1:]))
    require(slot is not None and slot not in usb_pure, f'{name}: an original concrete AppleUSBXDCI slot')
    usb_bindings[name] = usb_slots[slot][0] + slide
# Every inherited slot must be what the original has: a vtable slot of the base class that the native class leaves to IOService is a bug.
xhci_bindings = {n: int(v, 16) + slide for n, v in xhci_abi['bindings'].items()}
xhci_vt = '__ZTV12QcomDwc3Xhci'
xhci_entries = object_vtable(usb_raw, usb_found, xhci_vt, len(xhci_slots))
require(all(xhci_entries), f'{xhci_vt}: at least the {len(xhci_slots)} AppleUSBXHCI entries')
for i, (name, word) in enumerate(xhci_entries):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == xhci_slots[i][1],
            f'{xhci_vt} slot {i} ({name}) signed with the original diversity {xhci_slots[i][1]:#x}')
    if '12AppleUSBXHCI' in name:
        require(xhci_bindings.setdefault(name, xhci_slots[i][0] + slide) == xhci_slots[i][0] + slide, f'{name}: one original address')
    elif not name.startswith(('__ZN12QcomDwc3Xhci', '__ZNK12QcomDwc3Xhci')):
        require(i < xhci_abi.get('base_slots', 168), f'{xhci_vt} slot {i} ({name}) is inherited from IOService')
# Targets below the kernel's text are the original's overrides in its kexts.
XHCI_BASE = xhci_abi.get('base_slots', 168)
kernel_text = range(*(int(x, 16) for x in xhci_abi['kernel_text'])) if 'kernel_text' in xhci_abi else range(0xfffffe000b000000, 1 << 64)
xhci_io = {i for i, (t, _) in enumerate(xhci_slots[:XHCI_BASE]) if t not in kernel_text and i not in (0, 1, 7)}
for i in sorted(xhci_io):
    require('12AppleUSBXHCI' in xhci_entries[i][0] or 'QcomDwc3Xhci' in xhci_entries[i][0], f'{xhci_vt} slot {i} ({xhci_entries[i][0]}) reaches the original override')
xhci_slot_by_diversity = {d: i for i, (_, d) in enumerate(xhci_slots)}
for name in sorted({n for n, _, k in usb_found if k == 1 and '12AppleUSBXHCI' in n} - set(xhci_bindings)):
    slot = xhci_slot_by_diversity.get(discriminator(name[1:]))
    require(slot is not None, f'{name}: an original concrete AppleUSBXHCI slot')
    xhci_bindings[name] = xhci_slots[slot][0] + slide
usb_bindings.update(xhci_bindings)
USB_DATA = {'__ZN12AppleUSBXDCI10gMetaClassE', '__ZTV12AppleUSBXDCI', '__ZN12AppleUSBXHCI10gMetaClassE', '__ZTV12AppleUSBXHCI'}
usb_text, usb_addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(usb_bindings.items()):
    if name in USB_DATA:
        usb_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        usb_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        usb_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(USB_OUT / 'usb-bindings.S').write_text(usb_text)
(USB_OUT / 'usb-addresses.S').write_text(usb_addresses)
for stem in ('usb-bindings', 'usb-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', USB_OUT / (stem + '.S'), '-o', USB_OUT / (stem + '.o')])
usb_late = USB_OUT / 'QcomDwc3.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_QcomDwc3.cpp',
     USB_OUT / 'QcomDwc3.o', usb_late])
input_objects += [usb_late, USB_OUT / 'usb-bindings.o', USB_OUT / 'usb-addresses.o', USB_OUT / 'UsbProbe.o', USB_OUT / 'UkeUsbBoard.o']

print(f'Board drivers: {len(board_objects)} objects')
stage_source = KITS / 'UkeBootStages.cpp'
stage_object = OUT / 'UkeBootStages.o'
compile_cpp(stage_source, stage_object, ('-I', str(ROOT / 'scripts')))
input_objects.append(stage_object)
# The DPU window mapping call belongs to the source storage; the strong stub is only for a kernel built
# without it. The two read-only table accessors are not in ShengUfs's source API and are always stubbed.
compile_c(ROOT / 'kits/uke/UfsDpuTableStubs.c', OUT / 'UfsDpuTableStubs.o')
input_objects.append(OUT / 'UfsDpuTableStubs.o')
if not (ROOT / 'build/sheng-source-storage/libShengSourceStorage.a').is_file():
    compile_c(ROOT / 'kits/uke/UfsDpuStubs.c', OUT / 'UfsDpuStubs.o')
    input_objects.append(OUT / 'UfsDpuStubs.o')
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o', OUT / 'original-addresses.o', OUT / 'LegacyDisplayProbe.o', OUT / 'DisplayCallTrace27.o', OUT / 'LegacyDisplaySupport27.o', gop_late,
     OUT / 'KeyStoreProbe.o', keyevents_late, *input_objects])
sources = [ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp', ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
           ROOT / 'drivers/GopFramebuffer/NativeExternalDisplay.h',
           ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp', ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
           ROOT / 'drivers/GopFramebuffer/NativeHalfCodes.h',
           *[ROOT / 'drivers/GopFramebuffer' / name for name in ('NativeLatchSchedule.h', 'NativeScanReturn.h', 'NativeSnapshotPin.h', 'NativeTimedPresent.h')], source,
           ROOT / 'scripts' / ABI_PATH.name, keystore_source, ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
           ROOT / 'scripts/hid-device-24A446.json', hid_probe]
if HID_SOURCE:
    sources.extend((ROOT / 'drivers/ShengHidInput/NativeHidInput.cpp', motion_source,
                    motion_source.with_name('UkeMotionReport.h'), keyboard_source))
    sources.extend(KITS / name for name in ('KeyboardProbe.cpp', 'KeyboardService.h', 'Wn8030.c', 'Wn8030.h',
                                           'KeyboardTelemetry.h', 'KeyboardAuth.h', 'UkeKeyboardAuth.h',
                                           'UkeKeyboardAuth.cpp', 'UkeQteeAuth.inc', 'UkeDevauthProtocol.h', 'KeyboardAuthFirmware.json'))
sources += [ROOT / 'kits/uke/DisplayCallTrace27.cpp', ROOT / 'kits/uke/LegacyDisplayProbe.cpp']
sources += [KITS / name for name in ('ButtonProbe.cpp', 'BacklightProbe.cpp', 'AppleARMBacklight.cpp', 'UkeSleep.cpp',
                                    'GeniI2c.c', 'GeniI2c.h', 'UkeButtonState.h', 'UkeBacklightState.h',
                                    'TouchProbe.cpp')]
sources.append(ROOT / 'drivers/ArmCpu/ArmCpuSleep.h')
sources += [PEN / name for name in ('UkePenFrames.h', 'UkePenPower.h', 'UkePenBle.h', 'UkePenFrameSysctl.c')]
if HID_SOURCE:
    sources.append(PEN / 'UkePenBleBridge.cpp')
sources += [Path(__file__).resolve(), KITS / 'CpuFreqProbe.cpp', KITS / 'CpuFreqSnapshot.h', KITS / 'GpuPowerProbe.cpp',
            KITS / 'GpuMemoryPool.cpp', KITS / 'GpuDcvsOpps.h', KITS / 'ShengGmuVotes.c',
            ROOT / 'build/sheng-gmu/ShengGmuVotesSource.h', ROOT / 'scripts/prepare-uke-gmu.py',
            ROOT / 'scripts/data/uke-gpu-inputs.json']
sources += [KITS / (stem + suffix) for stem, suffix in [('WifiProbe', '.cpp'), ('WifiAth11k', '.cpp'), ('WifiNet', '.cpp'), ('WifiQrtr', '.c'), ('WifiQmiSupport', '.c'), ('AdspFirmware', '.c'), ('UkeWpss', '.h'), ('UkeWpssMemory', '.h'), ('UkeClassRegistration', '.h')]]
sources += bluetooth_sources
sources += [qmi_module / 'include/nw_wcn6750_qmi.h', ROOT / 'scripts/build-wcn6750-qmi.py']
sources += [KITS / 'WifiScanResult.h', KITS / 'BootResetCore.h', ROOT / 'scripts/build-ath11k-wifi.py',
           qmi_module / 'src/nw_wifi.c', qmi_module / 'src/nw_diag_ahb.c',
           qmi_module / 'src/nw_ahb.c', qmi_module / 'src/nw_control.c',
           qmi_module / 'include/nw_control_endpoint.h', qmi_module / 'tools/sources.txt']
sources += [KITS / name for name in (
    'AdspProbe.cpp', 'ShengAdsp.h', 'ShengGpr.c', 'ShengGpr.h',
    'ShengAudioReach.c', 'ShengAudioReach.h', 'ShengAudioAbi.h', 'ShengAudioService.cpp', 'UkeAudioProbe.cpp',
    'ShengBattmgr.c', 'ShengBattmgr.h', 'ShengBattery.cpp', 'BatteryProbe.cpp', 'ShengQrtr.c',
    'UkeMotionHid.h', 'UkeSsc.c', 'UkeSsc.h', 'UkeSscProtocol.c', 'UkeSscProtocol.h',
    'UkeSscBoot.cpp', 'UkeSscOemAssets.c', 'UkeSscOemAssets.h',
    'UkeSscPersistBoot.cpp', 'UkeSscPersist.c', 'UkeSscPersist.h',
    'UkeFastRpc.cpp', 'UkeFastRpcDma.cpp', 'UkeFastRpcDma.h', 'UkeFastRpcCore.c',
    'UkeFastRpcCore.h', 'UkeFastRpcFiles.c', 'UkeFastRpcFiles.h',
    'UkeDpAltMode.h')]
sources += [USB / name for name in ('QcomDwc3.cpp', 'QcomEusb2Phy.h', 'QcomQmpUsb3.h', 'QcomUcsi.h')]
sources += [KITS / name for name in (
    'UsbProbe.cpp', 'UkeUsbBoard.cpp', 'UkeUsbBoard.h', 'UkeQmpUsb3.h', 'UkeQmpDp.h',
    'UkeDpLinkPolicy.h', 'UkeDpVideoMode.h', 'UkeDpDpu.h')]
sources += [ROOT / 'scripts' / f'usb-{kind}-24A446.json' for kind in ('xdci', 'xhci')]
sources += [*iris_c, *iris_cpp, iris / 'tools/source-lock.json', *sorted((iris / 'include').glob('*.h')),
            *sorted((iris / 'kernel').glob('*.h')), KITS / 'Sm7675VideoCc.h', KITS / 'Sm8550AppsSmmu.h']
sources += list(remoteproc.glob('*.c')) + list(remoteproc.glob('*.h')) + list(remoteproc.glob('*.cpp'))
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources}, generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'], compiled_object_sha256=sha(obj), archive_sha256=sha(archive),
    qmi_codec_report_sha256=sha(qmi_output / 'build-report.json'),
    keyboard_firmware=keyboard_firmware_report, keyboard_auth_firmware=keyboard_auth_firmware_report,
    video_firmware=video_firmware_pin,
    bindings={n: hex(v) for n, v in bindings.items()}, virtual_entries=len(slots), owned_entries=owned,
    inherited_native_entries=native, original_bindings='fixed-collection-addresses', original_instructions_modified=False), indent=2) + '\n')
print(f'Built the owned Legacy backend on the iPadOS 27 class: {len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
