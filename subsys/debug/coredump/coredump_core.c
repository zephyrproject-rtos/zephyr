/*
 * Copyright (c) 2020 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <kernel_internal.h>
#include <zephyr/toolchain.h>
#include <zephyr/debug/coredump.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "coredump_internal.h"
#if defined(CONFIG_DEBUG_COREDUMP_BACKEND_LOGGING)
extern struct coredump_backend_api coredump_backend_logging;
static struct coredump_backend_api
	*backend_api = &coredump_backend_logging;
#elif defined(CONFIG_DEBUG_COREDUMP_BACKEND_LOGGING_UDP)
extern struct coredump_backend_api coredump_backend_logging_udp;
static struct coredump_backend_api *backend_api = &coredump_backend_logging_udp;
#elif defined(CONFIG_DEBUG_COREDUMP_BACKEND_FLASH_PARTITION)
extern struct coredump_backend_api coredump_backend_flash_partition;
static struct coredump_backend_api
	*backend_api = &coredump_backend_flash_partition;
#elif defined(CONFIG_DEBUG_COREDUMP_BACKEND_INTEL_ADSP_MEM_WINDOW)
extern struct coredump_backend_api coredump_backend_intel_adsp_mem_window;
static struct coredump_backend_api
	*backend_api = &coredump_backend_intel_adsp_mem_window;
#elif defined(CONFIG_DEBUG_COREDUMP_BACKEND_IN_MEMORY)
extern struct coredump_backend_api coredump_backend_in_memory;
static struct coredump_backend_api
	*backend_api = &coredump_backend_in_memory;
#elif defined(CONFIG_DEBUG_COREDUMP_BACKEND_AMD_ACP_PANIC_DUMP)
extern struct coredump_backend_api coredump_backend_amd_acp_panic_dump;
static struct coredump_backend_api
	*backend_api = &coredump_backend_amd_acp_panic_dump;
#elif defined(CONFIG_DEBUG_COREDUMP_BACKEND_OTHER)
extern struct coredump_backend_api coredump_backend_other;
static struct coredump_backend_api
	*backend_api = &coredump_backend_other;
#else
#error "Need to select a coredump backend"
#endif

#if defined(CONFIG_COREDUMP_DEVICE)
#include <zephyr/drivers/coredump.h>
#define DT_DRV_COMPAT zephyr_coredump
#endif

#ifdef CONFIG_DEBUG_COREDUMP_CRC
/* Running CRC-32 (IEEE) over every byte emitted for the current dump. */
static uint32_t coredump_running_crc;

/*
 * Scratch buffer used to snapshot each output chunk so the CRC and the emitted
 * bytes are computed from the exact same copy. It is deliberately a dedicated
 * global symbol so the linker-RAM memory-region list can exclude it from the
 * dump (see coredump_memory_regions.c).
 */
uint8_t z_coredump_crc_scratch[COREDUMP_CRC_SCRATCH_SIZE];

/*
 * CRC-32 (IEEE 802.3) update, same result as crc32_ieee_update(). That function
 * may be routed to a hardware CRC driver (CONFIG_CRC_HW_HANDLER), which can
 * block and so cannot be called on the fatal error path.
 */
static uint32_t coredump_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
	/* Table generated from the reflected polynomial 0xedb88320 */
	static const uint32_t table[16] = {
		0x00000000U, 0x1db71064U, 0x3b6e20c8U, 0x26d930acU, 0x76dc4190U, 0x6b6b51f4U,
		0x4db26158U, 0x5005713cU, 0xedb88320U, 0xf00f9344U, 0xd6d6a3e8U, 0xcb61b38cU,
		0x9b64c2b0U, 0x86d3d2d4U, 0xa00ae278U, 0xbdbdf21cU,
	};

	crc = ~crc;

	for (size_t i = 0; i < len; i++) {
		uint8_t byte = data[i];

		crc = (crc >> 4) ^ table[(crc ^ byte) & 0x0fU];
		crc = (crc >> 4) ^ table[(crc ^ ((uint32_t)byte >> 4)) & 0x0fU];
	}

	return ~crc;
}
#endif

/*
 * Upper bound on the number of threads snapshotted (see the SMP path in
 * process_memory_region_list()) while z_thread_monitor_lock is held, before
 * releasing it and running the slow per-thread dump I/O lock-free. Exposed as
 * CONFIG_DEBUG_COREDUMP_THREAD_SNAPSHOT_MAX so a system with more monitored
 * threads than the default can capture all of them (at the cost of that many
 * pointers of fatal-path stack); systems that exceed it dump only the first N.
 */
#if defined(CONFIG_DEBUG_COREDUMP_THREAD_SNAPSHOT_MAX)
#define COREDUMP_THREAD_SNAPSHOT_MAX CONFIG_DEBUG_COREDUMP_THREAD_SNAPSHOT_MAX
#else
#define COREDUMP_THREAD_SNAPSHOT_MAX 64
#endif

#if defined(CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP_LIMIT_FOR_CURRENT) &&                           \
	CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP_LIMIT_FOR_CURRENT >= 0
#define STACK_TOP_LIMIT_FOR_CURRENT                                                                \
	((size_t)CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP_LIMIT_FOR_CURRENT)
#else
#define STACK_TOP_LIMIT_FOR_CURRENT SIZE_MAX
#endif

#if defined(CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP_LIMIT) &&                                       \
	CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP_LIMIT >= 0
#define STACK_TOP_LIMIT ((size_t)CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP_LIMIT)
#else
#define STACK_TOP_LIMIT SIZE_MAX
#endif

/* Context of the dump in progress (NULL if none), see coredump(). */
static atomic_ptr_t coredump_owner;

#if defined(CONFIG_DEBUG_COREDUMP_DUMP_THREAD_PRIV_STACK)
__weak void arch_coredump_priv_stack_dump(struct k_thread *thread)
{
	/* Stub if architecture has not implemented this. */
	ARG_UNUSED(thread);
}
#endif /* CONFIG_DEBUG_COREDUMP_DUMP_THREAD_PRIV_STACK */

static void dump_header(unsigned int reason)
{
	struct coredump_hdr_t hdr = {
		.id = {'Z', 'E'},
		.hdr_version = COREDUMP_HDR_VER,
		.reason = sys_cpu_to_le16(reason),
	};

	if (sizeof(uintptr_t) == 8) {
		hdr.ptr_size_bits = 6; /* 2^6 = 64 */
	} else if (sizeof(uintptr_t) == 4) {
		hdr.ptr_size_bits = 5; /* 2^5 = 32 */
	} else {
		hdr.ptr_size_bits = 0; /* Unknown */
	}

	hdr.tgt_code = sys_cpu_to_le16(arch_coredump_tgt_code_get());

#ifdef CONFIG_DEBUG_COREDUMP_CRC
	/* Advertise the CRC trailer so host tooling can reject a CRC dump that
	 * was truncated before its trailer (rather than treat it as legacy).
	 */
	hdr.flag |= COREDUMP_HDR_FLAG_CRC;
#endif

	/* Route through coredump_buffer_output() so the header is covered by
	 * the CRC trailer (when CONFIG_DEBUG_COREDUMP_CRC is enabled).
	 */
	coredump_buffer_output((uint8_t *)&hdr, sizeof(hdr));
}

#ifdef CONFIG_DEBUG_COREDUMP_CRC
static void dump_crc_trailer(void)
{
	struct coredump_crc_hdr_t hdr = {
		.id = COREDUMP_CRC_HDR_ID,
		.hdr_version = sys_cpu_to_le16(COREDUMP_CRC_HDR_VER),
		.crc = sys_cpu_to_le32(coredump_running_crc),
	};

	/* Write the trailer straight to the backend so the CRC it carries is
	 * not folded into itself.
	 */
	backend_api->buffer_output((uint8_t *)&hdr, sizeof(hdr));
}
#endif /* CONFIG_DEBUG_COREDUMP_CRC */

#if defined(CONFIG_DEBUG_COREDUMP_MEMORY_DUMP_MIN) ||                                              \
	defined(CONFIG_DEBUG_COREDUMP_MEMORY_DUMP_THREADS)

static inline void select_stack_region(const struct k_thread *thread, bool is_current,
				       uintptr_t *start, uintptr_t *end)
{
	uintptr_t sp;
	size_t limit;

	*start = thread->stack_info.start;
	*end = thread->stack_info.start + thread->stack_info.size;

	if (!IS_ENABLED(CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP)) {
		return;
	}

	sp = arch_coredump_stack_ptr_get(thread);

	if (IN_RANGE(sp, *start, *end)) {
		/* Skip ahead to the stack pointer. */
		*start = sp;
	}

	/* Make sure no more than STACK_TOP_LIMIT[_FOR_CURRENT] bytes of the stack are dumped. */
	limit = (is_current ? STACK_TOP_LIMIT_FOR_CURRENT : STACK_TOP_LIMIT);
	*end = *start + MIN((size_t)(*end - *start), limit);
}

static void dump_thread(struct k_thread *thread, bool is_current)
{
	uintptr_t start_addr;
	uintptr_t end_addr;

	/*
	 * When dumping minimum information,
	 * the current thread struct and stack need to
	 * be dumped so debugger can examine them.
	 */

	if (thread == NULL) {
		return;
	}

	start_addr = POINTER_TO_UINT(thread);
	end_addr = start_addr + sizeof(*thread);
	coredump_memory_dump(start_addr, end_addr);

	select_stack_region(thread, is_current, &start_addr, &end_addr);
	coredump_memory_dump(start_addr, end_addr);

#if defined(CONFIG_DEBUG_COREDUMP_DUMP_THREAD_PRIV_STACK)
	if (k_thread_is_user_thread(thread)) {
		arch_coredump_priv_stack_dump(thread);
	}
#endif /* CONFIG_DEBUG_COREDUMP_DUMP_THREAD_PRIV_STACK */
}
#endif

#if defined(CONFIG_COREDUMP_DEVICE)
static void process_coredump_dev_memory(const struct device *dev)
{
	DEVICE_API_GET(coredump, dev)->dump(dev);
}
#endif

void process_memory_region_list(struct k_thread *current)
{
#ifdef CONFIG_DEBUG_COREDUMP_MEMORY_DUMP_LINKER_RAM
	unsigned int idx = 0;

	while (true) {
		struct z_coredump_memory_region_t *r =
			&z_coredump_memory_regions[idx];

		if (r->end == POINTER_TO_UINT(NULL)) {
			break;
		}

		coredump_memory_dump(r->start, r->end);

		idx++;
	}
#endif

#ifdef CONFIG_DEBUG_COREDUMP_MEMORY_DUMP_THREADS
	{
		struct k_thread *thread;
		unsigned int n;
		/*
		 * Defensive bound on the walk below: not a real thread-count
		 * limit, just insurance against an infinite loop if the list
		 * is ever seen mid-corruption (e.g. a concurrent unlink on
		 * another CPU leaves next_thread pointing back into itself).
		 */
		const unsigned int max_threads = 4096U;
#ifdef CONFIG_SMP
		k_spinlock_key_t key = {0};
		bool locked = false;
		/*
		 * Snapshot the thread pointers while holding
		 * z_thread_monitor_lock, then release it before calling
		 * dump_thread() for each snapshotted thread below.
		 * dump_thread() can be slow (e.g. the UDP backend transmits
		 * every thread's stack over the network), and holding this
		 * lock across that I/O starves any other CPU whose thread
		 * naturally exits while the dump is in progress: its
		 * k_thread_abort() -> halt_thread() -> z_thread_monitor_exit()
		 * path needs this same lock, so that CPU would spin for the
		 * entire dump duration instead of completing a normal exit.
		 *
		 * Like k_thread_foreach_unlocked(), the snapshot stabilizes the
		 * list for traversal but does not pin each thread object against
		 * concurrent teardown once the lock is dropped. This is safe here
		 * because it runs only from the fatal path: the panicking CPU has
		 * IRQs locked and does not reschedule, so it cannot itself free a
		 * thread mid-dump, and a peer CPU that aborts a thread blocks in
		 * halt_thread() -> z_thread_monitor_exit() waiting on the very
		 * lock this loop just released and re-derefs nothing until the
		 * dump completes. (The freeze/thaw follow-up additionally holds
		 * the peers frozen for the duration.)
		 */
		struct k_thread *snapshot[COREDUMP_THREAD_SNAPSHOT_MAX];
		unsigned int snapshot_count = 0;

		/*
		 * Try to take z_thread_monitor_lock so the list is stable
		 * against concurrent k_thread_create()/k_thread_abort() on
		 * another CPU. Use trylock rather than a blocking lock: if
		 * the crashing CPU itself already holds this lock (e.g. it
		 * faulted inside k_thread_create()/k_thread_abort()),
		 * blocking here would deadlock the dump on the same CPU and
		 * lose the entire capture. If the lock is contended or held,
		 * fall back to a bounded lock-free walk -- a racy read of a
		 * single thread entry is preferable to no dump at all.
		 *
		 * When CONFIG_SPIN_VALIDATE is enabled, k_spin_trylock()
		 * asserts (via z_spinlock_validate_pre()) that the current
		 * CPU does not already hold the lock. In the fatal path the
		 * crashing CPU may indeed already hold it, so calling trylock
		 * would trip the assert and recurse into the fault handler.
		 * Probe with z_spin_lock_valid() first and skip locking in
		 * that case, falling back to the bounded lock-free walk.
		 */
#ifdef CONFIG_SPIN_VALIDATE
		if (z_spin_lock_valid(&z_thread_monitor_lock)) {
			locked = k_spin_trylock(&z_thread_monitor_lock, &key) == 0;
		}
#else
		locked = k_spin_trylock(&z_thread_monitor_lock, &key) == 0;
#endif /* CONFIG_SPIN_VALIDATE */

		for (thread = _kernel.threads, n = 0;
		     (thread != NULL) && (n < max_threads);
		     thread = thread->next_thread, n++) {
			if ((thread != current) &&
			    (snapshot_count < COREDUMP_THREAD_SNAPSHOT_MAX)) {
				snapshot[snapshot_count++] = thread;
			}
			/*
			 * The faulting thread has already been dumped and is excluded
			 * from the snapshot.
			 * If the list is longer than the snapshot capacity the
			 * remaining threads are truncated to the first N rather than
			 * risking unbounded fatal-path stack; raise
			 * CONFIG_DEBUG_COREDUMP_THREAD_SNAPSHOT_MAX to capture
			 * more. A mid-dump diagnostic is deliberately not
			 * emitted here: it would inject stray bytes into the
			 * backend's coredump stream and break host-side parsing.
			 */
		}

		if (locked) {
			k_spin_unlock(&z_thread_monitor_lock, key);
		}

		for (n = 0; n < snapshot_count; n++) {
			dump_thread(snapshot[n], /* is_current */ false);
		}
#else
		/*
		 * On uniprocessor, IRQs are already locked by the exception
		 * entry path so no other context can modify the list.
		 * The faulting thread has already been dumped and is skipped.
		 */
		for (thread = _kernel.threads, n = 0;
		     (thread != NULL) && (n < max_threads);
		     thread = thread->next_thread, n++) {
			if (thread != current) {
				dump_thread(thread, /* is_current */ false);
			}
		}
#endif /* CONFIG_SMP */

		/*
		 * Dump the ISR (interrupt) stack for every CPU so that crashes
		 * occurring inside an interrupt handler on any core are captured.
		 * On uniprocessor this is identical to the original single-CPU
		 * dump; on SMP it covers all CONFIG_MP_MAX_NUM_CPUS cores.
		 */
		for (int cpu = 0; cpu < CONFIG_MP_MAX_NUM_CPUS; cpu++) {
			char *irq_sp = _kernel.cpus[cpu].irq_stack;
			uintptr_t isr_start =
				POINTER_TO_UINT(irq_sp) - CONFIG_ISR_STACK_SIZE;

			coredump_memory_dump(isr_start, POINTER_TO_UINT(irq_sp));
		}
	}
#endif /* CONFIG_DEBUG_COREDUMP_MEMORY_DUMP_THREADS */

#if defined(CONFIG_COREDUMP_DEVICE)
#define MY_FN(inst) process_coredump_dev_memory(DEVICE_DT_INST_GET(inst));
	DT_INST_FOREACH_STATUS_OKAY(MY_FN)
#endif
}

#ifdef CONFIG_DEBUG_COREDUMP_THREADS_METADATA
static void dump_threads_metadata(void)
{
	struct coredump_threads_meta_hdr_t hdr = {
		.id = THREADS_META_HDR_ID,
		.hdr_version = THREADS_META_HDR_VER,
		.num_bytes = 0,
	};

	hdr.num_bytes += sizeof(_kernel);

	coredump_buffer_output((uint8_t *)&hdr, sizeof(hdr));
	coredump_buffer_output((uint8_t *)&_kernel, sizeof(_kernel));
}
#endif /* CONFIG_DEBUG_COREDUMP_THREADS_METADATA */

void coredump(unsigned int reason, const struct arch_esf *esf,
	      struct k_thread *thread)
{
	void *self = (thread != NULL) ? (void *)thread : (void *)&coredump_owner;

	/*
	 * Only one dump may run at a time. A fatal error raised from within
	 * a dump (e.g. an assertion or a fault in the backend) must not
	 * re-enter the backend, so it is not dumped. As the interrupted dump
	 * may never resume, it is abandoned so that later errors still get
	 * dumped if the system recovers from this one.
	 */
	if (!atomic_ptr_cas(&coredump_owner, NULL, self)) {
		(void)atomic_ptr_cas(&coredump_owner, self, NULL);
		return;
	}

	z_coredump_start();

#ifdef CONFIG_DEBUG_COREDUMP_CRC
	/* Seed from 0x0 to match crc32_ieee(). */
	coredump_running_crc = 0U;
#endif

#ifdef CONFIG_DEBUG_COREDUMP_SMP_FREEZE_CPUS
	/*
	 * Freeze every other CPU as early as possible so their captured
	 * register state reflects the moment of the panic, not whatever
	 * they've done since. Thawed at the very end, after the
	 * memory-region walk below has read each thread's (possibly
	 * frozen) stack/struct, to avoid a torn read if a frozen thread
	 * resumed mid-dump.
	 */
	arch_coredump_freeze_other_cpus();
#endif

	dump_header(reason);

	if (esf != NULL) {
		arch_coredump_info_dump(esf);
	}

#ifdef CONFIG_DEBUG_COREDUMP_THREADS_METADATA
	dump_threads_metadata();
#endif

#ifdef CONFIG_DEBUG_COREDUMP_SMP_FREEZE_CPUS
	for (unsigned int cpu = 0; cpu < CONFIG_MP_MAX_NUM_CPUS; cpu++) {
		arch_coredump_cpu_snapshot_dump(cpu);
	}
#endif

	if (thread != NULL) {
#if defined(CONFIG_DEBUG_COREDUMP_MEMORY_DUMP_MIN) ||                                              \
	defined(CONFIG_DEBUG_COREDUMP_MEMORY_DUMP_THREADS)
		/* Dump the faulting thread first before other threads fill the backend. */
		dump_thread(thread, /* is_current */ true);
#endif
	}

	process_memory_region_list(thread);

#ifdef CONFIG_DEBUG_COREDUMP_SMP_FREEZE_CPUS
	arch_coredump_thaw_other_cpus();
#endif

#ifdef CONFIG_DEBUG_COREDUMP_CRC
	dump_crc_trailer();
#endif

	z_coredump_end();

	(void)atomic_ptr_cas(&coredump_owner, self, NULL);
}

void z_coredump_start(void)
{
	backend_api->start();
}

void z_coredump_end(void)
{
	backend_api->end();
}

void coredump_buffer_output(uint8_t *buf, size_t buflen)
{
	if ((buf == NULL) || (buflen == 0)) {
		/* Invalid buffer, skip */
		return;
	}

#ifdef CONFIG_DEBUG_COREDUMP_CRC
	/*
	 * Some dumped regions are volatile - most notably the ISR/exception
	 * stack this dump routine is itself running on. Reading the source
	 * buffer once for the CRC and letting the backend read it again for
	 * output would let those two reads observe different bytes, so the
	 * CRC would not match the emitted stream. Copy each chunk into a
	 * scratch buffer and both CRC and emit from that same copy, so the
	 * trailer always describes exactly what was written out.
	 *
	 * The scratch buffer lives in RAM, so in a whole-image dump the pass
	 * eventually reaches the scratch's own address and the source range
	 * handed here overlaps the scratch. memmove() keeps that well-defined;
	 * the bytes emitted for the scratch footprint are just its transient
	 * content, which the CRC covers like any other emitted byte. This needs
	 * no cooperation from the (board-overridable) memory-region list.
	 * coredump runs single-threaded on the fatal path (other CPUs frozen),
	 * so the shared buffer needs no locking.
	 */
	uint8_t *src = buf;
	size_t remaining = buflen;

	while (remaining > 0U) {
		size_t chunk = MIN(remaining, sizeof(z_coredump_crc_scratch));

		(void)memmove(z_coredump_crc_scratch, src, chunk);
		coredump_running_crc =
			coredump_crc32_update(coredump_running_crc, z_coredump_crc_scratch, chunk);
		backend_api->buffer_output(z_coredump_crc_scratch, chunk);

		src += chunk;
		remaining -= chunk;
	}

	return;
#else
	backend_api->buffer_output(buf, buflen);
#endif
}

void coredump_memory_dump(uintptr_t start_addr, uintptr_t end_addr)
{
	struct coredump_mem_hdr_t m;
	size_t len;

	if ((start_addr == POINTER_TO_UINT(NULL)) ||
	    (end_addr == POINTER_TO_UINT(NULL))) {
		return;
	}

	if (start_addr >= end_addr) {
		return;
	}

	len = end_addr - start_addr;

	m.id = COREDUMP_MEM_HDR_ID;
	m.hdr_version = COREDUMP_MEM_HDR_VER;

	if (sizeof(uintptr_t) == 8) {
		m.start	= sys_cpu_to_le64(start_addr);
		m.end = sys_cpu_to_le64(end_addr);
	} else if (sizeof(uintptr_t) == 4) {
		m.start	= sys_cpu_to_le32(start_addr);
		m.end = sys_cpu_to_le32(end_addr);
	}

	coredump_buffer_output((uint8_t *)&m, sizeof(m));

	coredump_buffer_output((uint8_t *)start_addr, len);
}

int coredump_query(enum coredump_query_id query_id, void *arg)
{
	int ret;

	if (backend_api->query == NULL) {
		ret = -ENOTSUP;
	} else {
		ret = backend_api->query(query_id, arg);
	}

	return ret;
}

int coredump_cmd(enum coredump_cmd_id cmd_id, void *arg)
{
	int ret;

	if (backend_api->cmd == NULL) {
		ret = -ENOTSUP;
	} else {
		ret = backend_api->cmd(cmd_id, arg);
	}

	return ret;
}
