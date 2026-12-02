#!/usr/bin/env python3
"""Decode gpu.trace.bin, kernel.latency.bin and frames.trace from read-sheng-log.py's diag/files.

Times are kernel uptime microseconds. The kernel GPU ring holds submission,
retirement, display arrival, fence and latch, build identity and the render
server's sampled thread identities; the frame trace holds the rest.
"""
import argparse
from bisect import bisect_left
import json
from pathlib import Path
import struct

HEADER = struct.Struct('<IIIIQQ')
RECORD = struct.Struct('<QQII12Q')
FIELDS = {
 1: ('config', 'kind table_mode preemption input_bits output_bits priority_mode'),
 3: ('kernel_build', 'source_id'),
 10: ('submit', 'fence queue ring priority role loaded switching context submitted_us buffers'),
 11: ('retire', 'fence queue ring submitted_us gpu_start_ticks gpu_end_ticks stamped replays'),
 20: ('display', 'request phase pointer surface_object physical slot shown pending queued surface_id caller_thread caller_pid'),
 21: ('display_surface', 'request physical width height stride format allocation mapped_bytes'),
 22: ('display_fence', 'request reason target submitted retired elapsed_ns ring0 ring1 query_reason repeated_queries'),
 23: ('display_latch', 'request flush elapsed_ns shown pending copy_us fence_us admitted_us gap_us format frame'),
 36: ('turnip_pass', 'command pass mode width height colors samples flags format swap draws ns'),
 37: ('turnip_gmem_side', 'count site image format linear mutableen tile_swap view_swap view_mutable mrt_buf_info a2d_dest_info resolve_dest_info'),
 44: ('turnip_attachment', 'pass index mode image format view_swap view_mutable tile_mode load_store_unpadded samples mrt_buf_info'),
 63: ('thread', 'thread role name0 name1 name2 name3'),
 65: ('problem', 'part'),
 66: ('gpu_exec_interval', 'sample began_us ended_us busy_ticks level bandwidth_level epoch flags mismatch unstable reset vote_epoch'),
 67: ('gpu_exec_low', 'sample'),
 68: ('gpu_exec_high', 'sample'),
 69: ('gpu_shader_waits', 'sample'),
 70: ('recovery', 'fence completed replayed flags dead_reason guilty_ring loaded status fsr far fsynr ttbr0'),
 72: ('scanout_producer_ready', 'request fence'),
 73: ('submit_rejected', 'stage ib_index status handle iova bytes mapped_iova mapped_bytes detail'),
}
LATENCY_RECORD = struct.Struct('<QQII6Q')
LATENCY_FIELDS = {
 3: ('user_exception', 'exception code subcode pc lr sp'),
 4: ('gpu_vote', 'previous_level requested_level reason busy_percent needed_mhz accepted_level'),
 6: ('fault_state','fault fp sp far esr shared_cache_slide'),
 7: ('fault_registers','fault first x0 x1 x2 x3'),
 8: ('fault_frames','fault first pc0 pc1 pc2 pc3'),
 9: ('fault_images','fault shared_cache_slide dyld_info version images main_image'),
 10: ('fault_stack','fault first word0 word1 word2 word3'),
 11: ('fault_codes','fault exception code subcode pc lr'),
 12: ('fault_result','fault flags error frames delay_us stack_error'),
 14: ('task_identity','task task_pid name0 name1 name2 name3'),
 16: ('gpu_counter_config','counter select_reg countable low_reg generation selector_readback'),
 17: ('gpu_counter_values','sample first v0 v1 v2 v3'),
 18: ('gpu_counter_interval','sample began_us ended_us busy_ticks flags epoch'),
 19: ('gpu_counter_validity','sample selector_mismatch unstable reset epoch_before epoch_after'),
 22: ('signal_exit','subject_pid status reason_namespace reason_code current_thread_owner unused'),
 23: ('signal_description','subject_pid status part text0 text1 text2'),
 24: ('exit_process_name','subject_pid unused0 unused1 text0 text1 text2'),
 25: ('fault_cache_uuid','fault cache_base uuid0 uuid1 main_image unused'),
 26: ('fault_image_uuid','fault image uuid0 uuid1 index unused'),
 27: ('fault_uuid_result','fault total captured error limit unused'),
 28: ('thread_wait','capture state wait pc lr switches'),
 29: ('thread_wait_frames','capture first pc0 pc1 pc2 pc3'),
 30: ('thread_wait_peer','capture peer_pid peer_status stack_error unused0 unused1'),
 31: ('thread_wait_coverage','subject_pid visited recorded omitted lock_busy capacity'),
 32: ('thread_wait_kernel','capture first pc0 pc1 pc2 pc3'),
 34: ('capture_budget','normal_total normal_kept critical_total critical_kept unused0 unused1'),
 35: ('unnest','unnest start end pc lr sp'),
 36: ('unnest_kernel','unnest first_depth pc0 pc1 pc2 pc3'),
 38: ('gpu_iokit_external','client token phase locking elapsed_us status'),
 39: ('gpu_iokit_map','client token phase locking elapsed_us status'),
 41: ('gpu_level_share','level mhz percent top unused0 unused1'),
 42: ('flight_task_identity','shared_cache_slide name0 name1 name2 name3 unused'),
 43: ('flight_worker_wait','worker tid age_us lock_acquired state wait'),
}
RUNTIME_STAGES = {40:'memory_begin',41:'memory_pool',42:'memory_kib',43:'available_kib',
 44:'allocated',45:'reused',46:'memory_low',47:'memory_high',48:'cached_kib',49:'deferred_kib',
 50:'free_begin',51:'free_end',52:'release_queue_full',53:'complete_begin',54:'complete_state',
 55:'complete_handlers',56:'complete_retained',57:'complete_end'}

CPU_DETAIL_KINDS=dict(enumerate(('encoding','closure_release','completed_callback','buffer','texture','owner_deallocator','surface_release','function','library','compute_pipeline','render_pipeline','sampler','depth_stencil','event','fence','encoder','command_buffer','queue','heap','binary_archive','memory_owner'),1))
FRAME_RECORD=struct.Struct('<II4Q8I')
def frontend_details(blob):
    if len(blob)%FRAME_RECORD.size:raise ValueError('truncated frontend stream')
    rows=[]
    for at in range(0,len(blob),FRAME_RECORD.size):
        kind,seq,t0,t1,t2,t3,a,b,c,d,tid,cpu0,cpu1,tid2=FRAME_RECORD.unpack_from(blob,at)
        if kind==0 and d!=2:
            reason='zero-filled' if not any(FRAME_RECORD.unpack_from(blob,at)) else 'invalid-segment-header'
            if rows and rows[-1]['name']=='trace_gap' and rows[-1]['reason']==reason and rows[-1]['offset_bytes']+rows[-1]['bytes']==at:
                rows[-1]['bytes']+=FRAME_RECORD.size
            else:rows.append(dict(name='trace_gap',offset_bytes=at,bytes=FRAME_RECORD.size,reason=reason))
            continue
        if kind==0:
            rows.append(dict(name='frame_segment',us=t0,wall_us=t1,pid=b,version=d,
                             next_record=t2,overwritten_records=t3))
        elif kind==1:
            rows.append(dict(name='command_summary',sequence=seq,created_us=t0,committed_us=t1,scheduled_us=t2,completed_us=t3,
                             passes=a,draws=b,kpx=c,blits=d,creator_thread=tid,creator_cpu_begin=cpu0,creator_cpu_commit=cpu1,commit_thread=tid2))
        elif kind==3:
            rows.append(dict(name='wait_scheduled',us=t1,begin_us=t0,command=t2,runtime=t3,thread=tid,caller=a))
        elif kind==7:
            rows.append(dict(name='gpu_pass',us=t0,sequence=t1,width=a&65535,height=a>>16,mode=b&255,
                             colors=(b>>8)&255,flags=(b>>16)&255,draws=c&65535,format=c>>16,kpx=d,
                             gpu_begin_us=t2,gpu_end_us=t3,gpu_elapsed_us=t3-t2 if t3>=t2 and t2 else None,
                             gpu_clock='hardware counter; CPU alignment requires calibration'))
        elif kind==8:
            rows.append(dict(name='kernel_submit',us=t0,sequence=t1,fence=a,sync_wait_us=b,call_us=c,space_wait_us=d,busy=cpu0&65535))
        elif kind==12:
            rows.append(dict(name='runtime_stage',us=t0,runtime=t1,stage=a,argument=b,stage_sequence=c))
        elif kind==14:
            rows.append(dict(name='encode_batch',us=t0,batch=t1,queued_us=t2,phase=a,tasks=b,depth=c,thread=tid,
                             cpu_us=d if a==3 else None))
        elif kind==15:
            rows.append(dict(name='frontend_stage',us=t0,command=t1,commit=t2,batch=t3,phase=a,thread=b,surfaces=c,kib=d))
        elif kind==17:
            rows.append(dict(name='cpu_detail',sequence=seq,us=t0,operation=t1,command=t2,object=t3,
                             kind=a&65535,detail_name=CPU_DETAIL_KINDS.get(a&65535,'unknown'),phase=a>>16,thread=b,function=c|(d<<32),elapsed_us=cpu0,line=cpu1))
        elif kind==18:rows.append(dict(name='cpu_detail_link',us=t0,operation=t1,parent=t2,queued_us=t3,began_us=a|(b<<32)))
        elif kind==22:rows.append(dict(name='runtime_stage_wide',us=t0,runtime=t1,stage=a,argument=b))
        elif kind==13:
            rows.append(dict(name='gpu_pass_detail',us=t0,sequence=t1,fs_instructions=a&65535,fs_texture=a>>16,fs_sy=b&65535,fs_ss=b>>16,
                             fs_waves=c&255,fs_gprs=(c>>8)&255,samples=(c>>16)&255,depth_stencil=c>>24,bandwidth=d,vertices=tid,fs_hash=cpu0,
                             gmem_grid_tiles=cpu1&65535,panel_scissor_skipped_tiles=cpu1>>16,
                             panel_tile_result=tid2))
        elif kind==16:
            rows.append(dict(name='attachment',us=t0,command=t1,texture=t2,resolve=t3,pass_index=a,attachment=b,load=c&255,store=(c>>8)&255,
                             samples=c>>16,pixel_format=d,width=tid,height=cpu0,surface=cpu1,original_samples=tid2))
        elif kind in (24,25):
            names = ('instances','inline_splits','barrier_splits','tile_splits','memoryless_splits','pending_pipeline_splits',
                     'standins','standin_bytes','standin_copies','standin_draw_copies') if kind==24 else (
                     'in_place','pitched','refused_pitch','refused_image','shadowed','shadow_copies','shadow_texels_back','shadowed_targets')
            fields={names[a+i]:v for i,v in enumerate((t1,t2,t3)) if a+i<len(names)}
            rows.append(dict(name='runtime_pass_counts' if kind==24 else 'runtime_texture_counts',us=t0,first=a,fields=fields))
        elif kind==26:
            rows.append(dict(name='gpu_pass_clock',us=t0,frequency_hz=a,exact_rational=bool(b)))
        elif kind==27:
            rows.append(dict(name='scanout_producer',us=t0,runtime=t1,command=t2,
                             surface_id=a,format=b,width=c,height=d,thread=tid))
        elif kind==28:
            rows.append(dict(name='native_submit_fence',us=t0,runtime=t1,fence=a,driver_sequence=b,thread=tid))
        elif kind==29:
            rows.append(dict(name='scanout_image_sample',us=t0,command=t1,runtime=t2,fence=t3&0xffffffff,
                             surface_id=a,rgb_nonzero_mask=b,alpha_nonzero_mask=c,samples=d,thread=tid))
        elif kind==30:
            rows.append(dict(name='render_pass_image_sample',us=t0,command=t1,runtime=t2,pass_index=a,
                             surface_id=b,width=c,height=d,rgb_nonzero_mask=cpu0,alpha_nonzero_mask=cpu1,
                             samples=3,thread=tid))
        elif kind==23:
            rows.append(dict(name='render_mode_policy',us=t0,command=t1,pass_index=t2,
                             mode=a,width=b,height=c,transient_attachments=d))
        elif kind==19:
            raw=struct.pack('<3Q2I',t1,t2,t3,b,c)
            rows.append(dict(name='cpu_definition',key=t0,part=a,text=raw.split(b'\0')[0].decode('utf-8',errors='replace')))
    return rows

GPU_COUNTER_NAMES=('cp_clocks','uche_arbiter_stall','uche_latency_cycles','uche_latency_samples',
 'uche_tp_read_beats','uche_sp_read_beats','uche_tp_requests','tp_busy','tp_l1_requests','tp_l1_misses',
 'sp_busy','sp_alu_working','sp_tp_stall','sp_fs_full_alu','sp_icache_requests','sp_icache_misses',
 'sp_pixels','cmp_read_data','cmp_write_data')
GPU_SHADER_WAIT_NAMES=('sp_uche_stall','sp_rb_stall','sp_wave_context_cycles','sp_wave_wait_cycles',
 'sp_wave_long_sync_cycles','sp_wave_short_sync_cycles','sp_local_load_instructions',
 'sp_local_store_instructions','sp_fs_half_alu','sp_efu_working')
# v2 (marker 0x4252021f) reuses slot 13 for SP_STALL_CYCLES_VPC; everything else is the same.
GPU_SHADER_WAIT_NAMES_V2=('sp_uche_stall','sp_rb_stall','sp_wave_context_cycles','sp_wave_wait_cycles',
 'sp_wave_long_sync_cycles','sp_wave_short_sync_cycles','sp_vpc_stall',
 'sp_local_store_instructions','sp_fs_half_alu','sp_efu_working')

def latency_analysis(rows):
    counter_parts,previous,counters={},None,[]
    faults={};waits={};coverage=[];unnests={}
    for row in rows:
        kind,pid,us,f=row['kind'],row['pid'],row['us'],row['fields']
        if kind in (35,36):
            unnest=unnests.setdefault((pid,f['unnest']),dict(pid=pid,thread=row['thread'],unnest=f['unnest'],kernel={}))
            if kind==35:unnest.update(us=us,**{k:v for k,v in f.items() if k!='unnest'})
            else:
                first=f['first_depth']&255;unnest['kernel_depth']=f['first_depth']>>8
                unnest['kernel'].update((first+i,f['pc'+str(i)]) for i in range(4))
            continue
        if kind==17:
            part=counter_parts.setdefault(f['sample'],dict(values={}))
            part['values'].update((f['first']+i,f['v'+str(i)]) for i in range(4) if f['first']+i<len(GPU_COUNTER_NAMES))
        elif kind==18:counter_parts.setdefault(f['sample'],dict(values={}))['interval']=f
        elif kind==19:
            part=counter_parts.pop(f['sample'],dict(values={}));interval=part.get('interval')
            complete=interval and len(part['values'])==len(GPU_COUNTER_NAMES)
            result=dict(sample=f['sample'],scope='global_br',valid=False,validity=f,interval=interval)
            if complete and previous and previous['valid_end']:
                valid=(not interval['flags'] and not (f['selector_mismatch']|f['unstable']|f['reset']) and
                       f['epoch_before']==previous['epoch'] and f['epoch_after']==f['epoch_before'])
                elapsed=interval['ended_us']-previous['ended_us']
                deltas=[part['values'][i]-previous['values'][i] for i in range(len(GPU_COUNTER_NAMES))]
                valid=valid and elapsed>0 and min(deltas)>=0
                if valid:
                    d=dict(zip(GPU_COUNTER_NAMES,deltas));result.update(valid=True,elapsed_us=elapsed,delta=d,
                        cp_clocks_per_us=d['cp_clocks']/elapsed,tp_sp_read_bytes=32*(d['uche_tp_read_beats']+d['uche_sp_read_beats']))
            if complete:previous=dict(values=part['values'],epoch=f['epoch_after'],ended_us=interval['ended_us'],
                                      valid_end=not(interval['flags']&~1) and not(f['selector_mismatch']|f['unstable']))
            else:previous=None
            counters.append(result)
        elif kind in (6,7,8,9,10,11,12,25,26,27):
            if (pid,f['fault']) in unnests and kind in (8,9,12,25,26,27):
                unnest=unnests[pid,f['fault']]
                if kind==8:unnest.setdefault('frames',{}).update((f['first']+i,f['pc'+str(i)]) for i in range(4))
                elif kind==26:unnest.setdefault('images',[]).append(dict(**f,uuid=row.get('uuid')))
                else:unnest[row['name']]=dict(**f,uuid=row['uuid']) if 'uuid' in row else f
                continue
            fault=faults.setdefault((pid,f['fault']),dict(pid=pid,fault=f['fault'],registers={},frames={},stack={}))
            if kind in (7,8,10):
                target= fault['registers' if kind==7 else 'frames' if kind==8 else 'stack']
                prefix='x' if kind==7 else 'pc' if kind==8 else 'word'
                target.update((f['first']+i,f[prefix+str(i)]) for i in range(4))
            elif kind==26:fault.setdefault('images',[]).append(dict(**f,uuid=row.get('uuid')))
            elif kind==25:fault[row['name']]=dict(**f,uuid=row.get('uuid'))
            else:fault[row['name']]=f
        elif kind in (28,29,30,32):
            wait=waits.setdefault((pid,f['capture']),dict(pid=pid,thread=row['thread'],capture=f['capture'],frames={},kernel={}))
            if kind in (29,32):wait['frames' if kind==29 else 'kernel'].update((f['first']+i,f['pc'+str(i)]) for i in range(4))
            else:wait[row['name']]=f
        elif kind==31:coverage.append(dict(us=us,**f))
    return dict(gpu_counters=counters,faults=list(faults.values()),unnests=list(unnests.values()),
                waits=list(waits.values()),wait_coverage=coverage)

def touch_windows(blob,gap_us=250000,tail_us=500000):
    """Windows of touch activity from kernel.touch.bin: reports closer than gap_us (or the tail) join, each window runs tail_us past its last report.
    The latency analysis covers these windows only."""
    if len(blob)<16:raise ValueError('short touch header')
    magic,total,kept,_=struct.unpack_from('<4I',blob)
    if magic!=0x31484354 or len(blob)!=16+kept*8:raise ValueError('invalid touch stream')
    times=[t for (t,) in struct.iter_unpack('<Q',blob[16:])]
    windows=[]
    for t in times:
        if windows and t-windows[-1][1]<max(gap_us,tail_us):windows[-1][1]=t
        else:windows.append([t,t])
    return dict(total=total,kept=kept,first_us=times[0] if times else None,
                windows=[dict(begin_us=b,end_us=e+tail_us) for b,e in windows])

def in_windows(us,windows):
    return any(w['begin_us']<=us<=w['end_us'] for w in windows)

def latency_records(blob):
    if len(blob)<16:raise ValueError('short latency header')
    magic,total,kept,dropped=struct.unpack_from('<4I',blob)
    if magic!=0x3154414c or kept>524288 or len(blob)!=16+kept*LATENCY_RECORD.size:
        raise ValueError('invalid latency stream')
    rows=[]
    for at in range(16,len(blob),LATENCY_RECORD.size):
        us,tid,kind,pid,*values=LATENCY_RECORD.unpack_from(blob,at)
        name,names=LATENCY_FIELDS.get(kind,('unknown',''))
        row=dict(us=us,thread=tid,kind=kind,pid=pid,name=name,fields=dict(zip(names.split(),values)))
        if kind not in LATENCY_FIELDS:row['raw']=values
        if kind in (23,24):row['text']=struct.pack('<3Q',*values[3:]).split(b'\0')[0].decode('utf-8',errors='replace')
        if kind in (25,26):row['uuid']=struct.pack('<2Q',*values[2:4]).hex()
        if kind==14:row['text']=struct.pack('<4Q',*values[2:]).split(b'\0')[0].decode('utf-8',errors='replace')
        if kind==42:row['text']=struct.pack('<4Q',*values[1:5]).split(b'\0')[0].decode('utf-8',errors='replace')
        rows.append(row)
    rows.sort(key=lambda r:r['us'])
    result=dict(total=total,kept=kept,dropped=dropped,overwritten=max(0,total-524288))
    summary=next((r['fields'] for r in reversed(rows) if r['kind']==34),None)
    if summary:
        result.update(capture_budget=summary,
                      overwritten=max(0,summary['normal_total']-491519)+max(0,summary['critical_total']-32768),
                      not_retained=summary['normal_total']+summary['critical_total']-summary['normal_kept']-summary['critical_kept'])
    return result,rows



def records(blob):
    if len(blob) < HEADER.size:
        raise ValueError('truncated GPU trace header')
    magic, version, size, count, issued, dropped = HEADER.unpack_from(blob)
    if (magic, version, size) != (0x31545047, 1, RECORD.size):
        raise ValueError('unsupported GPU trace ABI')
    if count > 65536 + 4096 or len(blob) != HEADER.size + count * size:
        raise ValueError('invalid GPU trace length')
    seen = set()
    rows = []
    for offset in range(HEADER.size, len(blob), size):
        seq, us, event, pid, *values = RECORD.unpack_from(blob, offset)
        key = (seq, us, event, pid, *values)
        if key in seen:
            continue
        seen.add(key)
        name, names = FIELDS.get(event, ('unknown', ''))
        row = dict(sequence=seq, us=us, event=event, name=name, pid=pid,
                   fields=dict(zip(names.split(), values)), raw=values)
        if event in (20, 21, 22, 23, 72):
            row['display'] = 'displayport' if values[0] & (1 << 32) else 'internal'
        if event == 63:
            row['text'] = struct.pack('<4Q', *values[2:6]).split(b'\0')[0].decode('utf-8', errors='replace')
        if event == 65:
            row['text'] = struct.pack('<11Q', *values[1:12]).split(b'\0')[0].decode('utf-8', errors='replace')
        rows.append(row)
    rows.sort(key=lambda row: (row['us'], row['sequence']))
    return dict(issued=issued, dropped=dropped, records=len(rows)), rows


def execution_windows(rows):
    """Consecutive global GPU snapshots with matching hardware/clock epochs."""
    parts = {}
    for row in rows:
        if row['event'] in (66, 67, 68, 69):
            parts.setdefault(row['fields']['sample'], {})[row['event']] = row
    base_names = GPU_COUNTER_NAMES + ('ccu_gmem_read', 'ccu_gmem_write')
    retired = sorted((row for row in rows if row['event'] == 11), key=lambda row: row['fields']['submitted_us'])
    submitted = [r['fields']['submitted_us'] for r in retired]
    previous = None
    windows = []
    for ident, sample in sorted(parts.items()):
        if not {66, 67, 68} <= sample.keys():
            previous = None
            continue
        interval = sample[66]['fields']
        values = sample[67]['raw'][1:12] + sample[68]['raw'][1:11]
        scope = 'absent'
        plan_marker = 0
        names = base_names
        if 69 in sample:
            marker = sample[69]['raw'][11]
            if marker not in (31, 0x4252001f, 0x4252021f):
                previous = None
                continue
            scope = 'br' if marker in (0x4252001f, 0x4252021f) else 'bv_legacy'
            plan = GPU_SHADER_WAIT_NAMES_V2 if marker == 0x4252021f else GPU_SHADER_WAIT_NAMES
            names += tuple(('bv_' if scope == 'bv_legacy' else '') + name for name in plan)
            values += sample[69]['raw'][1:11]
            # A window must not join samples of two plans: slot 13 means something else in v2.
            plan_marker = marker
        valid_end = (not interval['flags'] & ~1 and not (interval['mismatch'] | interval['unstable'])
                     and 0 <= interval['ended_us'] - interval['began_us'] <= 1000)
        if valid_end and previous and ident == previous[0]['sample'] + 1:
            first, old, old_scope, old_marker = previous
            elapsed = interval['ended_us'] - first['ended_us']
            same_epoch = (len(values) == len(old) and scope == old_scope and plan_marker == old_marker and
                          all(interval[k] == first[k] for k in ('epoch', 'level', 'bandwidth_level', 'vote_epoch')))
            busy_ticks = interval['busy_ticks'] - first['busy_ticks']
            delta = [v - w for v, w in zip(values, old)]
            if (not interval['flags'] and not interval['reset'] and same_epoch and
                    16000 <= elapsed <= 80000 and 0 <= busy_ticks <= elapsed * 20 and min(delta) >= 0):
                busy_fraction = min(1, busy_ticks / (19.2 * elapsed))
                row = dict(begin_us=first['ended_us'], end_us=interval['ended_us'],
                           sample=ident, busy_fraction=busy_fraction, level=interval['level'],
                           bandwidth_level=interval['bandwidth_level'], delta=dict(zip(names, delta)),
                           sample_read_us=interval['ended_us']-interval['began_us'], counter_count=len(values),
                           shader_wait_scope=scope)
                if scope == 'br':
                    row['shader_waits_active'] = any(delta[21:])
                    row['shader_waits_valid'] = bool(any(delta[21:]) and delta[10] > 0)
                if busy_fraction >= .90 and delta[0] > 0:
                    row['effective_cp_cycles_per_us'] = delta[0] / elapsed
                first_job = bisect_left(submitted, row['begin_us'])
                after_job = bisect_left(submitted, row['end_us'])
                row['contained_retirements'] = []
                for entry in retired[first_job:after_job]:
                    f = entry['fields']
                    if (entry['us'] <= row['end_us'] and not f['replays'] and
                            f['stamped'] == 31 and 0 < f['gpu_start_ticks'] < f['gpu_end_ticks']):
                        row['contained_retirements'].append(dict(fence=f['fence'], pid=entry['pid'],
                            submitted_us=f['submitted_us'], retired_us=entry['us'],
                            gpu_elapsed_us=(f['gpu_end_ticks']-f['gpu_start_ticks'])/19.2))
                windows.append(row)
        previous = (interval, values, scope, plan_marker) if valid_end else None
    return dict(scope='global_br', snapshots=len(parts), valid_windows=len(windows),
                highly_busy_windows=sum('effective_cp_cycles_per_us' in r for r in windows), windows=windows)


def display_timings(rows, windows=None):
    """Join each observed latch to its display request and global target fence."""
    retired_jobs = {row['fields']['fence']: row for row in rows if row['event'] == 11}
    requests = {}
    previous_panel_latch = None
    previous_panel_request = None
    for row in rows:
        if row['event'] not in (20, 22, 23):
            continue
        fields = row['fields']
        request = fields['request']
        if not request:
            continue
        display = row['display']
        state = requests.setdefault(request, {})
        if row['event'] == 20:
            phase = fields['phase']
            if phase == 1:
                state.setdefault('validated_us', row['us'])
                state['surface_id'] = fields['surface_id']
            elif phase == 2:
                state.setdefault('fence_start_us', row['us'])
            elif phase == 4:
                state.update(flip_us=row['us'], flip_physical=fields['physical'])
            elif phase == 6:
                requests.pop(request)
            if display != 'internal' or phase != 5 or 'latch' not in state:
                continue
            # The panel writes phase 5 after its final poll, including timeouts.
            row = state.pop('latch')
            fields = row['fields']
        elif row['event'] == 22:
            if fields['reason'] == 1:
                state.update(fence_ready_us=row['us'], fence_target=fields['target'])
            continue
        elif display == 'internal':
            state['latch'] = row
            continue

        us = row['us']
        latch_us = fields['elapsed_ns'] / 1000
        confirmed = True if display == 'displayport' or latch_us < 50000 or not fields['flush'] else None
        timing = dict(display=display, request=request, latch_observed_us=us,
                      latch_confirmed=confirmed, latch_wait_us=latch_us,
                      during_touch=None if windows is None else in_windows(us, windows))
        if 'validated_us' in state:
            timing['validated_to_latch_us'] = us - state['validated_us']
        if 'fence_target' in state:
            target = state['fence_target']
            timing['global_fence_target'] = target
            if 'fence_start_us' in state:
                timing['fence_wait_us'] = state['fence_ready_us'] - state['fence_start_us']
            if target and (job := retired_jobs.get(target)):
                job_fields = job['fields']
                timing['global_fence_target_job'] = dict(
                    pid=job['pid'], ring=job_fields['ring'], replays=job_fields['replays'],
                    submit_to_retire_us=job['us'] - job_fields['submitted_us'])
                start, end = job_fields['gpu_start_ticks'], job_fields['gpu_end_ticks']
                if not job_fields['replays'] and job_fields['stamped'] == 31 and 0 < start < end:
                    timing['global_fence_target_job']['gpu_elapsed_us'] = (end - start) / 19.2
        if display == 'displayport':
            timing.update(copy_us=fields['copy_us'], fence_wait_us=fields['fence_us'],
                          validated_to_worker_queue_us=fields['admitted_us'], frame=fields['frame'])
            if fields['gap_us']:
                timing['interval_us'] = fields['gap_us']
        else:
            timing.update(flush=fields['flush'], surface_id=state.get('surface_id'),
                          flip_us=state.get('flip_us'), flip_physical=state.get('flip_physical'),
                          previous_slot=fields['shown'], pending_slot=fields['pending'])
            if confirmed:
                timing['previous_confirmed_request'] = previous_panel_request
                if previous_panel_request is not None:
                    timing['request_went_backwards'] = request < previous_panel_request
                    timing['request_repeated'] = request == previous_panel_request
                previous_panel_request = request
            if confirmed and previous_panel_latch is not None:
                timing['interval_us'] = us - previous_panel_latch
            previous_panel_latch = us if confirmed else None
        yield timing


def decode(directory, out):
    out.mkdir(parents=True, exist_ok=True)
    summary = {}
    rows = []
    trace = directory / 'gpu.trace.bin'
    if trace.exists():
        summary['trace'], rows = records(trace.read_bytes())
        (out / 'events.jsonl').write_text(''.join(json.dumps(row)+'\n' for row in rows))
        perf = execution_windows(rows)
        if perf['snapshots']:
            (out / 'execution-windows.json').write_text(json.dumps(perf, indent=2) + '\n')
            summary['execution'] = {k: v for k, v in perf.items() if k != 'windows'}
        touch = directory / 'kernel.touch.bin'
        windows = touch_windows(touch.read_bytes())['windows'] if touch.exists() else None
        counts = {}
        panel_order = dict(confirmed=0, unconfirmed=0, backwards=0, repeated=0,
                           fallback_attempts=0, blank_requests=0)
        for row in rows:
            if row['event'] == 20 and row['display'] == 'internal':
                if row['fields']['phase'] == 7:
                    panel_order['fallback_attempts'] += 1
                elif row['fields']['phase'] == 8:
                    panel_order['blank_requests'] += 1
        with (out / 'display-timing.jsonl').open('w') as stream:
            for timing in display_timings(rows, windows):
                stream.write(json.dumps(timing) + '\n')
                display = timing['display']
                counts[display] = counts.get(display, 0) + 1
                if display == 'internal':
                    panel_order['confirmed' if timing['latch_confirmed'] else 'unconfirmed'] += 1
                    panel_order['backwards'] += timing.get('request_went_backwards', False)
                    panel_order['repeated'] += timing.get('request_repeated', False)
        summary['display_latch_samples'] = counts
        summary['panel_request_order'] = panel_order
    (out / 'summary.json').write_text(json.dumps(summary, indent=2)+'\n')
    return summary


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    result = decode(args.directory, args.out or args.directory.parent / 'gpu')
    print(json.dumps(result.get('trace', {})))
