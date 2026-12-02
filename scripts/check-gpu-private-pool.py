#!/usr/bin/env python3
"""Execute the prepared kernel's real reservation/adoption functions with page-owner peers."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--tree', type=Path, required=True)
args = parser.parse_args()
source = (args.tree / '.cache/xnu-work/osfmk/arm64/machine_routines.c').read_text()
start = source.index('uint64_t ml_gpu_pool_base, ml_gpu_pool_size;')
end = source.index('STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, ml_adopt_outside_memory);', start)
code = source[start:end].replace('__startup_func', '')
peer = r'''
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
typedef uint64_t pmap_paddr_t;
typedef uint64_t ppnum_t;
typedef int kern_return_t;
#define PAGE_SIZE 4096
#define KERN_SUCCESS 0
#define KERN_PROTECTION_FAILURE 2
#define atop(x) ((x)/PAGE_SIZE)
#define ptoa_64(x) ((uint64_t)(x)*PAGE_SIZE)
static uint32_t enabled=1,mib=1,probes,adopted_pages,vm_pages;
static uint64_t bad=~0ULL;
static uint64_t max_mem,max_mem_actual,mem_actual,sane_size;
static struct { uint64_t max_mem; } machine_info;
static uint32_t ml_outside_memory_pages,ml_outside_memory_refused;
static uint64_t ranges[][2]={{0x10000000,0x10200000},{0x11000000,0x11200000}};
static bool arm_vm_outside_range(unsigned i,uint64_t *base,uint64_t *end) {
    if(i>=2)return false;*base=ranges[i][0];*end=ranges[i][1];return true;
}
static void PE_parse_boot_argn(const char *key,uint32_t *out,unsigned size) {
    (void)size;if(!strcmp(key,"gpu-pool"))*out=enabled;
    if(!strcmp(key,"gpu-pool-mb"))*out=mib;
}
kern_return_t pmap_probe_outside_page(ppnum_t pn){++probes;return pn*4096==bad?2:0;}
extern uint64_t ml_gpu_pool_base,ml_gpu_pool_size;
static kern_return_t pmap_adopt_outside_page(ppnum_t pn) {
    uint64_t pa=pn*4096;
    assert(!ml_gpu_pool_size || pa<ml_gpu_pool_base || pa>=ml_gpu_pool_base+ml_gpu_pool_size);
    ++adopted_pages;return 0;
}
static void vm_page_create_canonical(ppnum_t pn){(void)pn;++vm_pages;}
'''
main = r'''
static void reset(void) {
    ml_gpu_pool_base=ml_gpu_pool_size=0;probes=adopted_pages=vm_pages=0;
    max_mem=max_mem_actual=mem_actual=sane_size=machine_info.max_mem=0;bad=~0ULL;
}
int main(void) {
    reset();enabled=1;mib=1;ml_adopt_outside_memory();
    assert(ml_gpu_pool_base==0x10100000 && ml_gpu_pool_size==0x100000);
    assert(probes==256 && vm_pages==768 && adopted_pages==768 && ml_outside_memory_pages==768);
    reset();enabled=0;ml_adopt_outside_memory();assert(!probes && vm_pages==1024);
    reset();enabled=1;mib=513;ml_adopt_outside_memory();assert(!probes && vm_pages==1024);
    reset();mib=128;ml_adopt_outside_memory();assert(!probes && vm_pages==1024);
    reset();mib=1;bad=0x10102000;ml_adopt_outside_memory();
    assert(ml_gpu_pool_base==0x11100000 && vm_pages==768 && probes==259);
    reset();mib=0;ml_adopt_outside_memory();assert(!probes && vm_pages==1024);
    puts("PASS: GPU/VM ownership disjoint; failed probes, disabled/oversize/empty reservations, fallback ranges");
}
'''
with tempfile.TemporaryDirectory(prefix='uke-gpu-pool-') as tmp:
    path = Path(tmp) / 'pool.c'
    path.write_text(peer + code + main)
    binary = Path(tmp) / 'pool'
    subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-Wno-misleading-indentation',str(path),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)

pmap = (args.tree / '.cache/xnu-work/osfmk/arm/pmap/pmap.c').read_text()
start = pmap.index('static kern_return_t\npmap_prepare_outside_page(')
end = pmap.index('\n/*', start)
pmap_code = pmap[start:end]
peer = r'''
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint64_t pmap_paddr_t,vm_map_address_t,vm_offset_t,pt_entry_t;
typedef unsigned ppnum_t;
typedef int kern_return_t,pt_attr_t;
static uint64_t valid[1];
static uint64_t *vm_outside_valid=valid,entry;
static const uint64_t vm_outside_first_phys=0x10000000,vm_outside_last_phys=0x10040000;
static bool readable=true;
static int kernel_pmap;
#define PAGE_SIZE 4096
#define ptoa(x) ((uint64_t)(x)*PAGE_SIZE)
#define atop(x) ((x)/PAGE_SIZE)
#define os_atomic_load(p,o) (*(p))
#define os_atomic_or(p,v,o) (*(p)|=(v))
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 1
#define KERN_ALREADY_IN_SET 2
#define KERN_PROTECTION_FAILURE 3
#define PT_ENTRY_NULL ((pt_entry_t *)0)
#define ARM_PTE_EMPTY 0
#define ARM_PTE_TYPE_VALID 1
#define ARM_PTE_AF 2
#define ARM_PTE_SH(x) 4
#define ARM_PTE_ATTRINDX(x) 8
#define ARM_PTE_AP(x) 16
#define ARM_PTE_NX 32
#define ARM_PTE_PNX 64
#define __improbable(x) (x)
#define panic(...) abort()
static uint64_t phystokv(uint64_t pa){return pa;}
static const pt_attr_t *pmap_get_pt_attr(int p){(void)p;return &kernel_pmap;}
static unsigned pt_attr_leaf_level(const pt_attr_t *p){(void)p;return 3;}
static pt_entry_t *pmap_pte(int p,uint64_t va){(void)p;(void)va;return &entry;}
static int pmap_expand(int p,uint64_t va,unsigned a,unsigned b){(void)p;(void)va;(void)a;(void)b;return 0;}
static uint64_t pa_to_pte(uint64_t pa){return pa;}
static void write_pte_strong(uint64_t *p,uint64_t v){*p=v;}
static void flush_mmu_tlb_region(uint64_t va,unsigned bytes){(void)va;(void)bytes;}
bool ml_memory_probe(vm_offset_t va){(void)va;return readable;}
'''
main = r'''
int main(void) {
 unsigned pn=vm_outside_first_phys/PAGE_SIZE;
 assert(pmap_probe_outside_page(pn)==0 && !valid[0] && !entry);
 readable=false;assert(pmap_probe_outside_page(pn)==3 && !valid[0] && !entry);
 readable=true;assert(pmap_adopt_outside_page(pn)==0 && valid[0]==1 && entry);
 assert(pmap_probe_outside_page(pn)==2);
 assert(pmap_probe_outside_page(pn-1)==1);
 puts("PASS: actual pmap probe cleans mappings and preserves VM ownership bitmap");
}
'''
with tempfile.TemporaryDirectory(prefix='uke-gpu-pmap-') as tmp:
    path = Path(tmp) / 'pmap.c'
    path.write_text(peer + pmap_code + main)
    binary = Path(tmp) / 'pmap'
    subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror',str(path),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
