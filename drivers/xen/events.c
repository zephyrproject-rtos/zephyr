/*
 * Copyright (c) 2021-2025 EPAM Systems
 * Copyright (c) 2022 Arm Limited (or its affiliates). All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT xen_xen

#include <xen/public/xen.h>
#include <xen/public/event_channel.h>
#include <xen/public/vcpu.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/hypercall.h>
#include <zephyr/xen/generic.h>
#include <zephyr/xen/events.h>
#include <zephyr/sys/barrier.h>

#include <errno.h>
#include <string.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/smp.h>
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>

LOG_MODULE_REGISTER(xen_events);

extern shared_info_t *HYPERVISOR_shared_info;

/* Zephyr-owned callback state for one Xen event-channel port. */
struct event_channel_handle {
	/*
	 * Protects callback/private-data replacement and the sticky missed-event
	 * flag.
	 */
	struct k_spinlock lock;
	evtchn_cb_t cb;
	void *priv;
	bool missed;
};
typedef struct event_channel_handle evtchn_handle_t;

/* Per-port Zephyr dispatch state. */
static evtchn_handle_t event_channels[EVTCHN_2L_NR_CHANNELS];

/* Current "callback port plus one" for each CPU; zero means no active callback. */
static uint32_t active_callback_port[CONFIG_MP_MAX_NUM_CPUS];

#define EVTCHN_WORD_BITS (8 * sizeof(xen_ulong_t))
#define EVTCHN_WORDS (EVTCHN_2L_NR_CHANNELS / EVTCHN_WORD_BITS)

/*
 * Driver-side port ownership cache.
 *
 * Xen's evtchn_pending_sel is per-vCPU, but it selects a word in the
 * domain-wide evtchn_pending bitmap. If ports for different vCPUs share that
 * word, an ISR running on one CPU must not drain the other CPU's ports just
 * because their pending bits live in the same word.
 *
 * Updates use atomic read/modify/write helpers so the ISR can read this cache
 * without taking any callback-state lock.
 *
 * Per-vCPU selector/upcall fields live in vcpu_info_t. Those fields are
 * consumed using the ordering and atomic read-clear rules defined by the Xen
 * shared-memory ABI.
 */
static xen_ulong_t event_channel_cpu_mask[CONFIG_MP_MAX_NUM_CPUS][EVTCHN_WORDS];

static void empty_callback(void *data)
{
	ARG_UNUSED(data);
}

/*
 * Xen can update shared evtchn_pending[] and evtchn_mask[] words concurrently,
 * so reads and writes use atomic helpers instead of sys_bitfield_* load/store
 * helpers.
 */
static xen_ulong_t shared_event_bit(evtchn_port_t port)
{
	return ((xen_ulong_t)1) << (port % EVTCHN_WORD_BITS);
}

static xen_ulong_t shared_event_word(const xen_ulong_t *bitmap, uint32_t word)
{
	return __atomic_load_n(&bitmap[word], __ATOMIC_SEQ_CST);
}

static bool read_and_set_shared_event_bit(xen_ulong_t *bitmap, evtchn_port_t port)
{
	uint32_t word = port / EVTCHN_WORD_BITS;
	xen_ulong_t bit = shared_event_bit(port);

	return (__atomic_fetch_or(&bitmap[word], bit, __ATOMIC_SEQ_CST) & bit) != 0;
}

static void set_shared_event_bit(xen_ulong_t *bitmap, evtchn_port_t port)
{
	uint32_t word = port / EVTCHN_WORD_BITS;
	xen_ulong_t bit = shared_event_bit(port);

	(void)__atomic_fetch_or(&bitmap[word], bit, __ATOMIC_SEQ_CST);
}

static void clear_shared_event_bit(xen_ulong_t *bitmap, evtchn_port_t port)
{
	uint32_t word = port / EVTCHN_WORD_BITS;
	xen_ulong_t bit = shared_event_bit(port);

	(void)__atomic_fetch_and(&bitmap[word], ~bit, __ATOMIC_SEQ_CST);
}

static bool read_and_clear_shared_event_bit(xen_ulong_t *bitmap, evtchn_port_t port)
{
	uint32_t word = port / EVTCHN_WORD_BITS;
	xen_ulong_t bit = shared_event_bit(port);

	return (__atomic_fetch_and(&bitmap[word], ~bit, __ATOMIC_SEQ_CST) & bit) != 0;
}

static void set_event_channel_cpu(evtchn_port_t port, uint32_t vcpu)
{
	uint32_t old_vcpu;
	uint32_t word = port / EVTCHN_WORD_BITS;
	xen_ulong_t bit_mask = shared_event_bit(port);

	(void)__atomic_fetch_or(&event_channel_cpu_mask[vcpu][word], bit_mask, __ATOMIC_SEQ_CST);

	for (old_vcpu = 0; old_vcpu < CONFIG_MP_MAX_NUM_CPUS; old_vcpu++) {
		if (old_vcpu == vcpu) {
			continue;
		}

		(void)__atomic_fetch_and(&event_channel_cpu_mask[old_vcpu][word],
					 ~bit_mask, __ATOMIC_SEQ_CST);
	}
}

static void reset_event_channel_state(evtchn_port_t port)
{
	event_channels[port].cb = empty_callback;
	event_channels[port].priv = NULL;
	event_channels[port].missed = false;
}

static void reset_unused_event_channel_state(evtchn_port_t port)
{
	reset_event_channel_state(port);
	set_event_channel_cpu(port, 0);
}

int alloc_unbound_event_channel(domid_t remote_dom)
{
	int rc;
	struct evtchn_alloc_unbound alloc = {
		.dom = DOMID_SELF,
		.remote_dom = remote_dom,
	};

	rc = HYPERVISOR_event_channel_op(EVTCHNOP_alloc_unbound, &alloc);
	if (rc == 0) {
		rc = alloc.port;
	}

	return rc;
}

#ifdef CONFIG_XEN_DOM0
int alloc_unbound_event_channel_dom0(domid_t dom, domid_t remote_dom)
{
	int rc;
	struct evtchn_alloc_unbound alloc = {
		.dom = dom,
		.remote_dom = remote_dom,
	};

	rc = HYPERVISOR_event_channel_op(EVTCHNOP_alloc_unbound, &alloc);
	if (rc == 0) {
		rc = alloc.port;
	}

	return rc;
}
#endif /* CONFIG_XEN_DOM0 */

int bind_interdomain_event_channel(domid_t remote_dom, evtchn_port_t remote_port,
		evtchn_cb_t cb, void *data)
{
	int rc;
	int close_rc;
	struct evtchn_bind_interdomain bind = {
		.remote_dom = remote_dom,
		.remote_port = remote_port,
	};

	rc = HYPERVISOR_event_channel_op(EVTCHNOP_bind_interdomain, &bind);
	if (rc < 0) {
		return rc;
	}

	rc = bind_event_channel(bind.local_port, cb, data);
	if (rc < 0) {
		close_rc = evtchn_close(bind.local_port);
		if (close_rc != 0) {
			LOG_ERR("%s: close evtchn #%u after bind failure failed: %d",
				__func__, bind.local_port, close_rc);
		}

		return rc;
	}

	rc = unmask_event_channel(bind.local_port);
	if (rc < 0) {
		close_rc = evtchn_close(bind.local_port);
		if (close_rc != 0) {
			LOG_ERR("%s: close evtchn #%u after unmask failure failed: %d",
				__func__, bind.local_port, close_rc);
		}

		return rc;
	}

	return bind.local_port;
}

int evtchn_status(evtchn_status_t *status)
{
	return HYPERVISOR_event_channel_op(EVTCHNOP_status, status);
}

static int get_event_channel_cpu(evtchn_port_t port, uint32_t *vcpu)
{
	struct evtchn_status status = {
		.dom = DOMID_SELF,
		.port = port,
	};
	int rc;

	rc = evtchn_status(&status);
	if (rc != 0) {
		return rc;
	}

	if (status.vcpu >= CONFIG_MP_MAX_NUM_CPUS) {
		return -EINVAL;
	}

	*vcpu = status.vcpu;

	return 0;
}

/* The caller holds event_channels[port].lock. */
static int evtchn_close_locked(evtchn_port_t port)
{
	shared_info_t *s = HYPERVISOR_shared_info;
	struct evtchn_close close = {
		.port = port,
	};
	struct evtchn_unmask unmask = {
		.port = port,
	};
	evtchn_cb_t cb;
	void *priv;
	uint32_t vcpu;
	bool missed;
	bool was_masked;
	bool was_pending;
	int restore_rc;
	int rc;

	cb = event_channels[port].cb;
	priv = event_channels[port].priv;
	missed = event_channels[port].missed;

	/*
	 * Quiesce all Zephyr-owned state before Xen can make this port number
	 * available to another CPU. No old-port cleanup may happen after a
	 * successful EVTCHNOP_close because it could then modify a newly allocated
	 * channel that happens to reuse the same number.
	 */
	was_masked = read_and_set_shared_event_bit(s->evtchn_mask, port);
	was_pending = read_and_clear_shared_event_bit(s->evtchn_pending, port);
	reset_unused_event_channel_state(port);

	rc = HYPERVISOR_event_channel_op(EVTCHNOP_close, &close);
	if (rc != 0) {
		event_channels[port].cb = cb;
		event_channels[port].priv = priv;
		event_channels[port].missed = missed;

		restore_rc = get_event_channel_cpu(port, &vcpu);
		if (restore_rc == 0) {
			set_event_channel_cpu(port, vcpu);
		} else {
			LOG_ERR("%s: restore evtchn #%u CPU failed: %d",
				__func__, port, restore_rc);
		}

		if (was_pending) {
			set_shared_event_bit(s->evtchn_pending, port);
		}

		if (!was_masked) {
			restore_rc = HYPERVISOR_event_channel_op(EVTCHNOP_unmask, &unmask);
			if (restore_rc != 0) {
				LOG_ERR("%s: restore evtchn #%u unmask failed: %d",
					__func__, port, restore_rc);
			}
		}
	}

	return rc;
}

int evtchn_close(evtchn_port_t port)
{
	unsigned int irq_key;
	uint32_t active_port;
	uint32_t cpu;
	k_spinlock_key_t key;
	int rc;

	if (port >= EVTCHN_2L_NR_CHANNELS) {
		return -EINVAL;
	}

	/* Keep the CPU ID stable until the callback-owner bypass is complete. */
	irq_key = arch_irq_lock();
	cpu = arch_curr_cpu()->id;
	active_port = __atomic_load_n(&active_callback_port[cpu], __ATOMIC_RELAXED);

	/* A callback already owns this port's lock through process_event(). */
	if (active_port == port + 1U) {
		rc = evtchn_close_locked(port);
		arch_irq_unlock(irq_key);
		return rc;
	}

	/*
	 * A callback holds its own port lock until it returns. Taking another
	 * port lock here would allow callbacks on two CPUs to wait on each other.
	 */
	if (active_port != 0U) {
		arch_irq_unlock(irq_key);
		return -EDEADLK;
	}
	arch_irq_unlock(irq_key);

	key = k_spin_lock(&event_channels[port].lock);
	rc = evtchn_close_locked(port);
	k_spin_unlock(&event_channels[port].lock, key);

	return rc;
}

int evtchn_set_priority(evtchn_port_t port, uint32_t priority)
{
	struct evtchn_set_priority set = {
		.port = port,
		.priority = priority,
	};

	return HYPERVISOR_event_channel_op(EVTCHNOP_set_priority, &set);
}

int notify_evtchn(evtchn_port_t port)
{
	struct evtchn_send send;

	__ASSERT(port < EVTCHN_2L_NR_CHANNELS,
		"%s: trying to send notify for invalid evtchn #%u\n",
		__func__, port);

	send.port = port;

	return HYPERVISOR_event_channel_op(EVTCHNOP_send, &send);
}

int set_event_channel_affinity(evtchn_port_t port, uint32_t vcpu)
{
	shared_info_t *s = HYPERVISOR_shared_info;
	struct evtchn_bind_vcpu bind = {
		.port = port,
		.vcpu = vcpu,
	};
	struct evtchn_unmask unmask = {
		.port = port,
	};
	k_spinlock_key_t key;
	bool was_masked;
	int rc;
	int unmask_rc = 0;

	if (port >= EVTCHN_2L_NR_CHANNELS) {
		return -EINVAL;
	}

	if (vcpu >= CONFIG_MP_MAX_NUM_CPUS) {
		return -EINVAL;
	}

	/*
	 * Keep the port masked while Xen and the driver's dispatch cache move
	 * to the new vCPU. Otherwise Xen can set the new vCPU's pending
	 * selector before event_channel_cpu_mask[] lets that CPU drain the
	 * port, leaving the event pending without a matching selector kick.
	 */
	key = k_spin_lock(&event_channels[port].lock);
	was_masked = read_and_set_shared_event_bit(s->evtchn_mask, port);
	rc = HYPERVISOR_event_channel_op(EVTCHNOP_bind_vcpu, &bind);
	if (rc == 0) {
		set_event_channel_cpu(port, vcpu);
	}

	if (!was_masked) {
		unmask_rc = HYPERVISOR_event_channel_op(EVTCHNOP_unmask, &unmask);
		if (unmask_rc != 0) {
			LOG_ERR("%s: restore evtchn #%u unmask failed: %d",
				__func__, port, unmask_rc);
		}
	}
	k_spin_unlock(&event_channels[port].lock, key);

	return rc ? rc : unmask_rc;
}

int bind_event_channel(evtchn_port_t port, evtchn_cb_t cb, void *data)
{
	k_spinlock_key_t key;
	uint32_t vcpu;
	int rc;

	__ASSERT(port < EVTCHN_2L_NR_CHANNELS,
		"%s: trying to bind invalid evtchn #%u\n",
		__func__, port);
	__ASSERT(cb != NULL, "%s: NULL callback for evtchn #%u\n",
		__func__, port);

	key = k_spin_lock(&event_channels[port].lock);
	rc = get_event_channel_cpu(port, &vcpu);
	if (rc != 0) {
		k_spin_unlock(&event_channels[port].lock, key);
		return rc;
	}

	set_event_channel_cpu(port, vcpu);
	event_channels[port].priv = data;
	event_channels[port].cb = cb;
	k_spin_unlock(&event_channels[port].lock, key);

	return 0;
}

int unbind_event_channel(evtchn_port_t port)
{
	k_spinlock_key_t key;

	__ASSERT(port < EVTCHN_2L_NR_CHANNELS,
		"%s: trying to unbind invalid evtchn #%u\n",
		__func__, port);

	key = k_spin_lock(&event_channels[port].lock);
	reset_event_channel_state(port);
	k_spin_unlock(&event_channels[port].lock, key);

	return 0;
}

int get_missed_events(evtchn_port_t port)
{
	k_spinlock_key_t key;
	bool missed;

	__ASSERT(port < EVTCHN_2L_NR_CHANNELS,
		"%s: trying to get missed event from invalid port #%u\n",
		__func__, port);

	key = k_spin_lock(&event_channels[port].lock);
	missed = event_channels[port].missed;
	event_channels[port].missed = false;
	k_spin_unlock(&event_channels[port].lock, key);

	if (missed) {
		return 1;
	}

	return 0;
}

int mask_event_channel(evtchn_port_t port)
{
	shared_info_t *s = HYPERVISOR_shared_info;

	__ASSERT(port < EVTCHN_2L_NR_CHANNELS,
		"%s: trying to mask invalid evtchn #%u\n",
		__func__, port);

	set_shared_event_bit(s->evtchn_mask, port);

	return 0;
}

int unmask_event_channel(evtchn_port_t port)
{
	struct evtchn_unmask unmask = {
		.port = port,
	};

	__ASSERT(port < EVTCHN_2L_NR_CHANNELS,
		"%s: trying to unmask invalid evtchn #%u\n",
		__func__, port);

	return HYPERVISOR_event_channel_op(EVTCHNOP_unmask, &unmask);
}

void clear_event_channel(evtchn_port_t port)
{
	shared_info_t *s = HYPERVISOR_shared_info;

	__ASSERT(port < EVTCHN_2L_NR_CHANNELS,
		"%s: trying to clear invalid evtchn #%u\n",
		__func__, port);

	clear_shared_event_bit(s->evtchn_pending, port);
}

/*
 * Called while the ISR is draining the current CPU's evtchn_pending_sel.
 * pos selects one word in the domain-wide pending bitmap. The returned word has
 * one bit set for each unmasked port in that word that still needs dispatch.
 */
static inline xen_ulong_t get_pending_events(uint32_t pos)
{
	shared_info_t *s = HYPERVISOR_shared_info;
	uint32_t cpu = arch_curr_cpu()->id;
	xen_ulong_t pending = shared_event_word(s->evtchn_pending, pos);
	xen_ulong_t mask = shared_event_word(s->evtchn_mask, pos);
	xen_ulong_t cpu_mask = shared_event_word(event_channel_cpu_mask[cpu], pos);

	return pending & ~mask & cpu_mask;
}

/*
 * Dispatch one pending port. If the port has no bound callback, record the
 * missed event so the driver can query it later via get_missed_events().
 */
static void process_event(evtchn_port_t port)
{
	shared_info_t *s = HYPERVISOR_shared_info;
	uint32_t cpu = arch_curr_cpu()->id;
	uint32_t word = port / EVTCHN_WORD_BITS;
	xen_ulong_t bit = shared_event_bit(port);
	k_spinlock_key_t key;

	/*
	 * get_pending_events() is only a snapshot. Affinity may have changed
	 * before this CPU claims the port, so recheck ownership and consume the
	 * pending bit under the same lock used by affinity updates.
	 */
	key = k_spin_lock(&event_channels[port].lock);
	if ((shared_event_word(event_channel_cpu_mask[cpu], word) & bit) == 0) {
		k_spin_unlock(&event_channels[port].lock, key);
		return;
	}

	if (!read_and_clear_shared_event_bit(s->evtchn_pending, port)) {
		k_spin_unlock(&event_channels[port].lock, key);
		return;
	}

	if (event_channels[port].cb == empty_callback) {
		event_channels[port].missed = true;
	} else {
		/*
		 * Keep event_channels[port].lock held while invoking the handler, so
		 * callback-state and affinity updates cannot race with an in-flight
		 * callback. Event-channel callbacks run in IRQ context and must not
		 * call APIs that take this lock for the same port, except evtchn_close(),
		 * which detects this path and reuses the lock already held here.
		 */
		__atomic_store_n(&active_callback_port[cpu], port + 1U, __ATOMIC_RELAXED);
		event_channels[port].cb(event_channels[port].priv);
		__atomic_store_n(&active_callback_port[cpu], 0U, __ATOMIC_RELAXED);
	}

	k_spin_unlock(&event_channels[port].lock, key);
}

#if defined(CONFIG_SMP) && (CONFIG_MP_MAX_NUM_CPUS > 1)
/* Each secondary CPU updates only its own registration flag. */
static bool secondary_vcpu_info_registered[CONFIG_MP_MAX_NUM_CPUS - 1];

/*
 * Secondary per-vCPU shared state storage.
 *
 * On arm64 the shared_info page only holds a single vcpu_info slot (see
 * XEN_LEGACY_MAX_VCPUS == 1 in arch-arm.h), which Xen assigns to the boot CPU.
 * Every secondary CPU must register its own vcpu_info via VCPUOP_register_vcpu_info,
 * otherwise Xen has nowhere to deliver that vCPU's event-channel upcall state and
 * events bound to it are never seen by the guest. The backing storage lives in a
 * page-aligned array so no vcpu_info struct straddles a page boundary.
 */
static vcpu_info_t secondary_vcpu_info[CONFIG_MP_MAX_NUM_CPUS - 1]
	__aligned(XEN_PAGE_SIZE);

/*
 * The driver currently uses Zephyr logical CPU IDs as Xen vCPU IDs. Reject
 * reordered or sparse MPIDR layouts until the driver has an explicit mapping
 * between those two ID spaces.
 */
static bool xen_vcpu_layout_supported(unsigned int cpu, uint64_t mpidr)
{
	/* Xen encodes 16 vCPUs per cluster in AFF0 and the cluster index in AFF1. */
	uint64_t expected = ((uint64_t)(cpu / 16U) << MPIDR_AFF1_SHIFT) | (cpu % 16U);

	return MPIDR_TO_CORE(mpidr) == expected;
}
#endif

/*
 * Select the Xen vcpu_info for the CPU currently running the ISR.
 *
 * CPU0 uses the legacy vcpu_info embedded in shared_info. Secondary CPUs use
 * the page-aligned storage registered with Xen during per-CPU bring-up.
 */
static inline vcpu_info_t *this_cpu_vcpu_info(void)
{
#if defined(CONFIG_SMP) && (CONFIG_MP_MAX_NUM_CPUS > 1)
	unsigned int cpu = arch_curr_cpu()->id;

	__ASSERT(cpu < CONFIG_MP_MAX_NUM_CPUS,
		 "%s: unexpected CPU id %u\n", __func__, cpu);

	if (cpu != 0) {
		return &secondary_vcpu_info[cpu - 1];
	}
#endif
	return &HYPERVISOR_shared_info->vcpu_info[0];
}

/*
 * Xen event-channel interrupt handler.
 *
 * The interrupt only says that this vCPU has event-channel work. The ISR first
 * drains this CPU's selector, then scans the selected domain-wide pending words
 * to recover concrete port numbers.
 */
static void events_isr(void *data)
{
	ARG_UNUSED(data);

	/* Needed for 2-level unwrapping */
	xen_ulong_t pos_selector;   /* bits are positions in pending array */
	xen_ulong_t events_pending; /* bits - events in pos_selector element */
	uint32_t pos_index, event_index; /* bit indexes */

	evtchn_port_t port; /* absolute event index */

	/* Use the vcpu_info of the CPU this ISR is running on (SMP-safe). */
	vcpu_info_t *vcpu = this_cpu_vcpu_info();

	__ASSERT_NO_MSG(vcpu != NULL);

	/*
	 * Need to set it to 0 /before/ checking for pending work, thus
	 * avoiding a set-and-check race (check struct vcpu_info_t)
	 */
	vcpu->evtchn_upcall_pending = 0;

	barrier_dmem_fence_full();

	/* Can not use system atomic_t/atomic_set() due to 32-bit casting */
	pos_selector = __atomic_exchange_n(&vcpu->evtchn_pending_sel,
					0, __ATOMIC_SEQ_CST);

	while (pos_selector) {
		/* Find first position, clear it in selector and process */
		pos_index = __builtin_ffsl(pos_selector) - 1;
		pos_selector &= ~(((xen_ulong_t) 1) << pos_index);

		/* Find all active evtchn on selected position */
		while ((events_pending = get_pending_events(pos_index)) != 0) {
			event_index =  __builtin_ffsl(events_pending) - 1;
			events_pending &= (((xen_ulong_t) 1) << event_index);

			port = (pos_index * EVTCHN_WORD_BITS) + event_index;
			process_event(port);
		}
	}
}

int xen_events_init(void)
{
	int i;

	if (!HYPERVISOR_shared_info) {
		/* shared info was not mapped */
		LOG_ERR("%s: shared_info - NULL, can't setup events\n", __func__);
		return -EINVAL;
	}

	/* bind all ports with default callback */
	for (i = 0; i < EVTCHN_2L_NR_CHANNELS; i++) {
		reset_unused_event_channel_state(i);
	}

	IRQ_CONNECT(DT_INST_IRQ_BY_IDX(0, 0, irq),
		DT_INST_IRQ_BY_IDX(0, 0, priority), events_isr,
		NULL, DT_INST_IRQ_BY_IDX(0, 0, flags));

	irq_enable(DT_INST_IRQ_BY_IDX(0, 0, irq));

	LOG_INF("%s: events inited\n", __func__);
	return 0;
}

#if defined(CONFIG_SMP) && (CONFIG_MP_MAX_NUM_CPUS > 1)
/*
 * Secondary CPU bring-up of the Xen event-channel path.
 *
 * The boot CPU gets its vcpu_info from the legacy shared_info slot after
 * shared_info is mapped. Every secondary CPU needs its own registered vcpu_info
 * storage because arm64 shared_info does not contain slots for CPU1+.
 *
 * xen_events_init() also configures and enables the event-channel PPI while
 * running on the boot CPU. Because PPI configuration is per CPU, each
 * secondary CPU must apply the same devicetree configuration and enable the
 * interrupt locally.
 */
static void xen_evtchn_secondary_cpu_init(void)
{
	if (HYPERVISOR_shared_info == NULL) {
		LOG_ERR("%s: shared_info is not mapped", __func__);
		k_panic();
	}

	unsigned int cpu = arch_curr_cpu()->id;
	uint64_t mpidr = GET_MPIDR();
	vcpu_info_t *vi;
	struct vcpu_register_vcpu_info reg;
	int rc;

	__ASSERT(cpu != 0, "%s: unexpected secondary CPU id 0\n", __func__);

	if (!xen_vcpu_layout_supported(cpu, mpidr)) {
		LOG_ERR("%s: unsupported CPU layout: Zephyr CPU %u has MPIDR %#llx",
			__func__, cpu, (unsigned long long)MPIDR_TO_CORE(mpidr));
		k_panic();
	}

	if (!secondary_vcpu_info_registered[cpu - 1]) {
		vi = this_cpu_vcpu_info();
		__ASSERT(vi != NULL, "%s: unexpected secondary CPU id %u\n",
			 __func__, cpu);

		memset(vi, 0, sizeof(*vi));

		reg.mfn = xen_virt_to_gfn(vi);
		reg.offset = (uint32_t)((uintptr_t)vi & (XEN_PAGE_SIZE - 1));
		reg.rsvd = 0;

		rc = HYPERVISOR_vcpu_op(VCPUOP_register_vcpu_info, cpu, &reg);
		if (rc != 0) {
			LOG_ERR("%s: register vcpu_info for CPU %u failed: %d\n",
				__func__, cpu, rc);
			k_panic();
		}

		secondary_vcpu_info_registered[cpu - 1] = true;
	}

	z_arm64_irq_priority_set(DT_INST_IRQ_BY_IDX(0, 0, irq),
				 DT_INST_IRQ_BY_IDX(0, 0, priority),
				 DT_INST_IRQ_BY_IDX(0, 0, flags));
	irq_enable(DT_INST_IRQ_BY_IDX(0, 0, irq));
}
K_SMP_CPU_INIT(xen_evtchn_secondary_cpu_init);
#endif
