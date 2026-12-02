#!/usr/bin/env python3
"""Verify the seven-repository Uke boot pair by reading its transport and FAT."""
from pathlib import Path
import hashlib,importlib.util,json,struct,subprocess,sys,tempfile,zlib
import argparse
ROOT=Path(__file__).resolve().parents[2]
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--release',type=Path,default=ROOT/'uke-artifacts/releases/2026-11-29-uke-seven-upstream')
options=parser.parse_args()
HERE=options.release.resolve()
CORE=ROOT/'UniXNU'
sys.path.insert(0,str(CORE/'scripts'))
from unixnu import vendor_boot,ramdisk

def sha(data):return hashlib.sha256(data).hexdigest()
def node(data,at=0):
    count,children=struct.unpack_from('<II',data,at);at+=8;props={}
    for _ in range(count):
        name=data[at:at+32].split(b'\0',1)[0].decode();size=struct.unpack_from('<I',data,at+32)[0]&0x7fffffff;at+=36
        props[name]=data[at:at+size];at+=(size+3)&~3
    nested=[]
    for _ in range(children):
        child,at=node(data,at);nested.append(child)
    return (props,nested),at

def main():
    report=json.loads((HERE/'payload.json').read_text());runtime=json.loads((HERE/'runtime/report.json').read_text())
    boot_report=json.loads((HERE/'boot.json').read_text());prelink=json.loads((HERE/'prelink.json').read_text())
    before=HERE.parent/'2026-11-29-uke-wechat-impeller';old=json.loads((before/'prelink.json').read_text())
    assert prelink['missing']==old['missing'] and prelink['stubbed']==old['stubbed'] and prelink['closure']==old['closure']
    packed=vendor_boot.parse((HERE/'vendor_boot.img').read_bytes());stock=vendor_boot.parse((ROOT/'uke-images/vendor_boot.img').read_bytes())
    for key in ['dtb','bootconfig','vbmeta','ramdisk_address']:assert packed[key]==stock[key],key
    assert len(packed['table'])==len(stock['table'])
    for at in range(0,len(packed['table']),packed['table_entry']):assert packed['table'][at+8:at+packed['table_entry']]==stock['table'][at+8:at+stock['table_entry']]
    assert sha(packed['ramdisk'])==report['transport_sha256']
    boot=(HERE/'boot.img').read_bytes();assert sha(boot)==boot_report['image_sha256']
    assert boot[:8]==b'ANDROID!';ksize,rsize=struct.unpack_from('<II',boot,8);assert rsize==0
    transport=boot[4096:4096+ksize];decoder=zlib.decompressobj(31);image=decoder.decompress(transport)+decoder.flush();dtb=decoder.unused_data
    assert sha(transport)==boot_report['kernel_sha256'] and sha(dtb)==boot_report['dtb_sha256']
    assert sha(image[boot_report['shim_bytes']:])==boot_report['selected_fd_sha256']
    assert len(report['kernel_args'].encode())==report['kernel_args_bytes']<=1000
    args=dict(token.split('=',1) for token in report['kernel_args'].split() if '=' in token)
    assert args['diag']=='0' and args['gpu-trace']=='0' and args.get('uke-flight','0')=='0'
    assert report['gpu_addon_sha256']==runtime['addon_sha256'] and report['trust_cache_sha256']==runtime['trust_sha256']
    with tempfile.TemporaryDirectory(prefix='uke-seven-readback-') as temporary:
        tmp=Path(temporary);compressed=tmp/'transport.uefi';compressed.write_bytes(packed['ramdisk']);fat=tmp/'payload.img'
        subprocess.run([str(ramdisk.compressor(CORE,ROOT/'uefi-uke')),'-d','--uefi','-o',str(fat),str(compressed)],check=True,capture_output=True)
        assert sha(fat.read_bytes())==report['payload_sha256']
        def read(name):
            dest=tmp/name;subprocess.run(['mcopy','-i',str(fat),'::/EFI/UniXNU/Payloads/'+name,str(dest)],check=True,capture_output=True)
            data=dest.read_bytes();dest.unlink();return data
        adt=read('kernel.macho.adt');assert sha(adt)==report['adt_sha256'];(props,children),end=node(adt);assert end==len(adt)
        chosen=next(p for p,_ in children if p.get('name')==b'chosen\0')
        fixups=chosen['text-fixups'].rstrip(b'\0').split(b'\0')
        required=[b'WeChat,160b0000,cc2300d18c1140d1fe030daa8d0140f9,cc2300d18c0540d1fe030daa8d0140f9',b'WeChat,160b0010,ebff9f926b3140918c010b8a,8c7fff101f2003d51f2003d5']
        assert len(fixups)<=64 and all(fixups.count(f)==1 for f in required)
        addon=read('kernel.macho.gpuaddon');trust=read('kernel.macho.trustcache')
        assert sha(addon)==runtime['addon_sha256'] and sha(trust)==runtime['trust_sha256']
        assert sha(read('kernel.macho.sscassets'))==report['ssc_assets_sha256']
        kernel=hashlib.sha256(); feature_markers={b"cpufreq-hid-boost":False,b"mfb-observation %u %llu":False}
        for part in report['payload_kernel_parts']:
            data=read(part['name']);assert sha(data)==part['sha256'];kernel.update(data)
            for marker in feature_markers:feature_markers[marker] |= marker in data
        assert kernel.hexdigest()==report['payload_kernel_complete_sha256']
        assert all(feature_markers.values()),feature_markers
        (HERE/'kernel.macho.adt').write_bytes(adt)
    summary=dict(passed=True,hardware_tested=False,boot_sha256=sha(boot),vendor_boot_sha256=sha((HERE/'vendor_boot.img').read_bytes()),
        vendor_boot_bytes=(HERE/'vendor_boot.img').stat().st_size,kernel_sha256=report['kernel_sha256'],runtime=runtime['runtime'],
        plugin_cdhash=runtime['plugin_cdhash'],turnip_cdhash=runtime['turnip_cdhash'],kernel_args_bytes=report['kernel_args_bytes'],
        fixup_count=len(fixups),wechat_fixups_preserved=True,stock_vendor_metadata_preserved=True,uefi_firmware_readback=True,
        uefi_compression_roundtrip=True,fat_inputs_readback=True,kernel_parts_readback=True,ssc_assets_readback=True,
        prelink_missing_unchanged=True,retained_components_unchanged=True,hid_boost_and_full_observation_readback=True,independent_driver_segments=prelink['statistics']['segment_layout']['__UNIXNU_RW'],
        rollback_release=before.name)
    (HERE/'verification.json').write_text(json.dumps(summary,indent=2)+'\n')
    sums={name:sha((HERE/name).read_bytes()) for name in ['boot.img','vendor_boot.img','runtime/gpuaddon.bin','runtime/owner-trust.bundle']}
    (HERE/'SHA256SUMS').write_text(''.join(f'{digest}  {name}\n' for name,digest in sums.items()))
    print(json.dumps(summary,indent=2))
if __name__=='__main__':main()
