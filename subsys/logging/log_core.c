/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "zephyr/logging/log_msg.h"
#include <string.h>
#include <time.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_internal.h>
#include <zephyr/sys/mpsc_pbuf.h>
#include <zephyr/logging/log_link.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/clock.h>
#include <zephyr/init.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <ctype.h>
#include <zephyr/logging/log_frontend.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/logging/log_output_dict.h>
#include <zephyr/logging/log_output_custom.h>
#include <zephyr/linker/utils.h>
#include <zephyr/arch/arch_interface.h>

#if CONFIG_USERSPACE && CONFIG_LOG_ALWAYS_RUNTIME
#include <zephyr/app_memory/app_memdomain.h>
K_APPMEM_PARTITION_DEFINE(k_log_partition);
#endif

LOG_MODULE_REGISTER(log);

#ifndef CONFIG_LOG_PROCESS_THREAD_SLEEP_MS
#define CONFIG_LOG_PROCESS_THREAD_SLEEP_MS 0
#endif

#ifndef CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD
#define CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD 0
#endif

#ifndef CONFIG_LOG_PROCESS_THREAD_STACK_SIZE
#define CONFIG_LOG_PROCESS_THREAD_STACK_SIZE 1
#endif

#ifndef CONFIG_LOG_BLOCK_IN_THREAD_TIMEOUT_MS
#define CONFIG_LOG_BLOCK_IN_THREAD_TIMEOUT_MS 0
#endif

#ifndef CONFIG_LOG_PROCESSING_LATENCY_US
#define CONFIG_LOG_PROCESSING_LATENCY_US 0
#endif

#ifndef CONFIG_LOG_BUFFER_SIZE
#define CONFIG_LOG_BUFFER_SIZE 4
#endif

#ifdef CONFIG_LOG_PROCESS_THREAD_CUSTOM_PRIORITY
#define LOG_PROCESS_THREAD_PRIORITY CONFIG_LOG_PROCESS_THREAD_PRIORITY
#else
#define LOG_PROCESS_THREAD_PRIORITY K_LOWEST_APPLICATION_THREAD_PRIO
#endif

#ifndef CONFIG_LOG_TAG_MAX_LEN
#define CONFIG_LOG_TAG_MAX_LEN 0
#endif

#ifndef CONFIG_LOG_FAILURE_REPORT_PERIOD
#define CONFIG_LOG_FAILURE_REPORT_PERIOD 0
#endif

#define LOG_NO_CPU_OWNER (-1)

#ifndef CONFIG_LOG_ALWAYS_RUNTIME
BUILD_ASSERT(!IS_ENABLED(CONFIG_NO_OPTIMIZATIONS),
	     "CONFIG_LOG_ALWAYS_RUNTIME must be enabled when "
	     "CONFIG_NO_OPTIMIZATIONS is set");
BUILD_ASSERT(!IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE),
	     "CONFIG_LOG_ALWAYS_RUNTIME must be enabled when "
	     "CONFIG_LOG_MODE_IMMEDIATE is set");
#endif

static const log_format_func_t format_table[] = {
	[LOG_OUTPUT_TEXT] = IS_ENABLED(CONFIG_LOG_OUTPUT) ?
						log_output_msg_process : NULL,
	[LOG_OUTPUT_SYST] = IS_ENABLED(CONFIG_LOG_MIPI_SYST_ENABLE) ?
						log_output_msg_syst_process : NULL,
	[LOG_OUTPUT_DICT] = IS_ENABLED(CONFIG_LOG_DICTIONARY_SUPPORT) ?
						log_dict_output_msg_process : NULL,
	[LOG_OUTPUT_CUSTOM] = IS_ENABLED(CONFIG_LOG_CUSTOM_FORMAT_SUPPORT) ?
						log_custom_output_msg_process : NULL,
};

log_format_func_t log_format_func_t_get(uint32_t log_type)
{
	return format_table[log_type];
}

size_t log_format_table_size(void)
{
	return ARRAY_SIZE(format_table);
}

K_SEM_DEFINE(log_process_thread_sem, 0, 1);

static atomic_t initialized;
static bool panic_mode;
static atomic_t backend_attached;
static atomic_t buffered_cnt;
static atomic_t dropped_cnt;
static k_tid_t proc_tid;
static struct k_timer log_process_thread_timer;

static log_timestamp_t dummy_timestamp(void);
static log_timestamp_get_t timestamp_func = dummy_timestamp;
static uint32_t timestamp_freq;
static log_timestamp_t proc_latency;
static uint64_t last_failure_report;
static struct k_spinlock process_lock;
static atomic_t process_lock_owner_cpu = ATOMIC_INIT(LOG_NO_CPU_OWNER);
static union log_msg_generic *current_local_msg;
/*
 * Thread with a message claimed in log_process(), and thread whose context
 * flushes the queue in log_panic() while the others must not claim. Threads
 * rather than CPUs, as a thread keeps what it claimed when it is preempted
 * or moves to another CPU.
 */
static atomic_ptr_t process_owner;
static atomic_ptr_t panic_owner;

static struct mpsc_pbuf_buffer log_buffer;
#ifdef CONFIG_MPSC_PBUF
static uint32_t __aligned(Z_LOG_MSG_ALIGNMENT)
	buf32[CONFIG_LOG_BUFFER_SIZE / sizeof(int)];

static void z_log_notify_drop(const struct mpsc_pbuf_buffer *buffer,
			      const union mpsc_pbuf_generic *item);

static const struct mpsc_pbuf_buffer_config mpsc_config = {
	.buf = (uint32_t *)buf32,
	.size = ARRAY_SIZE(buf32),
	.notify_drop = z_log_notify_drop,
	.get_wlen = log_msg_generic_get_wlen,
	.flags = (IS_ENABLED(CONFIG_LOG_MODE_OVERFLOW) ?
		  MPSC_PBUF_MODE_OVERWRITE : 0) |
		 (IS_ENABLED(CONFIG_LOG_MEM_UTILIZATION) ?
		  MPSC_PBUF_MAX_UTILIZATION : 0)
};
#endif

/* Check that default tag can fit in tag buffer. */
COND_CODE_0(CONFIG_LOG_TAG_MAX_LEN, (),
	(BUILD_ASSERT(sizeof(CONFIG_LOG_TAG_DEFAULT) <= CONFIG_LOG_TAG_MAX_LEN + 1,
		      "Default string longer than tag capacity")));

static char tag[CONFIG_LOG_TAG_MAX_LEN + 1] =
	COND_CODE_0(CONFIG_LOG_TAG_MAX_LEN, ({}), (CONFIG_LOG_TAG_DEFAULT));

static log_timestamp_t dummy_timestamp(void)
{
	return 0;
}

log_timestamp_t z_log_timestamp(void)
{
	return timestamp_func();
}

static void z_log_msg_post_finalize(size_t new_msgs)
{
	size_t cnt = (size_t)atomic_add(&buffered_cnt, new_msgs);

	if (panic_mode) {
		k_spinlock_key_t key = k_spin_lock(&process_lock);
		(void)log_process();

		k_spin_unlock(&process_lock, key);
	} else if (proc_tid != NULL) {
		if (CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD == 0) {
			/* Trigger is disabled. Use only timeout to trigger processing thread. */
			if (cnt == 0) {
				k_timer_start(&log_process_thread_timer,
					      K_MSEC(CONFIG_LOG_PROCESS_THREAD_SLEEP_MS),
					      K_NO_WAIT);
			}
		} else if (CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD == 1) {
			/* Trigger is 1. Wake up processing thread once any message arrives. */
			if (cnt == 0) {
				k_sem_give(&log_process_thread_sem);
			}
		} else {
			/* Trigger is greater than 1. Use timeout to trigger processing thread.
			 * Force thread to wake up if number of messages exceeds the threshold.
			 */
			if ((cnt == 0) &&
			    (!IS_ENABLED(CONFIG_LOG_MULTIDOMAIN) ||
			     (new_msgs < CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD))) {
				k_timer_start(&log_process_thread_timer,
					      K_MSEC(CONFIG_LOG_PROCESS_THREAD_SLEEP_MS),
					      K_NO_WAIT);
			} else if ((cnt + new_msgs) >= CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD) {
				k_timer_stop(&log_process_thread_timer);
				k_sem_give(&log_process_thread_sem);
			} else {
				/* No action needed. Message processing will be triggered by the
				 * timeout or when number of upcoming messages exceeds the
				 * threshold.
				 */
			}
		}
	}
}

const struct log_backend *log_format_set_all_active_backends(size_t log_type)
{
	const struct log_backend *failed_backend = NULL;

	STRUCT_SECTION_FOREACH(log_backend, backend) {
		if (log_backend_is_active(backend)) {
			int retCode = log_backend_format_set(backend, log_type);

			if (retCode != 0) {
				failed_backend = backend;
			}
		}
	}
	return failed_backend;
}

void z_log_vprintk(const char *fmt, va_list ap)
{
	if (!IS_ENABLED(CONFIG_LOG_PRINTK)) {
		return;
	}

	z_log_msg_runtime_vcreate(Z_LOG_LOCAL_DOMAIN_ID, NULL,
				   LOG_LEVEL_INTERNAL_RAW_STRING, NULL, 0,
				   Z_LOG_MSG_CBPRINTF_FLAGS(0),
				   fmt, ap);
}

#ifndef CONFIG_LOG_TIMESTAMP_USE_REALTIME
static log_timestamp_t default_get_timestamp(void)
{
	return IS_ENABLED(CONFIG_LOG_TIMESTAMP_64BIT) ?
		sys_clock_tick_get() : k_cycle_get_32();
}

static log_timestamp_t default_lf_get_timestamp(void)
{
	return IS_ENABLED(CONFIG_LOG_TIMESTAMP_64BIT) ?
		k_uptime_get() : k_uptime_get_32();
}
#else
static log_timestamp_t default_rt_get_timestamp(void)
{
	struct timespec tspec;

	sys_clock_gettime(SYS_CLOCK_REALTIME, &tspec);

	return ((uint64_t)tspec.tv_sec * MSEC_PER_SEC) + (tspec.tv_nsec / NSEC_PER_MSEC);
}
#endif /* CONFIG_LOG_TIMESTAMP_USE_REALTIME */

void log_core_init(void)
{
	panic_mode = false;
	dropped_cnt = 0;
	buffered_cnt = 0;

	if (IS_ENABLED(CONFIG_LOG_FRONTEND)) {
		log_frontend_init();

		if (IS_ENABLED(CONFIG_LOG_RUNTIME_FILTERING)) {
			for (uint16_t s = 0; s < log_src_cnt_get(0); s++) {
				log_frontend_filter_set(s, CONFIG_LOG_MAX_LEVEL);
			}
		}

		if (IS_ENABLED(CONFIG_LOG_FRONTEND_ONLY)) {
			return;
		}
	}

	/* Set default timestamp. */
#ifdef CONFIG_LOG_TIMESTAMP_USE_REALTIME
	log_set_timestamp_func(default_rt_get_timestamp, 1000U);
#else
	if (sys_clock_hw_cycles_per_sec() > 1000000) {
		log_set_timestamp_func(default_lf_get_timestamp, 1000U);
	} else {
		uint32_t freq = IS_ENABLED(CONFIG_LOG_TIMESTAMP_64BIT) ?
			CONFIG_SYS_CLOCK_TICKS_PER_SEC : sys_clock_hw_cycles_per_sec();
		log_set_timestamp_func(default_get_timestamp, freq);
	}
#endif /* CONFIG_LOG_TIMESTAMP_USE_REALTIME */

	if (IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)) {
		z_log_msg_init();
	}

	if (IS_ENABLED(CONFIG_LOG_RUNTIME_FILTERING)) {
		z_log_runtime_filters_init();
	}

	STRUCT_SECTION_FOREACH(log_backend, backend) {
		uint32_t id;
		/* As first slot in filtering mask is reserved, backend ID has offset.*/
		id = LOG_FILTER_FIRST_BACKEND_SLOT_IDX;
		id += backend - log_backend_get(0);
		log_backend_id_set(backend, id);
	}
}

static uint32_t activate_foreach_backend(uint32_t mask)
{
	uint32_t mask_cpy = mask;

	while (mask_cpy) {
		uint32_t i = __builtin_ctz(mask_cpy);
		const struct log_backend *backend = log_backend_get(i);

		mask_cpy &= ~BIT(i);
		if (backend->autostart && (log_backend_is_ready(backend) == 0)) {
			uint32_t level = CONFIG_LOG_MAX_LEVEL;

#if defined(CONFIG_LOG_RUNTIME_FILTERING) && defined(CONFIG_LOG_RUNTIME_DEFAULT_LEVEL)
			level = CONFIG_LOG_RUNTIME_DEFAULT_LEVEL;
#endif
			mask &= ~BIT(i);
			log_backend_enable(backend, backend->cb->ctx, level);
		}
	}

	return mask;
}

static uint32_t z_log_init(bool blocking, bool can_sleep)
{
	uint32_t mask = 0;

	if (IS_ENABLED(CONFIG_LOG_FRONTEND_ONLY)) {
		return 0;
	}

	if (IS_ENABLED(CONFIG_LOG_RUNTIME_FILTERING)) {
		/* Each backend needs its own runtime filter slot. */
		__ASSERT_NO_MSG(log_backend_count_get() <= LOG_FILTERS_MAX_BACKENDS);
	}

	/* The activation mask has one bit per backend. */
	__ASSERT_NO_MSG(log_backend_count_get() <= sizeof(mask) * BITS_PER_BYTE);

	if (atomic_inc(&initialized) != 0) {
		return 0;
	}

	if (IS_ENABLED(CONFIG_LOG_MULTIDOMAIN)) {
		z_log_links_initiate();
	}

	int backend_index = 0;

	STRUCT_SECTION_FOREACH(log_backend, backend) {
		/* Activate autostart backends */
		if (backend->autostart) {
			uint32_t level = CONFIG_LOG_MAX_LEVEL;

#if defined(CONFIG_LOG_RUNTIME_FILTERING) && defined(CONFIG_LOG_RUNTIME_DEFAULT_LEVEL)
			level = CONFIG_LOG_RUNTIME_DEFAULT_LEVEL;
#endif
			log_backend_init(backend);

			/* If backend has activation function then backend is
			 * not ready until activated.
			 */
			if (log_backend_is_ready(backend) == 0) {
				log_backend_enable(backend, backend->cb->ctx, level);
			} else {
				mask |= BIT(backend_index);
			}
		}

		++backend_index;
	}

	/* If blocking init, wait until all backends are activated. */
	if (blocking) {
		while (mask) {
			mask = activate_foreach_backend(mask);
			if (IS_ENABLED(CONFIG_MULTITHREADING) && can_sleep) {
				k_msleep(10);
			}
		}
	}

	return mask;
}

void log_init(void)
{
	(void)z_log_init(true, true);
}

void log_thread_trigger(void)
{
	if (IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		return;
	}

	k_timer_stop(&log_process_thread_timer);
	k_sem_give(&log_process_thread_sem);
}

static void thread_set(k_tid_t process_tid)
{
	proc_tid = process_tid;

	if (IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		return;
	}

	if (CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD &&
	    process_tid &&
	    buffered_cnt >= CONFIG_LOG_PROCESS_TRIGGER_THRESHOLD) {
		k_sem_give(&log_process_thread_sem);
	}
}

void log_thread_set(k_tid_t process_tid)
{
	if (IS_ENABLED(CONFIG_LOG_PROCESS_THREAD)) {
		__ASSERT_NO_MSG(0);
	} else {
		thread_set(process_tid);
	}
}

int log_set_timestamp_func(log_timestamp_get_t timestamp_getter, uint32_t freq)
{
	if (timestamp_getter == NULL) {
		return -EINVAL;
	}

	timestamp_func = timestamp_getter;
	timestamp_freq = freq;
	if (CONFIG_LOG_PROCESSING_LATENCY_US) {
		proc_latency = ((uint64_t)freq * CONFIG_LOG_PROCESSING_LATENCY_US) / 1000000;
	}

	if (IS_ENABLED(CONFIG_LOG_OUTPUT)) {
		log_output_timestamp_freq_set(freq);
	}

	return 0;
}

static inline int log_curr_cpu(void)
{
#ifdef CONFIG_SMP
	return arch_curr_cpu()->id;
#else
	return 0;
#endif
}

/*
 * Thread running on this CPU: in an interrupt or an exception the one that
 * was interrupted, which runs nowhere else meanwhile. NULL on a single CPU,
 * and before there is a thread, when no other context has to be kept apart.
 */
static inline struct k_thread *log_curr_thread(void)
{
	return IS_ENABLED(CONFIG_SMP) ? _current : NULL;
}

/* True while the thread with a message claimed runs on another CPU */
static bool process_owner_runs_elsewhere(void)
{
	const struct k_thread *owner = atomic_ptr_get(&process_owner);
	unsigned int num_cpus = arch_num_cpus();
	unsigned int this_cpu = log_curr_cpu();

	if (owner == NULL) {
		return false;
	}

	for (unsigned int i = 0; i < num_cpus; i++) {
		/* Polled without the scheduler lock */
		volatile k_tid_t *running = &_kernel.cpus[i].current;

		if ((i != this_cpu) && (*running == owner)) {
			return true;
		}
	}

	return false;
}

/*
 * Makes the calling context the only one to claim messages, until the flush
 * in log_panic() is done. Returns false when another context did that flush
 * meanwhile.
 */
static bool panic_begin(void)
{
	struct k_thread *curr;
	unsigned int key;
	bool flush = true;

	if (!IS_ENABLED(CONFIG_SMP) || IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		return true;
	}

	/* Stay on this CPU; arch_spin_relax() is for use with interrupts locked */
	key = arch_irq_lock();
	curr = log_curr_thread();
	if (curr == NULL) {
		arch_irq_unlock(key);
		return true;
	}

	/* A message that the current thread has claimed stays unfinished */
	(void)atomic_ptr_cas(&process_owner, curr, NULL);

	if (atomic_ptr_cas(&panic_owner, NULL, curr)) {
		/*
		 * No message is claimed on the other CPUs from here on. One
		 * that a thread is processing there is given the time to be
		 * finished. A thread that was switched out with a message
		 * claimed is not waited for, as nothing tells when it runs
		 * again: the caller has to stop the other CPUs to keep it
		 * from resuming during the flush.
		 */
		while (process_owner_runs_elsewhere()) {
			arch_spin_relax();
		}
	} else if (atomic_ptr_get(&panic_owner) != curr) {
		/* Another context is flushing: it prints the messages of this one too */
		while (atomic_ptr_get(&panic_owner) != NULL) {
			arch_spin_relax();
		}
		flush = false;
	} else {
		/*
		 * This context has been here before. The other CPUs may have
		 * been stopped since, one of them in the middle of a message:
		 * the wait is not repeated.
		 */
	}

	arch_irq_unlock(key);

	return flush;
}

void log_panic_prepare(void)
{
	if (panic_mode) {
		return;
	}

	(void)panic_begin();
}

void z_impl_log_panic(void)
{
	if (panic_mode) {
		return;
	}

	/* If panic happened early logger might not be initialized.
	 * Forcing initialization of the logger and auto-starting backends.
	 */
	(void)z_log_init(true, false);

	if (!panic_begin()) {
		return;
	}

	if (IS_ENABLED(CONFIG_LOG_FRONTEND)) {
		log_frontend_panic();
		if (IS_ENABLED(CONFIG_LOG_FRONTEND_ONLY)) {
			goto out;
		}
	}

	STRUCT_SECTION_FOREACH(log_backend, backend) {
		if (log_backend_is_active(backend)) {
			log_backend_panic(backend);
		}
	}

	if (!IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		/* Flush */
		while (log_process() == true) {
		}
	}

out:
	panic_mode = true;
	(void)atomic_ptr_clear(&panic_owner);
}

#ifdef CONFIG_USERSPACE
void z_vrfy_log_panic(void)
{
	z_impl_log_panic();
}
#include <zephyr/syscalls/log_panic_mrsh.c>
#endif

static bool msg_filter_check(struct log_backend const *backend,
			     union log_msg_generic *msg)
{
	if (!z_log_item_is_msg(msg)) {
		return true;
	}

	if (!IS_ENABLED(CONFIG_LOG_RUNTIME_FILTERING)) {
		return true;
	}

	uint32_t backend_level;
	uint8_t level;
	uint8_t domain_id;
	int16_t source_id;

	level = log_msg_get_level(&msg->log);
	domain_id = log_msg_get_domain(&msg->log);
	source_id = log_msg_get_source_id(&msg->log);

	/* Accept all non-logging messages. */
	if (level == LOG_LEVEL_NONE) {
		return true;

	}

	/* Accept all messages if a single backend is used. */
	if (log_backend_count_get() == 1 && !IS_ENABLED(CONFIG_LOG_FRONTEND)) {
		return true;
	}

	if (source_id >= 0) {
		backend_level = log_filter_get(backend, domain_id, source_id, true);

		return (level <= backend_level);
	} else {
		return true;
	}
}

static void msg_process(union log_msg_generic *msg, const struct log_link *link)
{
	uint8_t msg_buf[LOG_COMPRESSED_MSG_TO_STD_MAX_SIZE] __aligned(Z_LOG_MSG_ALIGNMENT);

	if (z_log_item_is_compressed(msg)) {
		/* Convert compressed log message to standard log message. Use buffer
		 * allocated on stack since size is known and small.
		 */
		union log_msg_generic *generic_msg = (union log_msg_generic *)msg_buf;
		uintptr_t rem_str_base = IS_ENABLED(CONFIG_LOG_MULTIDOMAIN) && link != NULL ?
			(uintptr_t)(link->ctrl_blk->log_str_ptr) : 0;

		z_log_msg_compressed_to_generic(&msg->compressed, rem_str_base, &generic_msg->log);
		/* Overwrite pointer to the stack buffer with converted message. */
		msg = generic_msg;
	}

	if (IS_ENABLED(CONFIG_LOG_MULTIDOMAIN) && link != NULL) {
		/* Update domain ID in the message. All incoming messages use local domain ID. */
		msg->log.hdr.desc.domain = link->ctrl_blk->domain_offset;
	}

	STRUCT_SECTION_FOREACH(log_backend, backend) {
		if (log_backend_is_active(backend) &&
		    msg_filter_check(backend, msg)) {
			log_backend_msg_process(backend, msg);
		}
	}
}

void dropped_notify(void)
{
	uint32_t dropped = z_log_dropped_read_and_clear();

	STRUCT_SECTION_FOREACH(log_backend, backend) {
		if (log_backend_is_active(backend)) {
			log_backend_dropped(backend, dropped);
		}
	}
}

void z_log_notify_backend_enabled(void)
{
	atomic_val_t was_attached = atomic_set(&backend_attached, 1);

	/* Wakeup logger thread after attaching first backend. It might be
	 * blocked with log messages pending. Flag is set before giving the
	 * semaphore so that the woken up thread sees the backend as attached
	 * and does not skip processing and go back to sleep.
	 */
	if (IS_ENABLED(CONFIG_LOG_PROCESS_THREAD) && was_attached == 0) {
		k_sem_give(&log_process_thread_sem);
	}
}

union log_msg_generic *z_log_msg_claim(void)
{
#ifdef CONFIG_MPSC_PBUF
	return (union log_msg_generic *)mpsc_pbuf_claim(&log_buffer);
#else
	return NULL;
#endif
}

/* If there are buffers dedicated for each link, claim the oldest message (lowest timestamp). */
union log_msg_generic *z_log_msg_claim_multidomain(k_timeout_t *backoff,
						   const struct log_link **msg_link)
{
	static log_timestamp_t prev_timestamp;
	union log_msg_generic *msg = NULL;
	union log_msg_generic *out_msg = NULL;
	log_timestamp_t t_min = sizeof(log_timestamp_t) > sizeof(uint32_t) ?
				(log_timestamp_t)UINT64_MAX : (log_timestamp_t)UINT32_MAX;
	log_timestamp_t t;

	if (CONFIG_LOG_PROCESSING_LATENCY_US == 0) {
		/* If messages are processing without sorting, start from remote messages.
		 * as they may be holding multidomain resources.
		 */
		STRUCT_SECTION_FOREACH(log_link, link) {
			msg = log_link_get_msg(link);
			if (msg != NULL) {
				*msg_link = link;
				return msg;
			}
		}
		return z_log_msg_claim();
	}

	if (current_local_msg == NULL) {
		current_local_msg = z_log_msg_claim();
	}
	if (current_local_msg != NULL) {
		out_msg = current_local_msg;
		t_min = log_msg_generic_get_timestamp(current_local_msg);
	}

	STRUCT_SECTION_FOREACH(log_link, link) {
		msg = log_link_get_msg(link);
		if (msg != NULL) {
			t = log_msg_generic_get_timestamp(msg);
			if (t < t_min) {
				t_min = t;
				*msg_link = link;
				out_msg = msg;
			}
		}
	}

	if (out_msg == NULL) {
		*backoff = K_NO_WAIT;
		return NULL;
	}

	int32_t diff = t_min - (timestamp_func() - proc_latency);

	if (diff > 0) {
	       /* Entry is too new. Back off for sometime to allow new
		* remote messages to arrive which may have been captured
		* earlier (but on other platform). Calculate for how
		* long processing shall back off.
		*/
		if (timestamp_freq == sys_clock_hw_cycles_per_sec()) {
			*backoff = K_CYC(diff);
		} else {
			*backoff = K_CYC((diff * sys_clock_hw_cycles_per_sec()) /
					timestamp_freq);
		}

		return NULL;
	}

	if (t_min < prev_timestamp) {
		out_msg->log.hdr.desc.valid = 0;
	}

	prev_timestamp = t_min;

	return out_msg;
}

bool z_impl_log_process(void)
{
	if (!IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)) {
		return false;
	}

	k_timeout_t backoff = K_NO_WAIT;
	union log_msg_generic *msg;
	struct k_thread *curr = log_curr_thread();
	const struct log_link *link = NULL;

	if (atomic_get(&backend_attached) == 0) {
		return false;
	}

	if (curr != NULL) {
		atomic_ptr_val_t flusher;

		/*
		 * A context flushing the queue in log_panic() prints alone.
		 * The owner is written before the flusher is read and
		 * log_panic() does the opposite, so one of the two sees the
		 * other.
		 */
		(void)atomic_ptr_set(&process_owner, curr);
		flusher = atomic_ptr_get(&panic_owner);
		if ((flusher != NULL) && (flusher != curr)) {
			(void)atomic_ptr_cas(&process_owner, curr, NULL);
			return false;
		}
	}

	if (IS_ENABLED(CONFIG_LOG_MULTIDOMAIN)) {
		msg = z_log_msg_claim_multidomain(&backoff, &link);
	} else {
		msg = z_log_msg_claim();
	}

	if (msg) {
		msg_process(msg, link);
		z_log_msg_free(msg, link);
		atomic_dec(&buffered_cnt);
	}

	if (curr != NULL) {
		/* Unless another thread has claimed a message since */
		(void)atomic_ptr_cas(&process_owner, curr, NULL);
	}

	if (msg == NULL && CONFIG_LOG_PROCESSING_LATENCY_US > 0 &&
	    !K_TIMEOUT_EQ(backoff, K_NO_WAIT)) {
		/* If backoff is requested, it means that there are pending
		 * messages but they are too new and processing shall back off
		 * to allow arrival of newer messages from remote domains.
		 */
		k_timer_start(&log_process_thread_timer, backoff, K_NO_WAIT);

		return false;
	}

	if (IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)) {
		bool dropped_pend = z_log_dropped_pending();

		if (dropped_pend &&
		   (k_uptime_get() - last_failure_report) > CONFIG_LOG_FAILURE_REPORT_PERIOD) {
			if (dropped_pend) {
				dropped_notify();
			}
		}

		last_failure_report += CONFIG_LOG_FAILURE_REPORT_PERIOD;
	}

	return msg != NULL && z_log_msg_pending();
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_log_process(void)
{
	return z_impl_log_process();
}
#include <zephyr/syscalls/log_process_mrsh.c>
#endif

uint32_t z_impl_log_buffered_cnt(void)
{
	return buffered_cnt;
}

#ifdef CONFIG_USERSPACE
uint32_t z_vrfy_log_buffered_cnt(void)
{
	return z_impl_log_buffered_cnt();
}
#include <zephyr/syscalls/log_buffered_cnt_mrsh.c>
#endif

void z_log_dropped(bool buffered, uint32_t cnt)
{
	if (cnt == 0U) {
		return;
	}

	atomic_add(&dropped_cnt, cnt);
	if (buffered) {
		atomic_sub(&buffered_cnt, cnt);
	}

	if (IS_ENABLED(CONFIG_LOG_PROCESS_THREAD)) {
		k_timer_stop(&log_process_thread_timer);
		k_sem_give(&log_process_thread_sem);
	}
}

uint32_t z_log_dropped_read_and_clear(void)
{
	return atomic_set(&dropped_cnt, 0);
}

bool z_log_dropped_pending(void)
{
	return dropped_cnt > 0;
}

void z_log_msg_init(void)
{
#ifdef CONFIG_MPSC_PBUF
	mpsc_pbuf_init(&log_buffer, &mpsc_config);
#endif
}

static struct log_msg *msg_alloc(struct mpsc_pbuf_buffer *buffer, uint32_t wlen)
{
	if (!IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)) {
		return NULL;
	}

	return (struct log_msg *)mpsc_pbuf_alloc(
		buffer, wlen,
		(CONFIG_LOG_BLOCK_IN_THREAD_TIMEOUT_MS == -1)
			? K_FOREVER
			: K_MSEC(CONFIG_LOG_BLOCK_IN_THREAD_TIMEOUT_MS));
}

void z_log_msg_compressed_commit(struct log_msg_compressed *msg, size_t len)
{
	k_timeout_t timeout = (CONFIG_LOG_BLOCK_IN_THREAD_TIMEOUT_MS == -1)
		? K_FOREVER
		: K_MSEC(CONFIG_LOG_BLOCK_IN_THREAD_TIMEOUT_MS);

#if !IS_ENABLED(ARCH_DOUBLE_WORD_32BIT_ALIGNMENT) && defined(CONFIG_LOG_TIMESTAMP_64BIT)
	/* Timestamp is only 32 bit aligned so we need to copy it as double word
	 * instruction would fail.
	 */
	log_timestamp_t timestamp = z_log_timestamp();

	memcpy(&msg->timestamp, &timestamp, sizeof(msg->timestamp));
#else
	msg->timestamp = z_log_timestamp();
#endif
	if (mpsc_pbuf_write_data(&log_buffer, (const uint32_t *)msg, len, timeout) == 0) {
		z_log_msg_post_finalize(1);
	} else {
		z_log_dropped(false, 1);
	}
}

static inline bool process_lock_required_for_clean_output(int owner_cpu, int curr_cpu)
{
	return owner_cpu != curr_cpu;
}

static bool process_lock_acquire_if_needed(k_spinlock_key_t *key)
{
#ifdef CONFIG_SMP
	int curr_cpu = arch_curr_cpu()->id;
#else
	int curr_cpu = 0;
#endif
	int owner_cpu = atomic_get(&process_lock_owner_cpu);

	if (!IS_ENABLED(CONFIG_LOG_IMMEDIATE_CLEAN_OUTPUT) ||
	    !process_lock_required_for_clean_output(owner_cpu, curr_cpu)) {
		return false;
	}

	*key = k_spin_lock(&process_lock);
	atomic_set(&process_lock_owner_cpu, curr_cpu);

	return true;
}

static void process_lock_release_if_needed(bool lock_acquired, k_spinlock_key_t key)
{
	if (IS_ENABLED(CONFIG_LOG_IMMEDIATE_CLEAN_OUTPUT) && lock_acquired) {
		atomic_set(&process_lock_owner_cpu, LOG_NO_CPU_OWNER);
		k_spin_unlock(&process_lock, key);
	}
}

struct log_msg *z_log_msg_alloc(uint32_t wlen)
{
	return msg_alloc(&log_buffer, wlen);
}

void z_log_msg_commit(struct log_msg *msg)
{
	union log_msg_generic *m = (union log_msg_generic *)msg;
	bool lock_acquired;

	msg->hdr.timestamp = timestamp_func();
	if (IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		k_spinlock_key_t key = {0};

		lock_acquired = process_lock_acquire_if_needed(&key);

		msg->hdr.desc.valid = 1;
		msg_process(m, NULL);

		process_lock_release_if_needed(lock_acquired, key);

		return;
	}

#ifdef CONFIG_MPSC_PBUF
	mpsc_pbuf_commit(&log_buffer, &m->buf);
#endif
	z_log_msg_post_finalize(1);
}

void z_log_msg_free(union log_msg_generic *msg, const struct log_link *link)
{
	if (IS_ENABLED(CONFIG_LOG_MULTIDOMAIN)) {
		if (link != NULL) {
			log_link_put_msg(link, msg);
			return;
		}
		current_local_msg = NULL;
	}

#ifdef CONFIG_MPSC_PBUF
	mpsc_pbuf_free(&log_buffer, &msg->buf);
#endif
}

bool z_log_msg_pending(void)
{
	bool pending;

	pending = COND_CODE_1(CONFIG_MPSC_PBUF, (mpsc_pbuf_is_pending(&log_buffer)), (false));
	if (pending) {
		return true;
	}

	if (IS_ENABLED(CONFIG_LOG_MULTIDOMAIN)) {
		if (current_local_msg != NULL) {
			return true;
		}
		STRUCT_SECTION_FOREACH(log_link, link) {
			if (log_link_get_msg(link) != NULL) {
				return true;
			}
		}
	}

	return false;
}

static void z_log_msg_remote_to_frontend(const struct log_link *link, union log_msg_generic *msg)
{
	uint8_t msg_buf[LOG_COMPRESSED_MSG_TO_STD_MAX_SIZE] __aligned(Z_LOG_MSG_ALIGNMENT);
	union log_msg_generic *generic_msg = (union log_msg_generic *)msg_buf;
	uint8_t *data;

	if (z_log_item_is_compressed(msg)) {
		uintptr_t rem_str_base = (uintptr_t)(link->ctrl_blk->log_str_ptr);

		z_log_msg_compressed_to_generic(&msg->compressed, rem_str_base, &generic_msg->log);
		/* Overwrite pointer to the stack buffer with converted message. */
		msg = generic_msg;
		data = NULL;
	} else {
		size_t data_len = 0;

		data = log_msg_get_data(&msg->log, &data_len);
	}

	msg->log.hdr.desc.domain = link->ctrl_blk->domain_offset;

	log_frontend_msg_with_timestamp(msg->log.hdr.source, msg->log.hdr.desc, msg->log.data,
					data, msg->log.hdr.timestamp);
}

void z_log_msg_remote_notify(const struct log_link *link, size_t new_msgs)
{
	if (!IS_ENABLED(CONFIG_LOG_MULTIDOMAIN)) {
		return;
	}

	if (IS_ENABLED(CONFIG_LOG_FRONTEND) && IS_ENABLED(CONFIG_LOG_FRONTEND_EXT_TS_API) &&
	    IS_ENABLED(CONFIG_LOG_FRONTEND_ONLY)) {
		union log_msg_generic *msg;

		/* Process messages to the frontend. */
		for (size_t i = 0; i < new_msgs; i++) {
			msg = log_link_get_msg(link);
			if (msg != NULL) {
				z_log_msg_remote_to_frontend(link, msg);
				log_link_put_msg(link, msg);
			}
		}

		return;
	}

	/* Notify logging thread that new messages are available. */
	z_log_msg_post_finalize(new_msgs);
}

const char *z_log_get_tag(void)
{
	return CONFIG_LOG_TAG_MAX_LEN > 0 ? tag : NULL;
}

int log_set_tag(const char *str)
{
#if CONFIG_LOG_TAG_MAX_LEN > 0
	if (str == NULL) {
		return -EINVAL;
	}

	size_t len = strlen(str);
	size_t cpy_len = MIN(len, CONFIG_LOG_TAG_MAX_LEN);

	memcpy(tag, str, cpy_len);
	tag[cpy_len] = '\0';

	if (cpy_len < len) {
		tag[cpy_len - 1] = '~';
		return -ENOMEM;
	}

	return 0;
#else
	return -ENOTSUP;
#endif
}

int log_mem_get_usage(uint32_t *buf_size, uint32_t *usage)
{
	__ASSERT_NO_MSG(buf_size != NULL);
	__ASSERT_NO_MSG(usage != NULL);

	if (!IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)) {
		return -EINVAL;
	}

	mpsc_pbuf_get_utilization(&log_buffer, buf_size, usage);

	return 0;
}

int log_mem_get_max_usage(uint32_t *max)
{
	__ASSERT_NO_MSG(max != NULL);

	if (!IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)) {
		return -EINVAL;
	}

	return mpsc_pbuf_get_max_utilization(&log_buffer, max);
}

static void log_backend_notify_all(enum log_backend_evt event,
				   union log_backend_evt_arg *arg)
{
	STRUCT_SECTION_FOREACH(log_backend, backend) {
		log_backend_notify(backend, event, arg);
	}
}

static void log_process_thread_timer_expiry_fn(struct k_timer *timer)
{
	k_sem_give(&log_process_thread_sem);
}

static void log_process_thread_func(void *dummy1, void *dummy2, void *dummy3)
{
	__ASSERT_NO_MSG(log_backend_count_get() > 0);
	uint32_t links_active_mask = 0xFFFFFFFFU;
	uint32_t activate_mask = z_log_init(false, false);
	k_timeout_t timeout;

	if (IS_ENABLED(CONFIG_LOG_MULTIDOMAIN) || (activate_mask != 0)) {
		/* When multidomain is enabled, start in periodic polling
		 * mode to check for link readiness.
		 * If some backends are not activated yet, set periodical thread wake up
		 * to poll backends for readiness. Period is set arbitrarily.
		 */
		timeout = K_MSEC(50);
	} else {
		/* If all backends are ready, periodic wake up is not needed. */
		timeout = K_FOREVER;
	}
	bool processing = false;
	thread_set(k_current_get());

	/* Logging thread is periodically waken up until all backends that
	 * should be autostarted are ready.
	 */
	while (true) {
		if (activate_mask) {
			activate_mask = activate_foreach_backend(activate_mask);
			if (!activate_mask && !IS_ENABLED(CONFIG_LOG_MULTIDOMAIN)) {
				/* Periodic wake up no longer needed since all
				 * backends are ready.
				 */
				timeout = K_FOREVER;
			}
		}

		/* Keep trying to activate links until all links are active. */
		if (IS_ENABLED(CONFIG_LOG_MULTIDOMAIN) && links_active_mask) {
			links_active_mask =
				z_log_links_activate(links_active_mask);
			if (!links_active_mask && !activate_mask) {
				/* Periodic wake up no longer needed since all
				 * backends and links are ready.
				 */
				timeout = K_FOREVER;
			}
		}


		if (!processing && z_log_msg_pending()) {
			processing = true;
			log_backend_notify_all(LOG_BACKEND_EVT_PROCESS_THREAD_START, NULL);
		}

		if (log_process() == false) {
			if (processing) {
				processing = false;
				log_backend_notify_all(LOG_BACKEND_EVT_PROCESS_THREAD_DONE, NULL);
			}
			(void)k_sem_take(&log_process_thread_sem, timeout);
		}
	}
}

K_KERNEL_STACK_DEFINE(logging_stack, CONFIG_LOG_PROCESS_THREAD_STACK_SIZE);
struct k_thread logging_thread;

static int enable_logger(void)
{
	if (IS_ENABLED(CONFIG_LOG_PROCESS_THREAD)) {
		k_timer_init(&log_process_thread_timer,
				log_process_thread_timer_expiry_fn, NULL);
		/* start logging thread */
		k_thread_create(&logging_thread, logging_stack,
				K_KERNEL_STACK_SIZEOF(logging_stack),
				log_process_thread_func, NULL, NULL, NULL,
				LOG_PROCESS_THREAD_PRIORITY, 0,
				COND_CODE_1(CONFIG_LOG_PROCESS_THREAD,
					K_MSEC(CONFIG_LOG_PROCESS_THREAD_STARTUP_DELAY_MS),
					K_NO_WAIT));
		k_thread_name_set(&logging_thread, "logging");
	} else {
		(void)z_log_init(false, false);
	}

	return 0;
}

#ifdef CONFIG_LOG_MODE_DEFERRED
void log_flush(void)
{
	if (IS_ENABLED(CONFIG_LOG_PROCESS_THREAD)) {
		while (atomic_get(&buffered_cnt)) {
			log_thread_trigger();
			k_sleep(K_USEC(CONFIG_LOG_FLUSH_SLEEP_US));
		}
	} else {
		while (LOG_PROCESS()) {
		}
	}
}
#endif

SYS_INIT(enable_logger, POST_KERNEL, CONFIG_LOG_CORE_INIT_PRIORITY);
