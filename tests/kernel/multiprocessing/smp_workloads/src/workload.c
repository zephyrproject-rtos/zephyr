/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "workload.h"

#define CPUS        CONFIG_MP_MAX_NUM_CPUS
#define MAX_WORKERS (2U * CPUS)
#define STACK_SIZE  (2048U + CONFIG_TEST_EXTRA_STACK_SIZE)
#define STRIDE      (64U / sizeof(uint32_t))
#define LIMIT       K_SECONDS(5)

static K_KERNEL_STACK_ARRAY_DEFINE(stacks, MAX_WORKERS + 1U, STACK_SIZE);
static struct k_thread threads[MAX_WORKERS + 1U];
static struct k_sem start[MAX_WORKERS];
static struct k_sem done;
static atomic_t arrivals;
static atomic_t last_yielder;
static atomic_t responders;
static atomic_t failed;
static uint32_t data[CPUS][KB(256) / sizeof(uint32_t)] __aligned(64);

struct workload_run {
	enum workload kind;
	uint32_t rounds;
	uint32_t count;
	uint32_t words;
	uint32_t *cycles;
	int rc;
};

static uint32_t cpu_id(void)
{
	unsigned int key = arch_irq_lock();
	uint32_t cpu = arch_curr_cpu()->id;

	arch_irq_unlock(key);
	return cpu;
}

static void acknowledge(struct k_ipi_work *work)
{
	atomic_set_bit(&responders, arch_curr_cpu()->id);
}

static int multicast(uint32_t rounds, uint32_t *cycles)
{
	static struct k_ipi_work work;

	k_ipi_work_init(&work);
	for (uint32_t r = 0U; r < rounds; r++) {
		uint32_t begin = k_cycle_get_32();
		unsigned int key = arch_irq_lock();
		uint32_t peers = BIT_MASK(CPUS) & ~BIT(arch_curr_cpu()->id);
		int rc;

		atomic_clear(&responders);
		rc = k_ipi_work_add(&work, peers, acknowledge);
		if (rc == 0) {
			k_ipi_work_signal();
		}
		arch_irq_unlock(key);
		if (rc == 0) {
			rc = k_ipi_work_wait(&work, LIMIT);
		}
		cycles[r] = k_cycle_get_32() - begin;
		if (rc != 0) {
			return rc;
		}
		if (atomic_get(&responders) != peers) {
			return -EIO;
		}
	}
	return 0;
}

static bool compute(uint32_t seed, uint32_t blocks)
{
	uint32_t value = seed;
	uint32_t expected = seed;

	for (uint32_t i = 0U; i < blocks; i++) {
		for (uint32_t j = 0U; j < 4096U; j++) {
			value = 1664525U * value + 1013904223U;
		}
		/* The same affine recurrence composed 4096 times, modulo 2^32. */
		expected = 0x7cfc4001U * expected + 0x088a5000U;
	}
	return value == expected;
}

static bool yield_pair(uint32_t id, uint32_t *cycles)
{
	bool first = atomic_get(&last_yielder) == -1;
	uint32_t begin = k_cycle_get_32();

	/* Equal-priority peers on one CPU must alternate while both are ready.
	 * The first worker resumes after 64 pairs, before either thread blocks.
	 */
	for (uint32_t i = 0U; i < 64U; i++) {
		if (atomic_set(&last_yielder, id) == id) {
			return false;
		}
		k_yield();
	}
	if (first) {
		*cycles = k_cycle_get_32() - begin;
	}
	return true;
}

static bool execute(const struct workload_run *run, uint32_t id, uint32_t round)
{
	uint32_t cpu = cpu_id();

	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY) &&
	    run->kind >= RENDEZVOUS && run->kind <= ASYMMETRIC && cpu != (id % CPUS)) {
		return false;
	}

	switch (run->kind) {
	case HANDOFF_LOCAL:
		return cpu == 0U;
	case HANDOFF_REMOTE:
		return cpu == CPUS - 1U;
	case ROTATE_AFFINITY:
		return cpu == round % CPUS;
	case YIELD_PAIR:
		return cpu == 0U && yield_pair(id, &run->cycles[round]);
	case RENDEZVOUS:
		/* No cooperative participant can leave until every CPU is occupied. */
		if ((atomic_or(&arrivals, BIT(cpu)) & BIT(cpu)) != 0) {
			return false;
		}
		return WAIT_FOR(atomic_get(&arrivals) == BIT_MASK(CPUS), 2000000, arch_nop());
	case COMPUTE:
		return compute(round + id, 8U);
	case ASYMMETRIC:
		return compute(round + id, id == 0U ? 8U : 1U);
	case PRIVATE_4K:
	case PRIVATE_32K:
	case PRIVATE_256K:
		/* Touch one word per cache line, keeping private state across wakeups. */
		for (uint32_t i = 0U; i < run->words; i += STRIDE) {
			data[id][i] += id + 1U;
		}
		return true;
	default:
		return false;
	}
}

static void worker(void *arg, void *index, void *unused)
{
	const struct workload_run *run = arg;
	uint32_t id = POINTER_TO_UINT(index);

	for (uint32_t r = 0U; r < run->rounds; r++) {
		if (k_sem_take(&start[id], LIMIT) != 0 || !execute(run, id, r)) {
			atomic_set(&failed, 1);
			k_sem_give(&done);
			return;
		}
		k_sem_give(&done);
	}
}

static int dispatch(const struct workload_run *run, uint32_t round)
{
	int rc;

	if (run->kind == ROTATE_AFFINITY && round != 0U) {
		/* The acknowledgment may precede the next wait on a remote CPU. */
		k_thread_suspend(&threads[0]);
		rc = k_thread_cpu_pin(&threads[0], round % CPUS);
		k_thread_resume(&threads[0]);
		if (rc != 0) {
			return rc;
		}
	}
	for (uint32_t i = 0U; i < run->count; i++) {
		k_sem_give(&start[i]);
	}
	for (uint32_t i = 0U; i < run->count; i++) {
		rc = k_sem_take(&done, LIMIT);
		if (rc != 0) {
			return rc;
		}
	}
	return atomic_get(&failed) == 0 ? 0 : -EIO;
}

static void coordinator(void *arg, void *unused1, void *unused2)
{
	struct workload_run *run = arg;

	for (uint32_t r = 0U; r < run->rounds; r++) {
		uint32_t begin;

		atomic_clear(&arrivals);
		atomic_set(&last_yielder, -1);
		begin = k_cycle_get_32();
		run->rc = dispatch(run, r);
		if (run->kind != YIELD_PAIR) {
			run->cycles[r] = k_cycle_get_32() - begin;
		}
		if (run->rc != 0) {
			return;
		}
	}
}

static int launch(struct workload_run *run)
{
	uint32_t created = 0U;
	int rc;

	/* The last thread drives the handoffs from CPU 0 regardless of the
	 * affinity or scheduling class of the test harness.
	 */
	for (uint32_t i = 0U; i <= run->count; i++) {
		bool driver = i == run->count;
		k_tid_t tid = k_thread_create(
			&threads[i], stacks[i], K_KERNEL_STACK_SIZEOF(stacks[i]),
			driver ? coordinator : worker, run, UINT_TO_POINTER(i), NULL,
			driver ? K_PRIO_COOP(0) : K_PRIO_COOP(1), 0, K_FOREVER);

		created++;
		if (driver || run->count == 1U || run->kind == YIELD_PAIR) {
			uint32_t cpu = !driver && run->kind == HANDOFF_REMOTE ? CPUS - 1U : 0U;

			rc = k_thread_cpu_pin(tid, cpu);
		} else if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
			rc = k_thread_cpu_pin(tid, i % CPUS);
		} else {
			rc = k_thread_cpu_mask_enable_all(tid);
		}
		if (rc != 0) {
			goto cleanup;
		}
		k_thread_start(tid);
	}
	rc = k_thread_join(&threads[run->count], K_SECONDS(30));
	if (rc == 0) {
		rc = run->rc;
	}
	for (uint32_t i = 0U; i < run->count && rc == 0; i++) {
		rc = k_thread_join(&threads[i], LIMIT);
	}
	if (rc == 0) {
		return 0;
	}

cleanup:
	while (created > 0U) {
		k_thread_abort(&threads[--created]);
	}
	return rc;
}

int run_workload(enum workload kind, uint32_t rounds, uint32_t *cycles)
{
	static const uint32_t sizes[] = {KB(4), KB(32), KB(256)};
	struct workload_run run = {.kind = kind, .rounds = rounds, .count = CPUS, .cycles = cycles};
	int rc;

	if (arch_num_cpus() != CPUS) {
		return -ENODEV;
	}
	if (kind == IPI_MULTICAST) {
		return multicast(rounds, cycles);
	}
	if (kind <= ROTATE_AFFINITY) {
		run.count = 1U;
	} else if (kind == YIELD_PAIR) {
		run.count = 2U;
	} else if (kind == ASYMMETRIC) {
		run.count = MAX_WORKERS;
	} else if (kind >= PRIVATE_4K && kind <= PRIVATE_256K) {
		run.words = sizes[kind - PRIVATE_4K] / sizeof(uint32_t);
		memset(data, 0, sizeof(data));
	}

	atomic_clear(&failed);
	rc = k_sem_init(&done, 0U, run.count);
	for (uint32_t i = 0U; i < run.count && rc == 0; i++) {
		rc = k_sem_init(&start[i], 0U, 1U);
	}
	if (rc == 0) {
		rc = launch(&run);
	}
	if (rc != 0) {
		return rc;
	}
	for (uint32_t id = 0U; id < CPUS; id++) {
		for (uint32_t i = 0U; i < run.words; i += STRIDE) {
			if (data[id][i] != rounds * (id + 1U)) {
				return -EIO;
			}
		}
	}
	return 0;
}
