#!/usr/bin/env python3
"""Build the opt-in pram log writer against this source kernel's actual ABI."""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/uke-last-log'
OUT.mkdir(parents=True, exist_ok=True)

STARTUP_RECORD = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
KERN_EXEC_RECORD = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json'

# CONFIG_XNU_LOG_USERDATA=y in the defconfig becomes XNU_LOG_USERDATA=1 here. With it, UkeLastLog.c
# compiles the userdata half too: the 16 KiB record it appends to the last 32 MiB of userdata every
# two seconds, through the three native_ufs_log_* calls that build-ufs-log.py's archive defines. The
# half stays out of the pram-only configurations (CONFIG_XNU_BOOT_LOG without the switch), where
# nothing defines those symbols and the object would fail the link.
USERDATA_LOG = os.environ.get('XNU_LOG_USERDATA') == '1'
# With the source-storage driver in the kernel (CONFIG_XNU_SOURCE_STORAGE=y) that driver already
# exports native_ufs_log_open/write/sync against the controller it owns, so the writer must not
# attach a second transport: UkeLastLog.c then compiles a no-op ufs_log_start() instead of the
# freestanding one, and the window goes through the driver.
DRIVER_MANAGED_LOG = os.environ.get('XNU_SOURCE_STORAGE') == '1'


def compile_source(source, record_name, obj, extra=()):
    record = json.loads((ROOT / record_name).read_text().strip().rstrip(','))
    command = []
    args = record['arguments']
    i = 0
    while i < len(args):
        arg = args[i]
        if arg == record['file']:
            command.append(str(source))
        elif arg in ('-o', '-MF', '-MT', '-MJ'):
            if arg == '-o':
                command += ['-o', str(obj)]
            i += 1
        elif arg == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not arg.startswith('-W'):
            command.append(arg)
        i += 1
    command += ['-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror', *extra]
    subprocess.run(command, cwd=record['directory'], check=True, timeout=120)
    (OUT / (obj.stem + '-compile-command.json')).write_text(json.dumps(command, indent=2) + '\n')
    return hashlib.sha256(source.read_bytes()).hexdigest(), hashlib.sha256(obj.read_bytes()).hexdigest()


sources = [
    # uke_mark() writes the 32-byte boot-mark slots in an ml_io_map()ed Device window, and XNU runs
    # SCTLR_EL1.A=1. The -O2 backend turned the zero-fill tail into `str wzr,[x8,x9]`; a 26-character
    # "ADV:NONE ..." mark then faulted at uke_mark+0xa8 with esr 0x96000061 / FAR ending in 0x2da.
    # The source is volatile byte stores now, and -mstrict-align is the same backend guarantee
    # UkeAdvLogger.c already carries (b257 was the same class of bug).
    ('UkeLastLog.c', STARTUP_RECORD, 'UkeLastLog.o',
     (['-DUKE_LOG_USERDATA=1'] if USERDATA_LOG else []) +
     (['-DUKE_LOG_DRIVER_MANAGED=1'] if USERDATA_LOG and DRIVER_MANAGED_LOG else []) +
     ['-mstrict-align']),
    ('BootWatchdogPolicy.c', KERN_EXEC_RECORD, 'BootWatchdogPolicy.o', []),
    ('CrashLogProbe.c', KERN_EXEC_RECORD, 'CrashLogProbe.o', []),
    # Appends the message buffer to the firmware's Advanced Logger window (fixed address, no storage).
    #
    # -mstrict-align is a correctness flag here, not a tuning one. XNU runs arm64 with SCTLR_EL1.A set,
    # so any misaligned access faults, while the firmware's record layout puts DebugLevel at offset 6 and
    # TimeStamp at 10. b257 wrote those fields with byte stores and the compiler re-merged them into
    # `stur wzr,[x22,#0x6]` / `stur xzr,[x22,#0x22]`: legal on ARMv8 for normal memory, fatal under
    # SCTLR_EL1.A, and the boot died with esr 0x96000061 and FAR ending in 6. The source uses volatile
    # byte accesses as well, so both the language and the backend refuse to invent a wide store.
    ('UkeAdvLogger.c', STARTUP_RECORD, 'UkeAdvLogger.o', ['-mstrict-align']),
]

# The storage runtime compiles three of these files itself, into the same kernel link.
#
# build-sheng-source-storage.py puts libShengSourceStorage.a into the link (through
# build-xnu-4k-baseline.sh:678-683, since CONFIG_XNU_NATIVE_UFS is on), and for a board with its own
# writer it adds UkeLastLog.c and CrashLogProbe.c to it, plus BootWatchdogPolicy.c — the same units this
# script compiles from the same sources. Two force-loaded archives that both define those symbols are a
# duplicate-symbol link error, so the archive keeps only what the storage runtime does not build:
# UkeAdvLogger.c. That split is uke's own: Allenwdk/UniXNU-uke ships no
# build-boot-log.py step at all and lets the storage runtime own the writer.
#
# The report the adapter writes is the evidence the storage runtime ran for this build (it is written at
# the very end of the adapter, after the archive is in place), and archive order guarantees it exists by
# the time this step runs: board.toml [kernel] archives names build-sheng-source-storage.py before
# build-boot-log.py. Without it — any configuration that does not select the source runtime — every file
# here is compiled, as before.
STORAGE_REPORT = ROOT / 'build/sheng-source-storage/report.json'
OWNED_BY_STORAGE = {'UkeLastLog.c', 'BootWatchdogPolicy.c', 'CrashLogProbe.c'}
if STORAGE_REPORT.is_file():
    skipped = [name for name, _, _, _ in sources if name in OWNED_BY_STORAGE]
    sources = [entry for entry in sources if entry[0] not in OWNED_BY_STORAGE]
    print(f'the storage runtime owns {", ".join(skipped)}; '
          f'libUkeLastLog.a keeps {", ".join(name for name, _, _, _ in sources)}')
report = {'userdata_log': USERDATA_LOG}
objects = []
for name, record, obj_name, extra in sources:
    # The kit appears as kits/uke inside the build tree, but the archive scripts run
    # with the device checkout as ROOT, where those sources are in package/.
    source = ROOT / 'kits/uke' / name
    if not source.is_file():
        source = ROOT / 'package' / name
    obj = OUT / obj_name
    source_sha, object_sha = compile_source(source, record, obj, extra)
    report[name] = {'source_sha256': source_sha, 'object_sha256': object_sha}
    objects.append(obj)

# The GPU addon is not linked into the kernel: build-gpu-addon-blob.py packs it
# for the payload (board.toml [payload] gpu_addon), the DarwinBoot loader hands
# it over as /chosen/memory-map/GpuAddon and kern_exec.c stages the files
# (scripts/make-gpu-addon.py format). The kernel keeps the weak empty
# definitions in kern_exec.c for images without an addon.

archive = OUT / 'libUkeLastLog.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)], check=True, timeout=30)
report['archive_sha256'] = hashlib.sha256(archive.read_bytes()).hexdigest()
report['hardware_execution'] = False
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print('PASS: strict source-kernel ARM64 pram writer, watchdog policy and crash probe build'
      + (', with the userdata log half' if USERDATA_LOG else ' (pram only)'))
