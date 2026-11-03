/*
 *  Copyright (c) 2026 Picoheart Inc.
 *  Copyright (c) 2026 LiuQian.andy <liuqian.andy@picoheart.com>
 *
 *  SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/sys/heaptrace.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/heap_listener.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

LOG_MODULE_REGISTER(heaptrace, CONFIG_HEAPTRACE_LOG_LEVEL);

#define HEAPTRACE_MAX_RECORDS        CONFIG_HEAPTRACE_MAX_RECORDS
#define HEAPTRACE_MAX_RESIZE_RECORDS CONFIG_HEAPTRACE_MAX_RESIZE_RECORDS
#define HEAPTRACE_MAX_HEAPS          2

#if defined(CONFIG_HEAPTRACE_BACKTRACE)
#define HEAPTRACE_BACKTRACE_DEPTH CONFIG_HEAPTRACE_BACKTRACE_DEPTH
#define HEAPTRACE_BACKTRACE_SKIP  CONFIG_HEAPTRACE_BACKTRACE_SKIP
#include <zephyr/arch/arch_interface.h>
#endif

struct heaptrace_record {
	void *ptr;
	size_t size;
	uintptr_t heap_id;

	k_tid_t alloc_tid;
	/*
	 * Snapshot the thread name at allocation time.  Storing it
	 * immediately keeps the record self-contained: by the time a
	 * shell command looks up the record by tid the thread may
	 * have already exited and k_thread_name_get() would return
	 * nothing useful.
	 */
	char alloc_thread_name[HEAPTRACE_THREAD_NAME_LEN];
	uint32_t alloc_time_ms;
	unsigned int alloc_cpu;

	int bt_depth;
#if defined(CONFIG_HEAPTRACE_BACKTRACE)
	unsigned long bt_buf[HEAPTRACE_BACKTRACE_DEPTH];
#endif

	bool used;

	/*
	 * In-place realloc is notified by the allocator as an alloc(new)
	 * event immediately followed by a free(old) event for the same
	 * pointer.  Set when the alloc half of such a pair refreshes this
	 * record, so that the free half is recognized as part of the resize
	 * instead of dropping the record of a still-live block.
	 */
	bool resize_pending;
};

struct heaptrace_filter_state {
	enum heaptrace_filter_type type;
	union {
		k_tid_t tid;
		char name[HEAPTRACE_THREAD_NAME_LEN];
		unsigned int cpu_id;
	} val;
};

struct heaptrace_resize_record {
	uintptr_t heap_id;
	void *old_end;
	void *new_end;
	k_tid_t tid;
	char thread_name[HEAPTRACE_THREAD_NAME_LEN];
	uint32_t time_ms;
	unsigned int cpu;
};

struct heaptrace_heap_boundary {
	uintptr_t heap_id;
	void *heap_start;
	void *heap_end;
	bool valid;
};

static struct heaptrace_record heaptrace_records[HEAPTRACE_MAX_RECORDS];
static struct k_spinlock heaptrace_lock;
static struct heaptrace_filter_state heaptrace_filter;
static struct heaptrace_resize_record heaptrace_resizes[HEAPTRACE_MAX_RESIZE_RECORDS];
static int heaptrace_resize_head;
static int heaptrace_resize_count;
static struct heaptrace_heap_boundary heaptrace_heaps[HEAPTRACE_MAX_HEAPS];
static bool heaptrace_table_full_logged;
/*
 * Set once an allocation event has been dropped because the record table was
 * full.  The dropped blocks may still be live, so their eventual frees cannot
 * find a record through no fault of the allocator.  Unlike
 * heaptrace_table_full_logged this is not cleared when a tracked record is
 * freed: freeing a block only opens a slot, it does not drain the blocks that
 * were dropped while the table was full.
 */
static bool heaptrace_alloc_dropped;

#if defined(CONFIG_HEAPTRACE_BACKTRACE)

struct bt_collect_ctx {
	int cnt;
	int max;
	int skip;
	unsigned long *buf;
};

static bool bt_collect_cb(void *cookie, unsigned long addr)
{
	struct bt_collect_ctx *ctx = cookie;

	if (ctx->skip > 0) {
		ctx->skip--;
		return true;
	}

	if (ctx->cnt >= ctx->max) {
		return false;
	}

	ctx->buf[ctx->cnt] = addr;
	ctx->cnt++;
	return true;
}

static int heaptrace_capture_backtrace(unsigned long *buf, int max_depth,
				       const struct k_thread *thread)
{
	struct bt_collect_ctx ctx = {
		.cnt = 0,
		.max = max_depth,
		.skip = HEAPTRACE_BACKTRACE_SKIP,
		.buf = buf,
	};

	arch_stack_walk(bt_collect_cb, &ctx, thread, NULL);
	return ctx.cnt;
}

#endif

const char *heaptrace_heap_id_to_name(uintptr_t heap_id)
{
	if (heap_id == HEAP_ID_LIBC) {
		return "libc";
	}
	return "sys_heap";
}

static void heaptrace_get_thread_name_by_tid(k_tid_t tid, char *buf, size_t len)
{
	const char *name;

	if (buf == NULL || len == 0U) {
		return;
	}

	if (tid == NULL) {
		/* Interrupt context and pre-kernel initialization: no thread. */
		snprintk(buf, len, "%s", k_is_in_isr() ? "<isr>" : "<boot>");
		return;
	}

	name = k_thread_name_get(tid);
	if (name != NULL && name[0] != '\0') {
		strncpy(buf, name, len - 1);
		buf[len - 1] = '\0';
	} else {
		snprintk(buf, len, "<unnamed>:%p", tid);
	}
}

static int heaptrace_find_record_by_ptr_nolock(void *ptr)
{
	for (int i = 0; i < HEAPTRACE_MAX_RECORDS; i++) {
		if (heaptrace_records[i].used && heaptrace_records[i].ptr == ptr) {
			return i;
		}
	}
	return -1;
}

static int heaptrace_find_free_slot_nolock(void)
{
	for (int i = 0; i < HEAPTRACE_MAX_RECORDS; i++) {
		if (!heaptrace_records[i].used) {
			return i;
		}
	}
	return -1;
}

static unsigned int heaptrace_current_cpu_id(void)
{
#ifdef CONFIG_SMP
	return arch_curr_cpu()->id;
#else
	return 0;
#endif
}

static bool heaptrace_event_matches_filter_nolock(k_tid_t tid, unsigned int cpu)
{
	const char *name;

	switch (heaptrace_filter.type) {
	case HEAPTRACE_FILTER_TID:
		return tid == heaptrace_filter.val.tid;
	case HEAPTRACE_FILTER_CPU:
		return cpu == heaptrace_filter.val.cpu_id;
	case HEAPTRACE_FILTER_NAME:
		/* ISR and pre-kernel allocations carry no tid and cannot match. */
		if (tid == NULL) {
			return false;
		}
		name = k_thread_name_get(tid);
		if (name != NULL && strstr(name, heaptrace_filter.val.name) != NULL) {
			return true;
		}
		return false;
	default:
		return true;
	}
}

static struct heaptrace_heap_boundary *heaptrace_find_boundary_nolock(uintptr_t heap_id)
{
	for (int i = 0; i < HEAPTRACE_MAX_HEAPS; i++) {
		if (heaptrace_heaps[i].valid && heaptrace_heaps[i].heap_id == heap_id) {
			return &heaptrace_heaps[i];
		}
	}
	return NULL;
}

static struct heaptrace_heap_boundary *heaptrace_find_free_boundary_nolock(void)
{
	for (int i = 0; i < HEAPTRACE_MAX_HEAPS; i++) {
		if (!heaptrace_heaps[i].valid) {
			return &heaptrace_heaps[i];
		}
	}
	return NULL;
}

/*
 * Return the thread owning the current allocation context.  Interrupt
 * handlers and pre-kernel initialization have no real thread: return NULL
 * rather than blaming the thread the interrupt preempted, and avoid the
 * k_current_get() pre-kernel assertion.
 */
static k_tid_t heaptrace_current_tid(void)
{
	if (k_is_in_isr() || k_is_pre_kernel()) {
		return NULL;
	}

	return k_current_get();
}

/*
 * k_uptime_get_32() may reach the system timer, which is not running yet
 * during pre-kernel initialization.
 */
static uint32_t heaptrace_timestamp_ms(void)
{
	return k_is_pre_kernel() ? 0U : k_uptime_get_32();
}

void heaptrace_alloc(void *ptr, size_t size, uintptr_t heap_id)
{
	k_tid_t tid;
	unsigned int cpu;
	int idx;
	k_spinlock_key_t key;
#if defined(CONFIG_HEAPTRACE_BACKTRACE)
	unsigned long bt_buf[HEAPTRACE_BACKTRACE_DEPTH];
	int bt_depth = 0;
#endif

	if (ptr == NULL || size == 0U) {
		return;
	}

	/*
	 * Interrupt-context and pre-kernel allocations have no owning thread:
	 * record a NULL tid with the "<isr>" or "<boot>" pseudo-name instead of
	 * blaming the preempted thread.
	 */
	tid = heaptrace_current_tid();
	cpu = heaptrace_current_cpu_id();

	key = k_spin_lock(&heaptrace_lock);

	idx = heaptrace_find_record_by_ptr_nolock(ptr);
	if (idx >= 0) {
		/*
		 * The pointer is already tracked: this is the alloc half of
		 * an in-place realloc.  sys_heap_realloc() notifies a resize
		 * as alloc(ptr, new_size) immediately followed by
		 * free(ptr, old_size), on both the shrink and the expand
		 * path, so that accounting listeners see the correct delta.
		 * Refresh the size and mark the record so that the companion
		 * free is absorbed as part of the resize instead of dropping
		 * the record of a still-live block.  Like the free path,
		 * this is not gated by the acquisition filter: the realloc
		 * may run in a different thread than the original
		 * allocation, and dropping the resize would make the
		 * unfiltered companion free clear the record.
		 */
		if (heaptrace_records[idx].resize_pending) {
			/* Companion free of an earlier resize never arrived. */
			void *dup_ptr = ptr;
			size_t dup_old_size = heaptrace_records[idx].size;
			k_tid_t dup_old_alloc_tid = heaptrace_records[idx].alloc_tid;
			uint32_t dup_old_alloc_ms = heaptrace_records[idx].alloc_time_ms;

			heaptrace_records[idx].size = size;
			heaptrace_records[idx].resize_pending = true;
			k_spin_unlock(&heaptrace_lock, key);

			LOG_WRN("alloc duplicate ptr=%p old_size=%zu new_size=%zu "
				"old_alloc_tid=%p old_alloc_ms=%u "
				"(possible missed free or allocator corruption)",
				dup_ptr, dup_old_size, size, dup_old_alloc_tid, dup_old_alloc_ms);
			return;
		}

		heaptrace_records[idx].size = size;
		heaptrace_records[idx].resize_pending = true;
		k_spin_unlock(&heaptrace_lock, key);

		LOG_DBG("resize ptr=%p new_size=%zu heap=%s", ptr, size,
			heaptrace_heap_id_to_name(heap_id));
		return;
	}

	if (!heaptrace_event_matches_filter_nolock(tid, cpu)) {
		k_spin_unlock(&heaptrace_lock, key);
		return;
	}

#if defined(CONFIG_HEAPTRACE_BACKTRACE)
	/* The event passed the filter and will be recorded: drop heaptrace
	 * around the backtrace capture so the unwind does not nest inside an
	 * extra lock.  This callback still runs under heap_listener_lock
	 * (interrupts masked) -- the unlock here removes one nesting level,
	 * not the critical section.  Events discarded above (resize halves,
	 * filtered-out allocations) skip the unwind entirely.
	 */
	k_spin_unlock(&heaptrace_lock, key);
	/*
	 * Only thread-context allocations get a backtrace: ISR and pre-kernel
	 * events have no thread to walk, and arch_stack_walk() would fall back
	 * to _current, which is NULL before the kernel is up.
	 */
	if (tid != NULL) {
		bt_depth = heaptrace_capture_backtrace(bt_buf, HEAPTRACE_BACKTRACE_DEPTH, tid);
	}
	key = k_spin_lock(&heaptrace_lock);
#endif

	idx = heaptrace_find_free_slot_nolock();

	if (idx < 0) {
		heaptrace_alloc_dropped = true;
		if (!heaptrace_table_full_logged) {
			heaptrace_table_full_logged = true;
			k_spin_unlock(&heaptrace_lock, key);
			LOG_ERR("record table full, ptr=%p size=%zu", ptr, size);
			return;
		}
		k_spin_unlock(&heaptrace_lock, key);
		return;
	}

	memset(&heaptrace_records[idx], 0, sizeof(heaptrace_records[idx]));
	heaptrace_records[idx].used = true;
	heaptrace_records[idx].ptr = ptr;
	heaptrace_records[idx].size = size;
	heaptrace_records[idx].heap_id = heap_id;
	heaptrace_records[idx].alloc_tid = tid;
	heaptrace_records[idx].alloc_time_ms = heaptrace_timestamp_ms();
	heaptrace_records[idx].alloc_cpu = cpu;
	heaptrace_get_thread_name_by_tid(tid, heaptrace_records[idx].alloc_thread_name,
					 sizeof(heaptrace_records[idx].alloc_thread_name));

#if defined(CONFIG_HEAPTRACE_BACKTRACE)
	heaptrace_records[idx].bt_depth = bt_depth;
	memcpy(heaptrace_records[idx].bt_buf, bt_buf, (size_t)bt_depth * sizeof(unsigned long));
#endif

	k_spin_unlock(&heaptrace_lock, key);
}

void heaptrace_free(void *ptr, size_t size, uintptr_t heap_id)
{
	int idx;
	k_tid_t tid;
	k_spinlock_key_t key;

	if (ptr == NULL) {
		return;
	}

	tid = heaptrace_current_tid();

	key = k_spin_lock(&heaptrace_lock);

	/*
	 * The acquisition filter only gates which alloc events are recorded.
	 * Free must always attempt removal: a block allocated by a filtered
	 * thread may be freed by another thread, and dropping the free here
	 * would leave the record in the table forever, reporting a phantom
	 * leak.
	 */
	idx = heaptrace_find_record_by_ptr_nolock(ptr);
	if (idx < 0) {
		/*
		 * A missing record is expected when the acquisition filter
		 * is active (the alloc was filtered out), when an earlier
		 * alloc was dropped because the record table was full
		 * (heaptrace_alloc_dropped stays set until reset: freeing a
		 * tracked block only opens a slot, the dropped blocks may
		 * still be live), or while the table is currently full.  In
		 * all these cases the free cannot find a matching entry
		 * through no fault of the allocator, so log at DBG to avoid
		 * flooding the hot path with warnings in exactly the
		 * configurations the filter and the bounded table exist to
		 * support.  Only warn when there is no benign explanation,
		 * which points to a genuine missed free or allocator
		 * corruption.
		 */
		bool benign = (heaptrace_filter.type != HEAPTRACE_FILTER_NONE) ||
			      heaptrace_alloc_dropped ||
			      (heaptrace_find_free_slot_nolock() < 0);

		k_spin_unlock(&heaptrace_lock, key);
		if (benign) {
			LOG_DBG("free untracked ptr=%p size=%zu heap=%s free_tid=%p "
				"(filter active or allocations dropped)",
				ptr, size, heaptrace_heap_id_to_name(heap_id), tid);
		} else {
			LOG_WRN("free unknown ptr=%p size=%zu heap=%s free_tid=%p", ptr, size,
				heaptrace_heap_id_to_name(heap_id), tid);
		}
		return;
	}

	if (heaptrace_records[idx].resize_pending) {
		/*
		 * Free half of an in-place realloc: the allocator notified
		 * alloc(new_size) followed by free(old_size) for the same
		 * pointer.  The block is still live and its record already
		 * carries the refreshed size, so consume the marker and keep
		 * the record instead of dropping it.
		 */
		heaptrace_records[idx].resize_pending = false;
		k_spin_unlock(&heaptrace_lock, key);
		return;
	}

	memset(&heaptrace_records[idx], 0, sizeof(heaptrace_records[idx]));
	heaptrace_table_full_logged = false;

	k_spin_unlock(&heaptrace_lock, key);
}

void heaptrace_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	memset(heaptrace_records, 0, sizeof(heaptrace_records));
	memset(heaptrace_resizes, 0, sizeof(heaptrace_resizes));
	memset(heaptrace_heaps, 0, sizeof(heaptrace_heaps));
	heaptrace_resize_head = 0;
	heaptrace_resize_count = 0;
	heaptrace_table_full_logged = false;
	heaptrace_alloc_dropped = false;
	k_spin_unlock(&heaptrace_lock, key);
}

static void heaptrace_fill_info(struct heaptrace_record_info *info,
				const struct heaptrace_record *rec, unsigned long *bt_copy,
				int bt_copy_len)
{
#if !defined(CONFIG_HEAPTRACE_BACKTRACE)
	ARG_UNUSED(bt_copy);
	ARG_UNUSED(bt_copy_len);
#endif

	info->ptr = rec->ptr;
	info->size = rec->size;
	info->heap_id = rec->heap_id;
	info->alloc_tid = rec->alloc_tid;
	memcpy(info->alloc_thread_name, rec->alloc_thread_name, sizeof(info->alloc_thread_name));
	info->alloc_time_ms = rec->alloc_time_ms;
	info->alloc_cpu = rec->alloc_cpu;
	info->bt_depth = rec->bt_depth;
#if defined(CONFIG_HEAPTRACE_BACKTRACE)
	{
		int n = rec->bt_depth;

		if (n > bt_copy_len) {
			n = bt_copy_len;
		}
		if (n > 0) {
			memcpy(bt_copy, rec->bt_buf, (size_t)n * sizeof(unsigned long));
		}
		info->bt_buf = bt_copy;
	}
#else
	info->bt_buf = NULL;
#endif
}

void heaptrace_foreach_record(heaptrace_record_cb_t cb, void *user_data)
{
	struct heaptrace_record_info info;
#if defined(CONFIG_HEAPTRACE_BACKTRACE)
	unsigned long bt_copy[HEAPTRACE_BACKTRACE_DEPTH];
	const int bt_copy_len = HEAPTRACE_BACKTRACE_DEPTH;
#else
	unsigned long bt_copy[1];
	const int bt_copy_len = 0;
#endif
	int i = 0;

	for (;;) {
		k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

		while (i < HEAPTRACE_MAX_RECORDS && !heaptrace_records[i].used) {
			i++;
		}

		if (i >= HEAPTRACE_MAX_RECORDS) {
			k_spin_unlock(&heaptrace_lock, key);
			return;
		}

		heaptrace_fill_info(&info, &heaptrace_records[i], bt_copy, bt_copy_len);
		i++;

		k_spin_unlock(&heaptrace_lock, key);

		if (!cb(&info, user_data)) {
			return;
		}
	}
}

size_t heaptrace_outstanding_bytes(void)
{
	size_t total = 0;
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	for (int i = 0; i < HEAPTRACE_MAX_RECORDS; i++) {
		if (heaptrace_records[i].used) {
			total += heaptrace_records[i].size;
		}
	}

	k_spin_unlock(&heaptrace_lock, key);
	return total;
}

size_t heaptrace_outstanding_blocks(void)
{
	size_t count = 0;
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	for (int i = 0; i < HEAPTRACE_MAX_RECORDS; i++) {
		if (heaptrace_records[i].used) {
			count++;
		}
	}

	k_spin_unlock(&heaptrace_lock, key);
	return count;
}

struct find_tid_ctx {
	const char *name;
	k_tid_t result;
};

TOOLCHAIN_DISABLE_WARNING(TOOLCHAIN_WARNING_CAST_QUAL)
static void find_tid_cb(const struct k_thread *cthread, void *user_data)
{
	struct find_tid_ctx *ctx = user_data;
	k_tid_t thread = (k_tid_t)cthread;
	const char *name;

	if (ctx->result != NULL) {
		return;
	}

	name = k_thread_name_get(thread);
	if (name != NULL && strstr(name, ctx->name) != NULL) {
		ctx->result = thread;
	}
}
TOOLCHAIN_ENABLE_WARNING(TOOLCHAIN_WARNING_CAST_QUAL)

k_tid_t heaptrace_find_tid_by_name(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return NULL;
	}

	struct find_tid_ctx ctx = {
		.name = name,
		.result = NULL,
	};

	k_thread_foreach(find_tid_cb, &ctx);
	return ctx.result;
}

void heaptrace_set_filter_tid(k_tid_t tid)
{
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	heaptrace_filter.type = HEAPTRACE_FILTER_TID;
	heaptrace_filter.val.tid = tid;

	k_spin_unlock(&heaptrace_lock, key);
}

void heaptrace_set_filter_name(const char *name)
{
	k_spinlock_key_t key;

	if (name == NULL || name[0] == '\0') {
		return;
	}

	key = k_spin_lock(&heaptrace_lock);

	heaptrace_filter.type = HEAPTRACE_FILTER_NAME;
	strncpy(heaptrace_filter.val.name, name, sizeof(heaptrace_filter.val.name) - 1);
	heaptrace_filter.val.name[sizeof(heaptrace_filter.val.name) - 1] = '\0';

	k_spin_unlock(&heaptrace_lock, key);
}

void heaptrace_set_filter_cpu(unsigned int cpu_id)
{
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	heaptrace_filter.type = HEAPTRACE_FILTER_CPU;
	heaptrace_filter.val.cpu_id = cpu_id;

	k_spin_unlock(&heaptrace_lock, key);
}

void heaptrace_clear_filter(void)
{
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	heaptrace_filter.type = HEAPTRACE_FILTER_NONE;
	memset(&heaptrace_filter.val, 0, sizeof(heaptrace_filter.val));

	k_spin_unlock(&heaptrace_lock, key);
}

enum heaptrace_filter_type heaptrace_get_filter_type(void)
{
	enum heaptrace_filter_type type;
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	type = heaptrace_filter.type;
	k_spin_unlock(&heaptrace_lock, key);
	return type;
}

k_tid_t heaptrace_get_filter_tid(void)
{
	k_tid_t tid;
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	tid = heaptrace_filter.val.tid;
	k_spin_unlock(&heaptrace_lock, key);
	return tid;
}

const char *heaptrace_get_filter_name(void)
{
	static char name[HEAPTRACE_THREAD_NAME_LEN];
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	memcpy(name, heaptrace_filter.val.name, HEAPTRACE_THREAD_NAME_LEN);
	k_spin_unlock(&heaptrace_lock, key);
	return name;
}

unsigned int heaptrace_get_filter_cpu(void)
{
	unsigned int cpu;
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	cpu = heaptrace_filter.val.cpu_id;
	k_spin_unlock(&heaptrace_lock, key);
	return cpu;
}

const char *heaptrace_filter_str(char *buf, size_t len)
{
	struct heaptrace_filter_state filter;
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	filter = heaptrace_filter;
	k_spin_unlock(&heaptrace_lock, key);

	switch (filter.type) {
	case HEAPTRACE_FILTER_TID:
		snprintk(buf, len, "tid=%p", filter.val.tid);
		break;
	case HEAPTRACE_FILTER_NAME:
		snprintk(buf, len, "name=\"%s\"", filter.val.name);
		break;
	case HEAPTRACE_FILTER_CPU:
		snprintk(buf, len, "cpu=%u", filter.val.cpu_id);
		break;
	default:
		snprintk(buf, len, "none");
		break;
	}
	return buf;
}

void heaptrace_resize(uintptr_t heap_id, void *old_end, void *new_end)
{
	k_tid_t tid = heaptrace_current_tid();
	unsigned int cpu = heaptrace_current_cpu_id();
	struct heaptrace_heap_boundary *b;
	int idx;
	k_spinlock_key_t key;

	key = k_spin_lock(&heaptrace_lock);

	b = heaptrace_find_boundary_nolock(heap_id);
	if (b == NULL) {
		b = heaptrace_find_free_boundary_nolock();
		if (b != NULL) {
			b->heap_id = heap_id;
			b->heap_start = old_end;
			b->valid = true;
		} else {
			LOG_WRN("no free boundary found heap_id=0x%lx old_end=%p new_end=%p",
				(unsigned long)heap_id, old_end, new_end);
		}
	}
	if (b != NULL) {
		b->heap_end = new_end;
	}

	idx = heaptrace_resize_head;
	heaptrace_resizes[idx].heap_id = heap_id;
	heaptrace_resizes[idx].old_end = old_end;
	heaptrace_resizes[idx].new_end = new_end;
	heaptrace_resizes[idx].tid = tid;
	heaptrace_resizes[idx].time_ms = heaptrace_timestamp_ms();
	heaptrace_resizes[idx].cpu = cpu;
	heaptrace_get_thread_name_by_tid(tid, heaptrace_resizes[idx].thread_name,
					 sizeof(heaptrace_resizes[idx].thread_name));

	heaptrace_resize_head = (heaptrace_resize_head + 1) % HEAPTRACE_MAX_RESIZE_RECORDS;
	if (heaptrace_resize_count < HEAPTRACE_MAX_RESIZE_RECORDS) {
		heaptrace_resize_count++;
	}

	k_spin_unlock(&heaptrace_lock, key);

	LOG_INF("heap %s resized: old_end=%p new_end=%p delta=%+ld tid=%p",
		heaptrace_heap_id_to_name(heap_id), old_end, new_end,
		(long)((intptr_t)new_end - (intptr_t)old_end), tid);
}

void heaptrace_foreach_resize(heaptrace_resize_cb_t cb, void *user_data)
{
	struct heaptrace_resize_info info;
	static struct heaptrace_resize_record snapshot[HEAPTRACE_MAX_RESIZE_RECORDS];
	int start;
	int count;

	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	start = (heaptrace_resize_head - heaptrace_resize_count + HEAPTRACE_MAX_RESIZE_RECORDS) %
		HEAPTRACE_MAX_RESIZE_RECORDS;
	count = heaptrace_resize_count;
	for (int i = 0; i < count; i++) {
		snapshot[i] = heaptrace_resizes[(start + i) % HEAPTRACE_MAX_RESIZE_RECORDS];
	}
	k_spin_unlock(&heaptrace_lock, key);

	for (int i = 0; i < count; i++) {
		info.heap_id = snapshot[i].heap_id;
		info.old_end = snapshot[i].old_end;
		info.new_end = snapshot[i].new_end;
		info.tid = snapshot[i].tid;
		memcpy(info.thread_name, snapshot[i].thread_name, sizeof(info.thread_name));
		info.time_ms = snapshot[i].time_ms;
		info.cpu = snapshot[i].cpu;

		if (!cb(&info, user_data)) {
			return;
		}
	}
}

void heaptrace_foreach_heap(heaptrace_heap_cb_t cb, void *user_data)
{
	struct heaptrace_heap_info info;

	for (int i = 0; i < HEAPTRACE_MAX_HEAPS; i++) {
		k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

		if (!heaptrace_heaps[i].valid) {
			k_spin_unlock(&heaptrace_lock, key);
			continue;
		}

		info.heap_id = heaptrace_heaps[i].heap_id;
		info.heap_start = heaptrace_heaps[i].heap_start;
		info.heap_end = heaptrace_heaps[i].heap_end;
		info.valid = true;

		k_spin_unlock(&heaptrace_lock, key);

		if (!cb(&info, user_data)) {
			return;
		}
	}
}

#ifdef CONFIG_NEWLIB_LIBC_HEAP_LISTENER
static void heaptrace_heap_resize_cb(uintptr_t heap_id, void *old_heap_end, void *new_heap_end)
{
	heaptrace_resize(heap_id, old_heap_end, new_heap_end);
}

static HEAP_LISTENER_RESIZE_DEFINE(heaptrace_libc_resize_listener, HEAP_ID_LIBC,
				   heaptrace_heap_resize_cb);
#endif

#if defined(CONFIG_SYS_HEAP_LISTENER) && (K_HEAP_MEM_POOL_SIZE > 0)
extern struct k_heap _system_heap;

static void heaptrace_heap_alloc_cb(uintptr_t heap_id, void *mem, size_t bytes)
{
	heaptrace_alloc(mem, bytes, heap_id);
}

static void heaptrace_heap_free_cb(uintptr_t heap_id, void *mem, size_t bytes)
{
	heaptrace_free(mem, bytes, heap_id);
}

static HEAP_LISTENER_ALLOC_DEFINE(heaptrace_sysheap_alloc_listener,
				  HEAP_ID_FROM_POINTER(&_system_heap.heap),
				  heaptrace_heap_alloc_cb);
static HEAP_LISTENER_FREE_DEFINE(heaptrace_sysheap_free_listener,
				 HEAP_ID_FROM_POINTER(&_system_heap.heap),
				 heaptrace_heap_free_cb);
#endif

static int heaptrace_init(void)
{
	k_spinlock_key_t key = k_spin_lock(&heaptrace_lock);

	memset(heaptrace_records, 0, sizeof(heaptrace_records));
	memset(heaptrace_resizes, 0, sizeof(heaptrace_resizes));
	memset(heaptrace_heaps, 0, sizeof(heaptrace_heaps));
	heaptrace_resize_head = 0;
	heaptrace_resize_count = 0;
	memset(&heaptrace_filter, 0, sizeof(heaptrace_filter));
	heaptrace_table_full_logged = false;
	heaptrace_alloc_dropped = false;
	k_spin_unlock(&heaptrace_lock, key);

#if defined(CONFIG_NEWLIB_LIBC_HEAP_LISTENER)
	heap_listener_register(&heaptrace_libc_resize_listener);
#endif
#if defined(CONFIG_SYS_HEAP_LISTENER) && (K_HEAP_MEM_POOL_SIZE > 0)
	heap_listener_register(&heaptrace_sysheap_alloc_listener);
	heap_listener_register(&heaptrace_sysheap_free_listener);
#endif

	return 0;
}

SYS_INIT(heaptrace_init, PRE_KERNEL_1, 0);
