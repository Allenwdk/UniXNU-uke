// SPDX-License-Identifier: MIT
// Keep a persistent dump of the kernel message buffer in the reserved pram.
// The low half keeps the embedded-panic FUNK record that the next XNU boot
// prints; the high half is a ramoops-compatible console ring
// (persistent_ram_buffer, sig 0x43474244) that a reader can expose at
// /sys/fs/pstore/console-ramoops-0. Enabled with sheng-log=1. The pram half is
// the only thing written directly. New message bytes are also appended to the
// userdata log window through NativeUfs, which makes them readable from
// recovery. Apart from those two the writer never allocates, changes
// translation, or touches a device register.
#if __has_include(<arm/uke_cpu_stall.h>)
#include <arm/uke_cpu_stall.h>
#endif
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/appleapiopts.h>
#include <mach/vm_types.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <kern/sched.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/msgbuf.h>
#include <IOKit/IOLib.h>

extern vm_offset_t gPanicBase;
extern unsigned int gPanicSize;
extern int desiredvnodes;
extern uint64_t sane_size;
extern void uke_crash_log_start(void);
#if defined(UKE_SOURCE_STORAGE_LOG)
extern void uke_trace_worker_status(void);
extern void boot_flight_cpu_status(uint64_t out[32]);
extern uint32_t uke_idle_timer_waits[8] __attribute__((weak_import));
extern uint32_t uke_idle_timer_returns[8] __attribute__((weak_import));
extern uint32_t uke_idle_timer_rearms[8] __attribute__((weak_import));
extern char bootsessionuuid_string[37];
extern unsigned int vm_page_free_count,vm_page_active_count,vm_page_inactive_count,vm_page_wire_count,vm_page_speculative_count;
extern volatile uint32_t boot_log_rounds;
extern volatile int native_owner_data_stage __attribute__((weak_import));
extern void uke_system_snapshot_start(void) __attribute__((weak_import));
extern volatile int32_t native_battery_stats[16];
extern volatile uint32_t native_battery_dispatch[6];
extern unsigned armcpu_stats_row(unsigned, char *, unsigned);
extern volatile uint32_t armcpu_core_timer[8], armcpu_core_sgi[8];
extern void sheng_cpufreq_poll(void);
extern char native_cpufreq_row[120];
extern volatile uint32_t native_cpufreq_ramp[9], native_gpu_dcvs_reasons[9], native_gpu_dcvs_windows[8];
extern volatile uint32_t native_gpu_pool_board[4], native_adreno_pool_state[12];
extern volatile uint64_t native_adreno_fence_wake[8], native_adreno_submit_us[8];
extern volatile uint32_t native_data_write_back __attribute__((weak_import)), native_data_persist_state;
extern volatile uint64_t native_data_io_reads __attribute__((weak_import)), native_data_io_writes __attribute__((weak_import)),
    native_data_flushes __attribute__((weak_import)), native_data_timer_flushes __attribute__((weak_import)),
    native_data_fua_requests __attribute__((weak_import)), native_data_persist_errors;
extern volatile uint32_t native_legacy_swapstat[16] __attribute__((weak_import));
extern volatile uint64_t native_adreno_maint_walk[8];
extern void native_adreno_log_publish_profiles(void) __attribute__((weak_import));
extern volatile uint64_t native_adreno_map_met[7] __attribute__((weak_import));
extern volatile uint32_t native_adreno_sync_audit[6], native_adreno_sync_skips[2];
extern volatile uint32_t native_adreno_bo_owners[24][4], native_adreno_view_owners[24][4];
extern volatile uint32_t native_adreno_job_time[8], native_adreno_stall_kick[26], native_adreno_pool_views[5];
extern volatile uint32_t native_adreno_kernel_alloc_fail[6], native_adreno_switch_timeout[2][30], native_adreno_switch_timeouts;
extern volatile uint32_t native_adreno_mount_fail[4], native_adreno_table_switches[8], native_adreno_table_pages[4];
extern volatile uint32_t native_adreno_vm_fail[4], native_adreno_recover_trace[4];
extern volatile uint32_t native_adreno_global_fault[4];
extern volatile uint32_t native_adreno_stall_hang, native_adreno_stall_fault[32];
extern uint32_t ml_outside_memory_pages, ml_outside_memory_refused;
extern uint64_t max_mem __attribute__((weak_import)), max_mem_actual __attribute__((weak_import));
extern int page_shift __attribute__((weak_import));
extern volatile uint64_t native_adreno_obs3_stats[2][26] __attribute__((weak_import));
extern volatile uint32_t native_adreno_preempt_nudges __attribute__((weak_import));
extern volatile uint32_t native_legacy_scan_return[3] __attribute__((weak_import));
extern volatile uint64_t native_legacy_e1_stats[16] __attribute__((weak_import));
extern volatile uint64_t native_legacy_latch_stats[3] __attribute__((weak_import));

extern volatile uint32_t native_touch_irq_stats[4], native_touch_cost[9], native_touch_doze[4];
extern uint32_t native_gpu_row_count;
extern char native_gpu_row_log[40][52];
extern volatile uint32_t native_gpu_power_stage;
extern volatile uint64_t native_adreno_pool_scrubbing[16][2];
extern char boot_log_autoreset_text[200];
extern char *PE_boot_args(void);
extern volatile uint64_t native_adreno_long_jobs[8][8], native_adreno_slow_jobs[16][8];
extern volatile uint32_t native_gpu_dcvs[15], native_gpu_dcvs_level_share[16];
extern uint32_t native_gpu_perf_vote[2];
extern volatile uint32_t sheng_edge_cross_type_steals[2] __attribute__((weak_import));
extern volatile uint32_t sheng_edge_idle_beside_excess[2] __attribute__((weak_import));
extern volatile uint32_t sheng_edge_idle_beside_queued[2][8] __attribute__((weak_import));
extern volatile int native_gpu_addon_released;
extern uint64_t ml_static_mfree_pages;

#else
extern void pe_print_last_panic_again(void);
#endif

#define UKE_LAST_LOG_INTERVAL_MS 500

extern void uke_pencil_log_capture(void) __attribute__((weak_import));

// The 4 MiB pram region is split in two halves. The low half keeps the
// embedded-panic FUNK record for the XNU console; the high half is a Linux
// ramoops console zone (persistent_ram_buffer, no ECC), which the uke Linux
// ramoops backend exposes at /sys/fs/pstore/console-ramoops-0.
#define UKE_FUNK_LOG_SIZE   0x200000u
#define UKE_RAMOOPS_OFFSET  0x200000u
#define UKE_RAMOOPS_SIZE    0x200000u
#define UKE_RAMOOPS_MAGIC   0x43474244u /* "DBGC", see Linux pstore_ram.h */

struct uke_ramoops_buffer {
	uint32_t sig;
	uint32_t start;
	uint32_t size;
	uint8_t data[];
};

static uint32_t uke_ramoops_last_write;
static int uke_ramoops_initialized;
/* Set by the panic screen before it stages its text at gPanicBase; the two pram
 * writers below must leave that block alone once it is set. */
static volatile int ukePanicStaged;

static void
uke_ramoops_append(struct uke_ramoops_buffer *buffer, size_t capacity,
    const uint8_t *src, size_t count)
{
	size_t start, size, first;

	if (count == 0) {
		return;
	}
	if (count > capacity) {
		src += count - capacity;
		count = capacity;
	}
	start = buffer->start;
	size = buffer->size;
	if (start >= capacity) {
		start = 0;
	}
	if (size > capacity) {
		size = capacity;
	}
	first = capacity - start;
	if (first > count) {
		first = count;
	}
	memcpy(buffer->data + start, src, first);
	if (count > first) {
		memcpy(buffer->data, src + first, count - first);
	}
	size += count;
	if (size > capacity) {
		size = capacity;
	}
	start = (start + count) % capacity;
	// The Linux reader runs after a reset, but publish the bytes before the
	// header so a concurrent reader never sees a size that covers stale data.
	__asm__ volatile("dsb sy" ::: "memory");
	buffer->size = (uint32_t)size;
	buffer->start = (uint32_t)start;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
uke_ramoops_write(struct msgbuf *m)
{
	struct uke_ramoops_buffer *buffer;
	size_t capacity, size, start, first, tail;
	int write;

	if (gPanicBase == 0 || ukePanicStaged ||
	    gPanicSize < UKE_RAMOOPS_OFFSET + UKE_RAMOOPS_SIZE) {
		return;
	}
	buffer = (struct uke_ramoops_buffer *)(uintptr_t)(gPanicBase + UKE_RAMOOPS_OFFSET);
	capacity = UKE_RAMOOPS_SIZE - sizeof(*buffer);
	write = m->msg_bufx;
	if (write <= 0) {
		return;
	}
	size = (size_t)m->msg_size;
	if (!uke_ramoops_initialized) {
		buffer->sig = UKE_RAMOOPS_MAGIC;
		buffer->start = 0;
		buffer->size = 0;
		__asm__ volatile("dsb sy" ::: "memory");
		uke_ramoops_initialized = 1;
		// Seed the ring with the current msgbuf tail: the display/root work
		// runs before the first 500 ms tick, so a delta-only start would lose
		// the interesting beginning of the boot.
		tail = capacity;
		if (tail > size) {
			tail = size;
		}
		if (tail > (size_t)write) {
			tail = (size_t)write;
		}
		start = ((size_t)write + size - tail) % size;
		first = size - start;
		if (first > tail) {
			first = tail;
		}
		uke_ramoops_append(buffer, capacity,
		    (const uint8_t *)m->msg_bufc + start, first);
		if (tail > first) {
			uke_ramoops_append(buffer, capacity, (const uint8_t *)m->msg_bufc,
			    tail - first);
		}
		uke_ramoops_last_write = (uint32_t)write;
		return;
	}
	if ((uint32_t)write == uke_ramoops_last_write) {
		return;
	}
	if ((uint32_t)write > uke_ramoops_last_write) {
		uke_ramoops_append(buffer, capacity,
		    (const uint8_t *)m->msg_bufc + uke_ramoops_last_write,
		    (size_t)write - uke_ramoops_last_write);
	} else {
		uke_ramoops_append(buffer, capacity,
		    (const uint8_t *)m->msg_bufc + uke_ramoops_last_write,
		    size - uke_ramoops_last_write);
		uke_ramoops_append(buffer, capacity, (const uint8_t *)m->msg_bufc,
		    (size_t)write);
	}
	uke_ramoops_last_write = (uint32_t)write;
}

static void
uke_last_log_write(void)
{
	struct embedded_panic_header *hdr;
	struct msgbuf *m = msgbufp;
	size_t size, cap, start, first;
	int write;

	if (gPanicBase == 0 || ukePanicStaged ||
	    gPanicSize <= sizeof(struct embedded_panic_header) + 1) {
		return;
	}
	if (m == NULL || m->msg_bufc == NULL || m->msg_size <= 1 || m->msg_magic != MSG_MAGIC) {
		return;
	}
	write = m->msg_bufx;
	if (write <= 0) {
		return;
	}

	hdr = (struct embedded_panic_header *)(uintptr_t)gPanicBase;
	size = (size_t)m->msg_size;
	cap = UKE_FUNK_LOG_SIZE - sizeof(*hdr) - 1;
	if (cap > size) {
		cap = size;
	}

	// msg_bufr only advances when a reader drains the log, so it may point at
	// stale bytes after the ring wraps. The newest cap bytes before msg_bufx
	// are the ones a reset needs.
	start = ((size_t)write + size - cap) % size;
	first = size - start;
	if (first > cap) {
		first = cap;
	}
	memcpy((void *)(hdr + 1), m->msg_bufc + start, first);
	if (cap > first) {
		memcpy((char *)(hdr + 1) + first, m->msg_bufc, cap - first);
	}
	((char *)(hdr + 1))[cap] = '\0';

	hdr->eph_magic = EMBEDDED_PANIC_MAGIC;
	hdr->eph_crc = 0;
	hdr->eph_version = EMBEDDED_PANIC_HEADER_CURRENT_VERSION;
	hdr->eph_panic_flags = 0;
	hdr->eph_panic_log_offset = (uint32_t)sizeof(*hdr);
	hdr->eph_panic_log_len = (uint32_t)cap;
	hdr->eph_stackshot_offset = 0;
	hdr->eph_stackshot_len = 0;
	hdr->eph_other_log_offset = 0;
	hdr->eph_other_log_len = 0;
	__asm__ volatile("dsb sy" ::: "memory");

	uke_ramoops_write(m);
}

// ---- userdata copy --------------------------------------------------------------------------
//
// The pram ring above survives only until the next reset and cannot be read
// from outside the device. New bytes are therefore also appended to the
// log window NativeUfs keeps at the end of userdata, which a recovery image or
// a host can read directly with dd.
//
// Layout: the window is a ring of 16 KiB records. Each record is
//
//   [ 0] magic "UKELLOG1"
//   [ 8] sequence number (u64, monotonic)
//   [16] payload length (u32)
//   [20] payload crc32 (u32)
//   [24] reserved
//   [32] payload (new bytes since the last write, or the tail on resync)
//
// A reader sorts by sequence and concatenates the contiguous run it finds.
#define UKE_UFS_RECORD_BYTES   (16 * 1024)
#define UKE_UFS_BLOCK_BYTES    4096u
#define UKE_UFS_RECORD_BLOCKS  (UKE_UFS_RECORD_BYTES / UKE_UFS_BLOCK_BYTES)
#define UKE_UFS_HEADER_BYTES   32u
#define UKE_UFS_PAYLOAD_BYTES  (UKE_UFS_RECORD_BYTES - UKE_UFS_HEADER_BYTES)
#define UKE_UFS_INTERVAL_MS    500  /* diagnostic: keep the tail of a hang */

int native_ufs_log_open(uint64_t *firstLba, uint64_t *blocks, const char **why);
int native_ufs_log_write(uint64_t rel, uint32_t blocks, const void *src);
extern void bsd_log_lock_safe(void);
extern void bsd_log_unlock(void);

static uint32_t
uke_crc32(const uint8_t *data, size_t length)
{
	uint32_t crc = 0xffffffffU;
	for (size_t i = 0; i < length; i++) {
		crc ^= data[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
		}
	}
	return ~crc;
}

static uint8_t ukeUfsBuffer[UKE_UFS_RECORD_BYTES] __attribute__((aligned(4096)));
static bool ukeUfsOpen;
static bool ukeUfsRefused;
static uint64_t ukeUfsBlocks;
static uint64_t ukeUfsSeq;
static uint64_t ukeUfsCursor;

struct uke_ufs_msg_cursor {
	const char *buffer;
	size_t size;
	size_t end;
	uint8_t boundary[32];
};
static struct uke_ufs_msg_cursor ukeUfsMsgCursor;

static void
uke_copy_msg_tail(const char *buffer, size_t size, size_t end, uint8_t *out, size_t length)
{
	const size_t start = (end + size - length) % size;
	const size_t first = length < size - start ? length : size - start;
	memcpy(out, buffer + start, first);
	if (length > first) {
		memcpy(out + first, buffer, length - first);
	}
}

// The XNU cursor wraps. Check the bytes before the previous endpoint to catch
// an overwrite or ring replacement, then fall back to the newest full tail.
static size_t
uke_ufs_snapshot(uint8_t *out, size_t capacity, struct uke_ufs_msg_cursor *next)
{
	// log_setsize can replace and free the ring while this thread is sampling.
	bsd_log_lock_safe();
	struct msgbuf *m = msgbufp;
	if (m == NULL || m->msg_bufc == NULL || m->msg_size <= 1 || m->msg_magic != MSG_MAGIC ||
	    m->msg_bufx < 0 || m->msg_bufx >= m->msg_size) {
		bsd_log_unlock();
		return 0;
	}
	const char *buffer = m->msg_bufc;
	const size_t size = (size_t)m->msg_size;
	const size_t end = (size_t)m->msg_bufx;
	const size_t boundarySize = sizeof(next->boundary) < size ? sizeof(next->boundary) : size;
	size_t length = capacity < size ? capacity : size;
	if (buffer == ukeUfsMsgCursor.buffer && size == ukeUfsMsgCursor.size) {
		uint8_t previous[sizeof(next->boundary)];
		uke_copy_msg_tail(buffer, size, ukeUfsMsgCursor.end, previous, boundarySize);
		if (memcmp(previous, ukeUfsMsgCursor.boundary, boundarySize) == 0) {
			const size_t pending = (end + size - ukeUfsMsgCursor.end) % size;
			if (pending < length) {
				length = pending;
			}
		}
	}
	if (length != 0) {
		next->buffer = buffer;
		next->size = size;
		next->end = end;
		uke_copy_msg_tail(buffer, size, end, out, length);
		uke_copy_msg_tail(buffer, size, end, next->boundary, boundarySize);
	}
	bsd_log_unlock();
	return length;
}

static void
uke_ufs_publish(void)
{
	if (ukeUfsRefused) {
		return;
	}
	if (!ukeUfsOpen) {
		const char *why = "";
		uint64_t first = 0, blocks = 0;
		if (!native_ufs_log_open(&first, &blocks, &why)) {
			// "off" and "no root layout" are the normal states before the
			// storage driver has started; anything else will not change.
			if (why != NULL && strcmp(why, "off") != 0 &&
			    strcmp(why, "no root layout") != 0) {
				IOLog("UkeLastLog: userdata log window unavailable: %s\n", why);
				ukeUfsRefused = true;
			}
			return;
		}
		unsigned flight = 0;
		PE_parse_boot_argn("uke-flight", &flight, sizeof flight);
		/* Flight records own the upper 16 MiB only in this opt-in mode. */
		ukeUfsBlocks = flight == 1 && blocks == 8192 ? blocks / 2 : blocks;
		ukeUfsCursor = 0;
		ukeUfsSeq = 0;
		ukeUfsOpen = true;
		IOLog("UkeLastLog: userdata log window at lba %llu, %llu blocks\n",
		    (unsigned long long)first, (unsigned long long)blocks);
	}

	struct uke_ufs_msg_cursor next = {0};
	const size_t length = uke_ufs_snapshot(ukeUfsBuffer + UKE_UFS_HEADER_BYTES,
	    UKE_UFS_PAYLOAD_BYTES, &next);
	if (length == 0) {
		return;
	}
	const size_t used = UKE_UFS_HEADER_BYTES + length;
	const uint32_t blocks = (uint32_t)((used + UKE_UFS_BLOCK_BYTES - 1) / UKE_UFS_BLOCK_BYTES);
	bzero(ukeUfsBuffer + 24, UKE_UFS_HEADER_BYTES - 24);
	bzero(ukeUfsBuffer + used, blocks * UKE_UFS_BLOCK_BYTES - used);
	memcpy(ukeUfsBuffer, "UKELLOG1", 8);
	uint64_t *seq = (uint64_t *)(ukeUfsBuffer + 8);
	*seq = ukeUfsSeq;                       // little-endian AArch64
	uint32_t *len = (uint32_t *)(ukeUfsBuffer + 16);
	*len = (uint32_t)length;
	uint32_t *crc = (uint32_t *)(ukeUfsBuffer + 20);
	*crc = uke_crc32(ukeUfsBuffer + UKE_UFS_HEADER_BYTES, length);
	__asm__ volatile("dsb sy" ::: "memory");

	// NativeUfs writes the log with FUA. A whole-device cache flush here
	// would also flush unrelated Data write-back traffic on every log tick.
	if (!native_ufs_log_write(ukeUfsCursor, blocks, ukeUfsBuffer)) {
		IOLog("UkeLastLog: userdata log write failed at record %llu\n",
		    (unsigned long long)ukeUfsSeq);
		return;
	}
	ukeUfsMsgCursor = next;
	ukeUfsSeq++;
#if defined(UKE_SOURCE_STORAGE_LOG)
	boot_log_rounds++;
#endif
	ukeUfsCursor = (ukeUfsCursor + UKE_UFS_RECORD_BLOCKS) % ukeUfsBlocks;
	ukeUfsCursor -= ukeUfsCursor % UKE_UFS_RECORD_BLOCKS;
}

/* Panic-time staging in the pram: [magic][length][text]. It is only a hand-off:
 * the next boot's writer copies the text into the userdata log window (disk). */
#define UKE_PANIC_SAVE_MAGIC 0x31564153u
static char ukePanicText[1024];
static boolean_t ukePanicTextValid = FALSE;

/* The writers run on other CPUs while the panic screen is parked; let a
 * snapshot that started before the staging flag retire before overwriting
 * the block it is about to keep. */
static void
uke_panic_settle(void)
{
	uint64_t start, now;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r" (start));
	do {
		__asm__ volatile("mrs %0, cntvct_el0" : "=r" (now));
	} while (now - start < 1000000);
}

void
uke_panic_flush(const char *message)
{
	static volatile int flushing;
	const char prefix[] = "UKE PANIC: ";
	size_t used = sizeof(prefix) - 1;
	if (flushing || message == NULL || gPanicBase == 0 || gPanicSize < 8 + used) {
		return;
	}
	flushing = 1;
	ukePanicStaged = 1;
	__asm__ volatile("dsb sy" ::: "memory");
	uke_panic_settle();
	const size_t capacity = (size_t)gPanicSize - 8;
	size_t length = strlen(message);
	if (length > capacity - used) {
		length = capacity - used;
	}
	uint32_t *header = (uint32_t *)(uintptr_t)gPanicBase;
	memcpy((char *)(header + 2), prefix, used);
	memcpy((char *)(header + 2) + used, message, length);
	used += length;
	for (unsigned cpu = 0; cpu < 16 && capacity - used > 1; ++cpu) {
		const uint64_t base = native_adreno_pool_scrubbing[cpu][0];
		if (!base) continue;
		char line[96];
		snprintf(line, sizeof line, "\nUKE GPU pool fill: cpu=%u pa=%llx bytes=%llx",
		    cpu, base, native_adreno_pool_scrubbing[cpu][1]);
		const size_t bytes = strnlen(line, capacity - used);
		memcpy((char *)(header + 2) + used, line, bytes);
		used += bytes;
	}
	header[1] = (uint32_t)used;
	__asm__ volatile("dsb sy" ::: "memory");
	header[0] = UKE_PANIC_SAVE_MAGIC;
	__asm__ volatile("dsb sy" ::: "memory");
	flushing = 0;
}

static void
uke_panic_restore(void)
{
	if (gPanicBase == 0 || gPanicSize < 8) {
		return;
	}
	uint32_t *header = (uint32_t *)(uintptr_t)gPanicBase;
	if (header[0] != UKE_PANIC_SAVE_MAGIC) {
		return;
	}
	const uint32_t length = header[1];
	if (length == 0 || (uint64_t)length > (uint64_t)gPanicSize - 8) {
		header[0] = 0;
		return;
	}
	const size_t copy = length < sizeof(ukePanicText) - 1 ? length : sizeof(ukePanicText) - 1;
	memcpy(ukePanicText, (const char *)(header + 2), copy);
	ukePanicText[copy] = '\0';
	ukePanicTextValid = TRUE;
	header[0] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
uke_last_log_writer(void *arg, wait_result_t result)
{
	(void)arg;
	(void)result;

	uke_panic_restore();
	if (ukePanicTextValid) {
		IOLog("%s\n", ukePanicText);
		ukePanicTextValid = FALSE;
	}

	unsigned tick = 0;
	unsigned gpu_rows_logged = 0;
	unsigned gpu_stall_hang_logged = 0;
#if defined(UKE_SOURCE_STORAGE_LOG)
	uint32_t progress_diag = 0;
	uint32_t progress_only = 0;
	PE_parse_boot_argn("sheng-diag", &progress_diag, sizeof(progress_diag));
	PE_parse_boot_argn("uke-progress", &progress_only, sizeof(progress_only));
	uint32_t system_log = 0;
	PE_parse_boot_argn("log-sys", &system_log, sizeof(system_log));
	const bool gpu_log_on = progress_diag == 1 || progress_diag == 2 || progress_diag == 4;
	const bool progress_on = (progress_diag == 1 || progress_only == 1) &&
	    &native_data_write_back && &native_data_io_reads &&
	    &native_data_io_writes && &native_data_flushes && &native_data_timer_flushes && &native_data_fua_requests;
#endif
	for (;;) {
		// The first seconds of msgbuf are flooded by boot logs; report the
		// vnode sizing once the window is long past the ring's early noise.
		if (tick == 240) {
			IOLog("UkeLastLog: vnodes desired=%d sane=%llu\n",
			    desiredvnodes, (unsigned long long)sane_size);
			const char *args = PE_boot_args();
			const size_t length = args ? strnlen(args, 2048) : 0;
			uint32_t autoreset = 0;
			const int found = PE_parse_boot_argn("autoreset", &autoreset, sizeof(autoreset));
			const size_t tail = length > 80 ? 80 : length;
			IOLog("UkeLastLog: cmdline len=%lu autoreset=%d/%u tail=%.*s\n",
			    (unsigned long)length, found, autoreset, (int)tail, args ? args + length - tail : "");
			IOLog("UkeLastLog: outside memory adopted=%u refused=%u pages\n",
			    ml_outside_memory_pages, ml_outside_memory_refused);
			if (boot_log_autoreset_text[0]) IOLog("UkeLastLog: %s\n", boot_log_autoreset_text);
		}
#if !defined(UKE_SOURCE_STORAGE_LOG)
		if (tick == 4) {
			/* Now that kprintf output reaches msgbuf, repeat the previous
			 * boot's panic text so it lands in the userdata window. */
			pe_print_last_panic_again();
		}
#endif
#if defined(UKE_SOURCE_STORAGE_LOG)
        if (system_log == 2 && &native_owner_data_stage &&
            native_owner_data_stage >= 4 && uke_system_snapshot_start) {
            system_log = 0;
            uke_system_snapshot_start();
        }
        /* Observe dispatch independently of the DSP and battery work-loop.
         * Counts are diagnostic samples, not a committed battery snapshot. */
        if (progress_on && (tick % 40) == 0 && native_battery_stats[0] != 0) {
            uint32_t counts[6];
            for (unsigned i = 0; i < 6; ++i)
                counts[i] = __atomic_load_n(&native_battery_dispatch[i], __ATOMIC_RELAXED);
            IOLog("UKE BATTERY dispatch: st=%d state=%u rx=%u signal=%u returned=%u events=%u drain=%u ans=%d to=%x drop=%x refuse=%d\n",
                native_battery_stats[0], counts[0], counts[1], counts[2], counts[3], counts[4], counts[5],
                native_battery_stats[7], native_battery_stats[8], native_battery_stats[14], native_battery_stats[15]);
        }
        // Upstream's regular log round retries the L3 vote until firmware enables
        // that domain. Keep its existing one-shot guard; no new worker is needed.
        if ((tick % 4) == 0) {
            sheng_cpufreq_poll();
            if (progress_on) {
                if (gpu_log_on) {
                    IOLog("UKE progress: data state=%u wb=%u read=%llu write=%llu flush=%llu timer=%llu fua=%llu errors=%llu gpu submit=%llu fence=%llu display offer=%u flip=%u latch=%u retire=%u\n",
                        native_data_persist_state, native_data_write_back, native_data_io_reads, native_data_io_writes,
                        native_data_flushes, native_data_timer_flushes, native_data_fua_requests, native_data_persist_errors,
                        native_adreno_submit_us[0], native_adreno_fence_wake[1], native_legacy_swapstat[0],
                        native_legacy_swapstat[9], native_legacy_swapstat[10], native_legacy_swapstat[11]);
                } else {
                    IOLog("UKE progress: data state=%u wb=%u read=%llu write=%llu flush=%llu timer=%llu fua=%llu errors=%llu\n",
                        native_data_persist_state, native_data_write_back, native_data_io_reads, native_data_io_writes,
                        native_data_flushes, native_data_timer_flushes, native_data_fua_requests, native_data_persist_errors);
                }
            }
        }
        if ((tick % 40) == 0) {
            if (progress_on) {
                uke_trace_worker_status();
                IOLog("UKE VM: boot=%.36s free=%u active=%u inactive=%u wired=%u speculative=%u\n",
                    bootsessionuuid_string, vm_page_free_count, vm_page_active_count,
                    vm_page_inactive_count, vm_page_wire_count, vm_page_speculative_count);
#if defined(UKE_CPU_STALL_H)
                if (uke_cpu_stall_enabled) {
                    const uint64_t now = mach_absolute_time();
                    for (unsigned cpu = 0; cpu < 8; ++cpu) {
                        struct uke_cpu_stall_record row = {0};
                        if (!uke_cpu_stall_snapshot(cpu, &row)) {
                            IOLog("UKE CPU IRQ: cpu=%u snapshot busy\n", cpu);
                            continue;
                        }
                        uint64_t irq_ns = 0, mask_ns = 0;
                        if (now >= row.entered_at)
                            absolutetime_to_nanoseconds(now - row.entered_at, &irq_ns);
                        if (row.masked_at && now >= row.masked_at)
                            absolutetime_to_nanoseconds(now - row.masked_at, &mask_ns);
                        const bool kernel = (row.cpsr & 0x1f) != 0;
                        IOLog("UKE CPU IRQ: cpu=%u seq=%llu enter=%llu exit=%llu phase=%llu irqAgeUs=%llu maskOpen=%u maskAgeUs=%llu\n",
                            cpu, row.sequence, row.irq_entries, row.irq_exits, row.phase,
                            irq_ns / 1000, row.masked_at != 0, mask_ns / 1000);
                        IOLog("UKE CPU site: cpu=%u pc=%llx psr=%llx sp=%llx fp=%llx thread=%llx\n",
                            cpu, kernel ? VM_KERNEL_UNSLIDE(row.pc) : row.pc, row.cpsr,
                            kernel ? VM_KERNEL_UNSLIDE(row.sp) : row.sp,
                            kernel ? VM_KERNEL_UNSLIDE(row.fp) : row.fp,
                            (uint64_t)VM_KERNEL_UNSLIDE_OR_PERM(row.thread));
                        IOLog("UKE CPU mask: cpu=%u caller=%llx sp=%llx thread=%llx\n",
                            cpu, (uint64_t)VM_KERNEL_UNSLIDE(row.masked_caller),
                            (uint64_t)VM_KERNEL_UNSLIDE(row.masked_sp),
                            (uint64_t)VM_KERNEL_UNSLIDE_OR_PERM(row.masked_thread));
                    }
                }
#endif
                if (&uke_idle_timer_waits && &uke_idle_timer_returns && &uke_idle_timer_rearms) {
                    uint64_t cpus[32] = {0};
                    boot_flight_cpu_status(cpus);
                    for (unsigned cpu = 0; cpu < 8; ++cpu) {
                        unsigned waits = __atomic_load_n(&uke_idle_timer_waits[cpu], __ATOMIC_RELAXED);
                        unsigned returns = __atomic_load_n(&uke_idle_timer_returns[cpu], __ATOMIC_RELAXED);
                        unsigned rearms = __atomic_load_n(&uke_idle_timer_rearms[cpu], __ATOMIC_RELAXED);
                        IOLog("UKE [cpu%u idle timer] waits=%u returns=%u rearms=%u irqT=%u irqI=%u state=%u pri=%u signal=%llx idle=%llu\n",
                            cpu, waits, returns, rearms, armcpu_core_timer[cpu], armcpu_core_sgi[cpu], (unsigned)cpus[4 * cpu],
                            (unsigned)(cpus[4 * cpu] >> 32), cpus[4 * cpu + 1], cpus[4 * cpu + 3]);
                    }
                }
            }
            if (progress_on) {
                IOLog("UKE %s\n", native_cpufreq_row);
                char row[512];
                for (unsigned i = 0; i < 17 && armcpu_stats_row(i, row, sizeof row); ++i)
                    IOLog("UKE %s\n", row);
                IOLog("UKE CPU ramp: full=%u/%u/%u late=%u/%u/%u statePct=%u/%u/%u\n",
                    native_cpufreq_ramp[0], native_cpufreq_ramp[3], native_cpufreq_ramp[6],
                    native_cpufreq_ramp[1], native_cpufreq_ramp[4], native_cpufreq_ramp[7],
                    native_cpufreq_ramp[2], native_cpufreq_ramp[5], native_cpufreq_ramp[8]);
                IOLog("UKE boot memory: addonReleasedPages=%d staticFreedPages=%llu\n",
                    native_gpu_addon_released, ml_static_mfree_pages);
                if (&sheng_edge_cross_type_steals && &sheng_edge_idle_beside_excess && &sheng_edge_idle_beside_queued) {
                    IOLog("UKE CPU edges: steals=%u/%u idleExcess=%u/%u queuedE=%u/%u/%u/%u/%u/%u/%u/%u queuedP=%u/%u/%u/%u/%u/%u/%u/%u\n",
                        sheng_edge_cross_type_steals[0], sheng_edge_cross_type_steals[1],
                        sheng_edge_idle_beside_excess[0], sheng_edge_idle_beside_excess[1],
                        sheng_edge_idle_beside_queued[0][0], sheng_edge_idle_beside_queued[0][1],
                        sheng_edge_idle_beside_queued[0][2], sheng_edge_idle_beside_queued[0][3],
                        sheng_edge_idle_beside_queued[0][4], sheng_edge_idle_beside_queued[0][5],
                        sheng_edge_idle_beside_queued[0][6], sheng_edge_idle_beside_queued[0][7],
                        sheng_edge_idle_beside_queued[1][0], sheng_edge_idle_beside_queued[1][1],
                        sheng_edge_idle_beside_queued[1][2], sheng_edge_idle_beside_queued[1][3],
                        sheng_edge_idle_beside_queued[1][4], sheng_edge_idle_beside_queued[1][5],
                        sheng_edge_idle_beside_queued[1][6], sheng_edge_idle_beside_queued[1][7]);
                }
                const volatile uint32_t *cost = native_touch_cost;
                IOLog("UKE touch cost: irq=%u/%u/%u wakes=%u peeks=%u stale=%u bad=%u reads=%u frames=%u ms=%u/%u/%u doze=%u/%u/%u type=%u\n",
                    native_touch_irq_stats[0], native_touch_irq_stats[1], native_touch_irq_stats[2],
                    cost[0], cost[1], cost[2], cost[3], cost[4], cost[5], cost[6] / 1000, cost[7] / 1000, cost[8] / 1000,
                    native_touch_doze[0], native_touch_doze[1], native_touch_doze[2], native_touch_doze[3]);
            }
            if (gpu_log_on) {
                if (&max_mem && &page_shift && page_shift >= 12 && page_shift <= 16) {
                    const unsigned sh = 20u - (unsigned)page_shift;
                    IOLog("UKE mem: max=%lluMiB actual=%lluMiB sane=%lluMiB wired=%uMiB active=%uMiB inactive=%uMiB free=%uMiB\n",
                        max_mem >> 20, (&max_mem_actual ? max_mem_actual : max_mem) >> 20, sane_size >> 20,
                        vm_page_wire_count >> sh, vm_page_active_count >> sh, vm_page_inactive_count >> sh, vm_page_free_count >> sh);
                }
                if (&native_legacy_scan_return && &native_legacy_e1_stats && &native_legacy_latch_stats) {
                    IOLog("UKE scan: taken=%u returned=%u overlap=%u surface=%llu fallback=%llu irq=%llu timer=%llu coarse=%llu fine=%llu overshoot=%llu\n",
                        native_legacy_scan_return[0], native_legacy_scan_return[1], native_legacy_scan_return[2],
                        native_legacy_e1_stats[1], native_legacy_e1_stats[5], native_legacy_e1_stats[12], native_legacy_e1_stats[13],
                        native_legacy_latch_stats[0], native_legacy_latch_stats[1], native_legacy_latch_stats[2]);
                }
                if (&native_adreno_obs3_stats && &native_adreno_preempt_nudges) {
                    const volatile uint64_t *o = native_adreno_obs3_stats[0];
                    IOLog("UKE obs3: submits=%llu manifests=%llu complete=%llu incomplete=%llu nudges=%u\n",
                        o[0], o[1], o[2], o[3], native_adreno_preempt_nudges);
                }
                IOLog("UKE DCVS windows: span=%u windows=%u busy=%u faint=%u ringOnly=%u longest=%uus@%u rests=%u\n",
                    native_gpu_dcvs_windows[7], native_gpu_dcvs_windows[0], native_gpu_dcvs_windows[1],
                    native_gpu_dcvs_windows[2], native_gpu_dcvs_windows[3], native_gpu_dcvs_windows[4],
                    native_gpu_dcvs_windows[5], native_gpu_dcvs_windows[6]);
                IOLog("UKE DCVS reasons: %u/%u/%u/%u/%u/%u/%u/%u\n",
                    native_gpu_dcvs_reasons[1], native_gpu_dcvs_reasons[2], native_gpu_dcvs_reasons[3], native_gpu_dcvs_reasons[4],
                    native_gpu_dcvs_reasons[5], native_gpu_dcvs_reasons[6], native_gpu_dcvs_reasons[7], native_gpu_dcvs_reasons[8]);
                IOLog("UKE GPU fence wake: irq=%llu fence=%llu pass=%llu woken=%llu sleep=%llu timeout=%llu periodic=%llu switches=%llu\n",
                    native_adreno_fence_wake[0], native_adreno_fence_wake[1], native_adreno_fence_wake[2], native_adreno_fence_wake[3],
                    native_adreno_fence_wake[4], native_adreno_fence_wake[5], native_adreno_fence_wake[6], native_adreno_fence_wake[7]);
                IOLog("UKE GPU pool: board=%u/%u KiB=%u rc=%x ranges=%u total=%u free=%u alive=%u grantsKiB=%u retired=%u\n",
                    native_gpu_pool_board[0], native_gpu_pool_board[1], native_gpu_pool_board[2], native_gpu_pool_board[3],
                    native_adreno_pool_state[0], native_adreno_pool_state[1], native_adreno_pool_state[2],
                    native_adreno_pool_state[4], native_adreno_pool_state[5], native_adreno_pool_state[8]);
                IOLog("UKE GPU governor: level=%u bw=%u changes=%u failed=%u busy=%u topShare=%u touch=%u wake=%u\n",
                    native_gpu_perf_vote[0], native_gpu_perf_vote[1], native_gpu_dcvs[2], native_gpu_dcvs[3],
                    native_gpu_dcvs[4], native_gpu_dcvs_level_share[9], native_gpu_dcvs[13], native_gpu_dcvs[14]);
                IOLog("UKE GPU pool views: hook=%u tracked=%u untracked=%u closes=%u returned=%u retiredKiB=%u\n",
                    native_adreno_pool_views[4], native_adreno_pool_views[0], native_adreno_pool_views[1],
                    native_adreno_pool_views[2], native_adreno_pool_views[3], native_adreno_pool_state[9]);
                IOLog("UKE GPU mount fail: stage=%u status=%x qbase=%u count=%u\n",
                    native_adreno_mount_fail[0], native_adreno_mount_fail[1], native_adreno_mount_fail[2], native_adreno_mount_fail[3]);
                IOLog("UKE GPU tables: cp=%u cpu=%u made=%u freed=%u live=%u peak=%u failure=%x step=%u pages=%u/%u/%u/%u\n",
                    native_adreno_table_switches[0], native_adreno_table_switches[1], native_adreno_table_switches[2],
                    native_adreno_table_switches[3], native_adreno_table_switches[4], native_adreno_table_switches[5],
                    native_adreno_table_switches[6], native_adreno_table_switches[7], native_adreno_table_pages[0],
                    native_adreno_table_pages[1], native_adreno_table_pages[2], native_adreno_table_pages[3]);
                if (native_adreno_vm_fail[0])
                    IOLog("UKE GPU VM failure: count=%u smmu=%u line=%u process=%u\n",
                          native_adreno_vm_fail[0], native_adreno_vm_fail[1], native_adreno_vm_fail[2], native_adreno_vm_fail[3]);
                if (native_adreno_global_fault[0] || native_adreno_global_fault[2])
                    IOLog("UKE GPU global fault: seen=%u status=%x cleared=%u status=%x\n",
                          native_adreno_global_fault[0], native_adreno_global_fault[1],
                          native_adreno_global_fault[2], native_adreno_global_fault[3]);
                if (native_adreno_recover_trace[0])
                    IOLog("UKE GPU recovery trace: step=%u info=%x fence=%u last=%u\n",
                          native_adreno_recover_trace[0], native_adreno_recover_trace[1], native_adreno_recover_trace[2], native_adreno_recover_trace[3]);
                if (native_adreno_job_time[0]) {
                    const volatile uint32_t *t = native_adreno_job_time;
                    IOLog("UKE GPU jobs: timed=%u stamped=%u over8=%u over16=%u over33=%u over100=%u longestUs=%u slow=%u\n",
                        t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
                    for (unsigned i = 0; i < 6; ++i) {
                        const volatile uint64_t *j = i < 2 ? native_adreno_long_jobs[i] :
                            native_adreno_slow_jobs[(t[7] - 1 - (i - 2)) & 15];
                        if ((i >= 2 && i - 2 >= t[7]) || !j[1]) continue;
                        IOLog("UKE GPU job %s: fence=%u pid=%u q=%llx ring=%u pri=%d ibs=%u KiB=%llu us=%llu src=%u lvl=%u role=%u at=%llums lat=%lluus\n",
                            i < 2 ? "long" : "slow", (uint32_t)j[0], (uint32_t)j[3], j[4], (unsigned)(j[0] >> 40 & 15),
                            (int)(j[0] >> 44 & 0xff) - 1, (unsigned)(j[0] >> 32 & 0xff), j[2] >> 10, j[1],
                            (unsigned)(j[0] >> 52 & 15), (unsigned)(j[3] >> 40 & 0xffff), (unsigned)(j[3] >> 32 & 0xff),
                            j[5] / 1000, j[6]);
                    }
                }
                if (native_adreno_stall_kick[25]) {
                    const volatile uint32_t *k = native_adreno_stall_kick;
                    IOLog("UKE GPU kick: n=%u fence=%u pendingUs=%u moved=%x retiredUs=%u pid=%u ibs=%u ring=%u pri=%d KiB=%u first=%x:%x/%u/%u at=%x:%x/%u/%u after=%x:%x/%u/%u\n",
                        k[25], k[0], k[1], k[20], k[21], k[22], k[23] & 0xffff, k[23] >> 16 & 0xff,
                        (int)(k[23] >> 24) - 1, k[24] >> 10,
                        k[3], k[2], k[6], k[7], k[9], k[8], k[12], k[13], k[15], k[14], k[18], k[19]);
                }
                if (&native_adreno_map_met && native_adreno_map_met[0]) {
                    const volatile uint64_t *m = native_adreno_map_met;
                    IOLog("UKE GPU map conflict: asked=%llx+%llx remap=%u occupant=%llx+%llx handle=%llx jobs=%llu kind=%llx\n",
                        m[0], m[1] & ~(1ull << 63), (unsigned)(m[1] >> 63), m[2], m[3], m[4], m[5], m[6]);
                }
                const unsigned gpu_rows = __atomic_load_n(&native_gpu_row_count, __ATOMIC_RELAXED);
                if (gpu_rows_logged < 40 && gpu_rows_logged < gpu_rows) {
                    IOLog("UKE GPU bring-up: stage=%x rows=%u\n", native_gpu_power_stage, gpu_rows);
                    while (gpu_rows_logged < 40 && gpu_rows_logged < gpu_rows) {
                        const char *row = native_gpu_row_log[gpu_rows_logged];
                        if (!__atomic_load_n(row, __ATOMIC_ACQUIRE)) break;
                        IOLog("UKE GPU GB%02u %s\n", gpu_rows_logged, row);
                        ++gpu_rows_logged;
                    }
                }
                const volatile uint32_t *alloc = native_adreno_kernel_alloc_fail;
                if (alloc[5]) {
                    IOLog("UKE GPU first allocation failure: stage=%u status=%x bytes=%u bits=%u contiguous=%u total=%u\n",
                        alloc[0], alloc[1], alloc[2], alloc[3], alloc[4], alloc[5]);
                }
                const unsigned timeouts = native_adreno_switch_timeouts;
                for (unsigned i = 0; i < 2 && i < timeouts; ++i) {
                    const volatile uint32_t *words = native_adreno_switch_timeout[i];
                    for (unsigned j = 0; j < 30; j += 6) {
                        IOLog("UKE GPU switch timeout %u/%u words %u: %08x %08x %08x %08x %08x %08x\n",
                            i + 1, timeouts, j, words[j], words[j + 1], words[j + 2], words[j + 3], words[j + 4], words[j + 5]);
                    }
                }
                const unsigned stall_hang = native_adreno_stall_hang;
                if (stall_hang && stall_hang != gpu_stall_hang_logged) {
                    const volatile uint32_t *f = native_adreno_stall_fault;
                    IOLog("UKE GPU stall snapshot: hang=%u\n", stall_hang);
                    if (f[30]) {
                        IOLog("UKE GPU stall FAR candidates: matches=%u hiZero=%u level=%u ib=%x:%x word=%u read=%u dwords=%u\n",
                              f[0], f[1], f[2], f[4], f[3], f[5], f[30], f[31]);
                        IOLog("UKE GPU stall FAR base candidate: base=%x distance=%x level=%u ib=%x:%x word=%u\n",
                              f[16], f[17], f[18], f[20], f[19], f[21]);
                    }
                    gpu_stall_hang_logged = stall_hang;
                }
                IOLog("UKE GPU maintenance: walk=%llu/%llu/%llu/%llu/%llu skip=%u/%u audit=%u dirty=%u submit=%llu totalUs=%llu validate=%llu wc=%llu publish=%llu ibLog=%llu enqueue=%llu\n",
                    native_adreno_maint_walk[0], native_adreno_maint_walk[1], native_adreno_maint_walk[2],
                    native_adreno_maint_walk[3], native_adreno_maint_walk[4], native_adreno_sync_skips[0], native_adreno_sync_skips[1],
                    native_adreno_sync_audit[0], native_adreno_sync_audit[2], native_adreno_submit_us[0], native_adreno_submit_us[6],
                    native_adreno_submit_us[1], native_adreno_submit_us[2], native_adreno_submit_us[3],
                    native_adreno_submit_us[4], native_adreno_submit_us[5]);
                if (&native_adreno_log_publish_profiles)
                    native_adreno_log_publish_profiles();
                for (unsigned i=0; i<24; ++i) {
                    if (native_adreno_bo_owners[i][2])
                        IOLog("UKE GPU BO owner: pid=%u bytes=%u count=%u peak=%u\n", native_adreno_bo_owners[i][0],
                            native_adreno_bo_owners[i][1], native_adreno_bo_owners[i][2], native_adreno_bo_owners[i][3]);
                    if (native_adreno_view_owners[i][2])
                        IOLog("UKE GPU view owner: pid=%u KiB=%u count=%u peak=%u\n", native_adreno_view_owners[i][0],
                            native_adreno_view_owners[i][1], native_adreno_view_owners[i][2], native_adreno_view_owners[i][3]);
                }
            }
        }

#endif
		if (&uke_pencil_log_capture) {
			uke_pencil_log_capture();
		}
		uke_last_log_write();
		// Pace the userdata copy separately. A quiet interval uses no slot.
		if ((tick++ % (UKE_UFS_INTERVAL_MS / UKE_LAST_LOG_INTERVAL_MS)) == 0) {
			uke_ufs_publish();
		}
		IOSleep(UKE_LAST_LOG_INTERVAL_MS);
	}
}

static void
uke_last_log_start(void)
{
	extern void uke_gpu_export_start(void);
	uke_gpu_export_start();
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("sheng-log", &enabled, (int)sizeof(enabled)) || enabled != 1) {
		return;
	}
	if (kernel_thread_start_priority(uke_last_log_writer, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, uke_last_log_start);
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, uke_crash_log_start);
