#!/usr/bin/env python3
"""Package the rebuilt GPU stack into the accepted Uke addon and owner trust."""
from pathlib import Path
import hashlib,importlib.util,json,struct,uuid
import argparse
ROOT=Path(__file__).resolve().parents[2]
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--release',type=Path,default=ROOT/'uke-artifacts/releases/2026-11-29-uke-seven-upstream')
options=parser.parse_args()
HERE=options.release.resolve()
CORE=ROOT/'UniXNU'
BASE=HERE.parent/'2026-11-29-uke-wechat-impeller/runtime'
BUILD=CORE/'build/adreno-metal-plugin27'
OUT=HERE/'runtime'
OUT.mkdir(exist_ok=True)
spec=importlib.util.spec_from_file_location('addon',CORE/'scripts/addon-add-dir.py')
a=importlib.util.module_from_spec(spec);spec.loader.exec_module(a)
old=a.read(BASE/'gpuaddon.bin')

def cdhash(data):
    assert struct.unpack_from('<I',data)[0]==0xfeedfacf
    count=struct.unpack_from('<I',data,16)[0];at=32
    for _ in range(count):
        command,size=struct.unpack_from('<II',data,at)
        if command==0x1d:
            start,length=struct.unpack_from('<II',data,at+8)
            blob=data[start:start+length]
            magic,total,entries=struct.unpack_from('>III',blob)
            assert magic==0xfade0cc0 and total<=length
            for i in range(entries):
                kind,offset=struct.unpack_from('>II',blob,12+8*i)
                if kind!=0:continue
                magic,n=struct.unpack_from('>II',blob,offset);assert magic==0xfade0c02
                directory=blob[offset:offset+n];algorithm=directory[37]
                return (hashlib.sha1(directory).digest() if algorithm==1 else hashlib.sha256(directory).digest())[:20]
        at+=size
    raise ValueError('Missing primary code directory')

prefix='addons/NativeAdrenoMetal.bundle/'
oldmap={name:(mode,body) for name,mode,body in old}
trust=json.loads((BUILD/'trust.json').read_text())
files=[(name,mode,body) for name,mode,body in old if not name.startswith(prefix)]
replacements={}
for path in sorted((BUILD/'NativeAdrenoMetal.bundle').rglob('*')):
    if not path.is_file():continue
    relative=path.relative_to(BUILD/'NativeAdrenoMetal.bundle').as_posix()
    name=prefix+relative;body=path.read_bytes();mode=0o755 if path.name in ('NativeAdrenoMetal','libvulkan_freedreno.dylib') else 0o644
    files.append((name,mode,body))
    if relative in ('NativeAdrenoMetal','libvulkan_freedreno.dylib'):
        before=cdhash(oldmap[name][1]);after=cdhash(body)
        expected=trust['cdhash' if relative=='NativeAdrenoMetal' else 'turnip_cdhash']
        assert after.hex()==expected
        replacements[before]=after
for index,(name,mode,body) in enumerate(files):
    if name.endswith('/adrenoprobed'):
        new=(BUILD/'adrenoprobed').read_bytes();replacements[cdhash(body)]=cdhash(new)
        assert cdhash(new).hex()==trust['daemon_cdhash'];files[index]=(name,mode,new)
a.write(OUT/'gpuaddon.bin',files)
assert a.read(OUT/'gpuaddon.bin')==files
oldbundle=(BASE/'owner-trust.bundle').read_bytes()
count=struct.unpack_from('<I',oldbundle)[0];starts=[*struct.unpack_from(f'<{count}I',oldbundle,4),len(oldbundle)]
modules=[oldbundle[a:b] for a,b in zip(starts,starts[1:])]
changed=[];found=set()
for index,module in enumerate(modules):
    version,ident,entries=struct.unpack_from('<I16sI',module);assert version==2 and len(module)==24+24*entries
    rows=[module[24+24*i:48+24*i] for i in range(entries)];updated=[]
    for row in rows:
        key=row[:20]
        if key in replacements:found.add(key);row=replacements[key]+row[20:]
        updated.append(row)
    updated.sort();assert all(x[:20]<y[:20] for x,y in zip(updated,updated[1:]))
    if updated!=rows:
        ident=uuid.uuid5(uuid.NAMESPACE_URL,'org.unixnu.uke:seven-upstream:'+''.join(x.hex() for x in updated)).bytes
        modules[index]=struct.pack('<I16sI',version,ident,len(updated))+b''.join(updated);changed.append(index)
assert found==set(replacements),(found,set(replacements))
starts=[];cursor=4+4*count
for module in modules:starts.append(cursor);cursor+=len(module)
blob=struct.pack(f'<{count+1}I',count,*starts)+b''.join(modules)
(OUT/'owner-trust.bundle').write_bytes(blob)
identity=json.loads((CORE/'build/adreno-metal-bridge/ios27/libadreno_metal_bridge.a.json').read_text())['identity']
metadata=json.loads((BUILD/'NativeAdrenoMetal.bundle/gpu-build.json').read_text())
assert metadata['runtime']==identity['runtime']
report=dict(runtime=identity['runtime'],component=metadata['component'],bridge_component=metadata['bridge_component'],
    translator=identity['translator'],source_tree=identity['source_tree'],turnip=metadata['turnip'],
    plugin_cdhash=trust['cdhash'],turnip_cdhash=trust['turnip_cdhash'],daemon_cdhash=trust['daemon_cdhash'],
    addon_sha256=hashlib.sha256((OUT/'gpuaddon.bin').read_bytes()).hexdigest(),trust_sha256=hashlib.sha256(blob).hexdigest(),
    changed_trust_modules=changed,original_trust_modules_preserved=count-len(changed),
    preserved_addon_entries=sum(not name.startswith(prefix) and not name.endswith('/adrenoprobed') for name,_,_ in old),
    changed_addon_entries=[name for name,mode,body in files if oldmap.get(name)!=(mode,body)],hardware_tested=False)
(OUT/'report.json').write_text(json.dumps(report,indent=2)+'\n')
print(json.dumps({k:report[k] for k in ['runtime','addon_sha256','trust_sha256','changed_trust_modules','preserved_addon_entries']},indent=2))
