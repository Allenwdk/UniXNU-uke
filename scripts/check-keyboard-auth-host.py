#!/usr/bin/env python3
"""Exercise real WN8030 authentication and TA transport under ASan/UBSan."""
from pathlib import Path
import subprocess,tempfile,runpy,json,shutil,resource
r=Path(__file__).resolve().parents[1]
common=r.parent/'UniXNU-sm7675-common/kits/Sm7675Platform/remoteproc'
flags=['-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined']
with tempfile.TemporaryDirectory(prefix='uke-keyboard-auth-') as tmp:
 p=Path(tmp)
 subprocess.run(['cc','-std=c11',*flags,'-c',r/'package/Wn8030.c','-o',p/'wn.o'],check=True)
 subprocess.run(['c++','-std=c++17',*flags,r/'package/tests/keyboard_auth_host.cpp',p/'wn.o','-o',p/'protocol'],check=True)
 subprocess.run([p/'protocol'],check=True)
 for name in ['IOKit/IOBufferMemoryDescriptor.h','IOKit/IOLib.h','kern/locks.h','kern/thread.h','kern/clock.h','sys/random.h']:
  f=p/name;f.parent.mkdir(parents=True,exist_ok=True);f.touch()
 source=(r/'package/UkeKeyboardAuth.cpp').read_text().replace('__asm__ volatile("dsb sy":::"memory");','std::atomic_thread_fence(std::memory_order_seq_cst);')
 fixture=(r/'package/tests/keyboard_devauth_host.cpp').read_text().replace('// PRODUCTION_BACKEND',source)
 fixture=fixture.replace('#include "UkeQteeAuth.inc"',(r/'package/UkeQteeAuth.inc').read_text().replace('__asm__ volatile("dsb sy":::"memory");','std::atomic_thread_fence(std::memory_order_seq_cst);'))
 (p/'transport.cpp').write_text(fixture)
 subprocess.run(['c++','-std=c++17',*flags,'-Wno-unused-function','-I',p,'-I',r/'package','-I',common,p/'transport.cpp','-o',p/'transport'],check=True)
 subprocess.run([p/'transport'],check=True)
 # A direct-memory mock would hide missing cache transitions. Remove the
 # modeled publication/acquisition and require the same fixture to fail.
 broken=fixture.replace('qtee_cache_model(m.data,m.bytes,publish);','(void)m; (void)publish;')
 (p/'broken-cache.cpp').write_text(broken)
 subprocess.run(['c++','-std=c++17',*flags,'-Wno-unused-function','-I',p,'-I',r/'package','-I',common,p/'broken-cache.cpp','-o',p/'broken-cache'],check=True)
 def no_core():resource.setrlimit(resource.RLIMIT_CORE,(0,0))
 negative=subprocess.run([p/'broken-cache'],cwd=p,stdout=subprocess.PIPE,stderr=subprocess.PIPE,preexec_fn=no_core)
 assert negative.returncode!=0, 'missing cache transitions escaped the dual-view regression'
 print('PASS missing cache publication/acquisition is rejected by independent secure-memory view')
 broken_map=fixture.replace('w[8]=mapping;result=0;', 'w[5]=20;w[8]=mapping;result=0;')
 assert broken_map!=fixture
 (p/'broken-map.cpp').write_text(broken_map)
 subprocess.run(['c++','-std=c++17',*flags,'-Wno-unused-function','-I',p,'-I',r/'package','-I',common,p/'broken-map.cpp','-o',p/'broken-map'],check=True)
 negative=subprocess.run([p/'broken-map'],cwd=p,stdout=subprocess.PIPE,stderr=subprocess.PIPE,preexec_fn=no_core)
 assert negative.returncode!=0,'20-byte map response shrink escaped the native-ABI regression'
 print('PASS shrinking the OEM 24-byte mapping result is rejected')
 reused=fixture.replace('w[8]=mapping;result=0;', 'w[8]=target;result=0;')
 assert reused!=fixture
 (p/'reused-map.cpp').write_text(reused)
 subprocess.run(['c++','-std=c++17',*flags,'-Wno-unused-function','-I',p,'-I',r/'package','-I',common,p/'reused-map.cpp','-o',p/'reused-map'],check=True)
 negative=subprocess.run([p/'reused-map'],cwd=p,stdout=subprocess.PIPE,stderr=subprocess.PIPE,preexec_fn=no_core)
 assert negative.returncode!=0,'reusing the region ID for a returned mapping escaped regression'
 print('PASS returning the region capability as its own mapping is rejected')
 clobbered_io=fixture.replace('{nullptr,0,0},{nullptr,0,0},{nullptr,0,0},{nullptr,0,0}};',
                              '{nullptr,0,kWireObject},{nullptr,0,0},{nullptr,0,0},{nullptr,0,0}};')
 assert clobbered_io!=fixture
 (p/'clobbered-io.cpp').write_text(clobbered_io)
 subprocess.run(['c++','-std=c++17',*flags,'-Wno-unused-function','-I',p,'-I',r/'package','-I',common,p/'clobbered-io.cpp','-o',p/'clobbered-io'],check=True)
 negative=subprocess.run([p/'clobbered-io'],cwd=p,stdout=subprocess.PIPE,stderr=subprocess.PIPE,preexec_fn=no_core)
 assert negative.returncode!=0,'passing kWireObject to QSEEComCompat escaped regression'
 print('PASS passing kWireObject to QSEEComCompat (clobbering req[0..7]) is rejected')


 assets=runpy.run_path(str(r/'scripts/keyboard-auth-assets.py'));manifest=json.loads((r/'package/KeyboardAuthFirmware.json').read_text())
 blob,mdt=assets['pack'](r/'.cache/firmware/devauth',manifest);assert mdt<len(blob)<1024*1024
 shutil.copytree(r/'.cache/firmware/devauth',p/'firmware');f=p/'firmware/devauth.b01';f.write_bytes(f.read_bytes()[:-1])
 try:assets['pack'](p/'firmware',manifest)
 except ValueError:pass
 else:raise AssertionError('corrupt signed TA accepted')
 print('PASS pinned signed OEM TA segments and tamper rejection')
