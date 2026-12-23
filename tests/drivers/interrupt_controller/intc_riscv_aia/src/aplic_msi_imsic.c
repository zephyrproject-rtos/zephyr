/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * APLIC MSI delivery mode and IMSIC tests.
 *
 * Only built when CONFIG_RISCV_APLIC_MSI is enabled (see CMakeLists.txt);
 * the EIID/GENMSI/MSIADDRCFG fields and the IMSIC interrupt files tested
 * here only exist when the APLIC domain delivers interrupts as MSIs.
 */

#include <stdint.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/arch/riscv/icsr.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/interrupt_controller/riscv_aplic.h>
#include <zephyr/drivers/interrupt_controller/riscv_imsic.h>

/*
 * APLIC MSI Tests
 */

/* Test APLIC register address constants specific to MSI delivery mode */
ZTEST(intc_riscv_aia, test_aplic_msi_register_addresses)
{
	zassert_equal(0x1BC0, APLIC_MSIADDRCFG, "MSIADDRCFG offset");
	zassert_equal(0x1BC4, APLIC_MSIADDRCFGH, "MSIADDRCFGH offset");
	zassert_equal(0x3000, APLIC_GENMSI, "GENMSI offset");
}

/* Test APLIC TARGET register field encoding */
ZTEST(intc_riscv_aia, test_aplic_target_encoding)
{
	/* Test TARGET register field positions and masks */
	zassert_equal(18, APLIC_TARGET_HART_SHIFT, "hart shift");
	zassert_equal(0x3FFF, APLIC_TARGET_HART_MASK, "hart mask (14-bit)");
	zassert_equal(BIT(11), APLIC_TARGET_MSI_DEL, "MSI_DEL bit");
	zassert_equal(0x7FF, APLIC_TARGET_EIID_MASK, "EIID mask (11-bit)");

	/* Test building a TARGET value: hart=2, MMSI mode, EIID=65 */
	uint32_t target_val = ((2 & APLIC_TARGET_HART_MASK) << APLIC_TARGET_HART_SHIFT) |
			      APLIC_TARGET_MSI_DEL | (65 & APLIC_TARGET_EIID_MASK);

	zassert_equal(0x00080841, target_val, "TARGET encoding");
}

/* Test APLIC GENMSI register field encoding */
ZTEST(intc_riscv_aia, test_aplic_genmsi_encoding)
{
	/* Test GENMSI register field positions and masks */
	zassert_equal(18, APLIC_GENMSI_HART_SHIFT, "GENMSI hart shift");
	zassert_equal(0x3FFF, APLIC_GENMSI_HART_MASK, "GENMSI hart mask (14-bit)");
	zassert_equal(13, APLIC_GENMSI_CONTEXT_SHIFT, "GENMSI context shift");
	zassert_equal(0x1F, APLIC_GENMSI_CONTEXT_MASK, "GENMSI context mask (5-bit)");
	zassert_equal(BIT(12), APLIC_GENMSI_BUSY, "GENMSI busy bit");
	zassert_equal(BIT(11), APLIC_GENMSI_MMSI_MODE, "GENMSI MMSI mode bit");
	zassert_equal(0x7FF, APLIC_GENMSI_EIID_MASK, "GENMSI EIID mask (11-bit)");

	/* Test building a GENMSI value: hart=1, context=0, MMSI mode, EIID=70 */
	uint32_t genmsi_val = ((1 & APLIC_GENMSI_HART_MASK) << APLIC_GENMSI_HART_SHIFT) |
			      ((0 & APLIC_GENMSI_CONTEXT_MASK) << APLIC_GENMSI_CONTEXT_SHIFT) |
			      APLIC_GENMSI_MMSI_MODE | (70 & APLIC_GENMSI_EIID_MASK);

	zassert_equal(0x00040846, genmsi_val, "GENMSI encoding");
}

/* Test APLIC MSIADDRCFGH geometry field encoding */
ZTEST(intc_riscv_aia, test_aplic_msi_geometry_fields)
{
	/* Test MSI address geometry field positions and masks */
	zassert_equal(31, APLIC_MSIADDRCFGH_L_BIT, "lock bit position");
	zassert_equal(24, APLIC_MSIADDRCFGH_HHXS_SHIFT, "HHXS shift");
	zassert_equal(0x1F, APLIC_MSIADDRCFGH_HHXS_MASK, "HHXS mask (5-bit)");
	zassert_equal(20, APLIC_MSIADDRCFGH_LHXS_SHIFT, "LHXS shift");
	zassert_equal(0x7, APLIC_MSIADDRCFGH_LHXS_MASK, "LHXS mask (3-bit)");
	zassert_equal(16, APLIC_MSIADDRCFGH_HHXW_SHIFT, "HHXW shift");
	zassert_equal(0x7, APLIC_MSIADDRCFGH_HHXW_MASK, "HHXW mask (3-bit)");
	zassert_equal(12, APLIC_MSIADDRCFGH_LHXW_SHIFT, "LHXW shift");
	zassert_equal(0xF, APLIC_MSIADDRCFGH_LHXW_MASK, "LHXW mask (4-bit)");
	zassert_equal(0xFFF, APLIC_MSIADDRCFGH_BAPPN_MASK, "BAPPN mask (12-bit)");
}

/*
 * IMSIC Tests
 */

/* Test IMSIC CSR address definitions */
ZTEST(intc_riscv_aia, test_imsic_csr_addresses)
{
	/* Test direct CSR addresses */
	zassert_equal(0x35C, CSR_MTOPEI, "MTOPEI CSR");
	zassert_equal(0xFB0, CSR_MTOPI, "MTOPI CSR");
	zassert_equal(0x350, CSR_MISELECT, "MISELECT CSR");
	zassert_equal(0x351, CSR_MIREG, "MIREG CSR");
	zassert_equal(0xFC0, CSR_SETEIPNUM_M, "SETEIPNUM_M CSR");
	zassert_equal(0xFC1, CSR_CLREIPNUM_M, "CLREIPNUM_M CSR");

	/* Test indirect CSR addresses */
	zassert_equal(0x70, ICSR_EIDELIVERY, "EIDELIVERY indirect CSR");
	zassert_equal(0x72, ICSR_EITHRESH, "EITHRESH indirect CSR");

	/* Test EIP register addresses (EIP0-EIP7) */
	zassert_equal(0x80, ICSR_EIP0, "EIP0 indirect CSR");
	zassert_equal(0x81, ICSR_EIP1, "EIP1 indirect CSR");
	zassert_equal(0x82, ICSR_EIP2, "EIP2 indirect CSR");
	zassert_equal(0x87, ICSR_EIP7, "EIP7 indirect CSR");

	/* Test EIE register addresses (EIE0-EIE7) */
	zassert_equal(0xC0, ICSR_EIE0, "EIE0 indirect CSR");
	zassert_equal(0xC1, ICSR_EIE1, "EIE1 indirect CSR");
	zassert_equal(0xC2, ICSR_EIE2, "EIE2 indirect CSR");
	zassert_equal(0xC7, ICSR_EIE7, "EIE7 indirect CSR");
}

/* Test IMSIC MTOPEI field masks */
ZTEST(intc_riscv_aia, test_imsic_mtopei_fields)
{
	/* Test MTOPEI register field masks */
	zassert_equal(0x7FF, MTOPEI_EIID_MASK, "EIID mask (11-bit)");
	zassert_equal(16, MTOPEI_PRIO_SHIFT, "Priority shift");
	zassert_equal(0xFF0000, MTOPEI_PRIO_MASK, "Priority mask (8-bit at bit 16)");

	/* Test extracting EIID from MTOPEI value */
	uint32_t mtopei_val = 0x00410042; /* Priority=0x41, EIID=66 */
	uint32_t eiid = mtopei_val & MTOPEI_EIID_MASK;

	zassert_equal(66, eiid, "EIID extraction");

	/* Test extracting priority from MTOPEI value */
	uint32_t prio = (mtopei_val & MTOPEI_PRIO_MASK) >> MTOPEI_PRIO_SHIFT;

	zassert_equal(0x41, prio, "Priority extraction");
}

/* Test IMSIC EIDELIVERY mode definitions */
ZTEST(intc_riscv_aia, test_imsic_eidelivery_modes)
{
	/* Test EIDELIVERY register field values */
	zassert_equal(BIT(0), EIDELIVERY_ENABLE, "enable bit");
	zassert_equal(0x00000000, EIDELIVERY_MODE_MMSI, "MMSI mode (00)");

	/* Test building EIDELIVERY value for MMSI mode */
	uint32_t eidelivery_mmsi = EIDELIVERY_ENABLE | EIDELIVERY_MODE_MMSI;

	zassert_equal(0x00000001, eidelivery_mmsi, "EIDELIVERY MMSI enabled");
}

/*
 * Read the enable bit of an EIID straight from the interrupt file, using the
 * register layout from the AIA specification instead of the driver's own
 * indexing: eie registers are numbered in steps of 32 identities and are XLEN
 * bits wide, so on RV64 only the even-numbered ones exist.
 */
static bool imsic_eie_bit_is_set(uint32_t eiid)
{
	uint32_t reg = ICSR_EIE0 + (eiid / 32U);
	uint32_t bit = eiid % 32U;

	if (IS_ENABLED(CONFIG_64BIT)) {
		reg = ICSR_EIE0 + (2U * (eiid / 64U));
		bit = eiid % 64U;
	}

	return (micsr_read(reg) & BIT(bit)) != 0;
}

/* Test IMSIC EIE register indexing against the real interrupt file */
ZTEST(intc_riscv_aia, test_imsic_eie_indexing)
{
	/* Identities on both sides of every 32- and 64-identity boundary */
	static const uint32_t eiids[] = {31, 32, 33, 63, 64, 65, 95, 96, 127, 128, 191, 192, 255};
	const uint32_t num_ids = DT_PROP(DT_COMPAT_GET_ANY_STATUS_OKAY(riscv_imsic), riscv_num_ids);

	ARRAY_FOR_EACH(eiids, i) {
		uint32_t eiid = eiids[i];
		unsigned int key;
		bool was_enabled, reg_start, api_on, reg_on, api_off, reg_off;

		if (eiid >= MIN(num_ids, CONFIG_NUM_IRQS)) {
			continue;
		}

		/*
		 * The IMSIC API acts on the interrupt file of the current hart,
		 * so do not let the thread migrate while exercising it.
		 */
		key = irq_lock();

		was_enabled = riscv_imsic_is_enabled(eiid) != 0;

		/* Start from a disabled identity so that enabling is a real transition */
		riscv_imsic_disable_eiid(eiid);
		reg_start = imsic_eie_bit_is_set(eiid);

		riscv_imsic_enable_eiid(eiid);
		api_on = riscv_imsic_is_enabled(eiid) != 0;
		reg_on = imsic_eie_bit_is_set(eiid);

		riscv_imsic_disable_eiid(eiid);
		api_off = riscv_imsic_is_enabled(eiid) != 0;
		reg_off = imsic_eie_bit_is_set(eiid);

		if (was_enabled) {
			riscv_imsic_enable_eiid(eiid);
		}

		irq_unlock(key);

		zassert_false(reg_start, "EIID %u enable bit set before enabling", eiid);
		zassert_true(api_on, "EIID %u not reported as enabled", eiid);
		zassert_true(reg_on, "EIID %u enable bit not set in its eie register", eiid);
		zassert_false(api_off, "EIID %u still reported as enabled", eiid);
		zassert_false(reg_off, "EIID %u enable bit still set in its eie register", eiid);
	}
}

/* Test IMSIC EIE bit manipulation */
ZTEST(intc_riscv_aia, test_imsic_eie_bit_operations)
{
	/* Test setting bits in EIE registers */
	uint32_t eie0 = 0x00000000;

	/* Enable EIID 0 (bit 0 of EIE0) */
	eie0 |= BIT(0);
	zassert_equal(0x00000001, eie0, "Enable EIID 0");

	/* Enable EIID 31 (bit 31 of EIE0) */
	eie0 |= BIT(31);
	zassert_equal(0x80000001, eie0, "Enable EIID 31");

	/* Test clearing bits */
	eie0 &= ~BIT(0);
	zassert_equal(0x80000000, eie0, "Disable EIID 0");

	/* Test checking bit state */
	zassert_true(!!(eie0 & BIT(31)), "EIID 31 is enabled");
	zassert_false(!!(eie0 & BIT(0)), "EIID 0 is disabled");
}

/* Test IMSIC CSR address calculation for indirect access */
ZTEST(intc_riscv_aia, test_imsic_indirect_csr_addressing)
{
	/* Test calculating indirect CSR address for EIE registers */
	/* EIE0 = 0xC0, EIE1 = 0xC1, ..., EIE7 = 0xC7 */

	uint32_t eie0_addr = ICSR_EIE0 + 0;

	zassert_equal(0xC0, eie0_addr, "EIE0 address");

	uint32_t eie1_addr = ICSR_EIE0 + 1;

	zassert_equal(0xC1, eie1_addr, "EIE1 address");

	uint32_t eie7_addr = ICSR_EIE0 + 7;

	zassert_equal(0xC7, eie7_addr, "EIE7 address");

	/* Test calculating indirect CSR address for EIP registers */

	/* EIP0 = 0x80, EIP1 = 0x81, ..., EIP7 = 0x87 */

	uint32_t eip0_addr = ICSR_EIP0 + 0;

	zassert_equal(0x80, eip0_addr, "EIP0 address");

	uint32_t eip1_addr = ICSR_EIP0 + 1;

	zassert_equal(0x81, eip1_addr, "EIP1 address");

	uint32_t eip7_addr = ICSR_EIP0 + 7;

	zassert_equal(0x87, eip7_addr, "EIP7 address");
}

/*
 * Integration Tests
 */

/* Test that APLIC and IMSIC work together for MSI routing */
ZTEST(intc_riscv_aia, test_aia_msi_routing_encoding)
{
	/* Test encoding an MSI route: source 10 -> hart 1, EIID 65 */
	uint32_t hart = 1;
	uint32_t eiid = 65;

	/* APLIC TARGET register encoding */
	uint32_t target_val = ((hart & APLIC_TARGET_HART_MASK) << APLIC_TARGET_HART_SHIFT) |
			      APLIC_TARGET_MSI_DEL | (eiid & APLIC_TARGET_EIID_MASK);

	zassert_equal(0x00040841, target_val, "MSI routing encoding");

	/* IMSIC EIE register and bit for EIID 65 */
	uint32_t eie_reg_index = eiid / 32U;                /* 65 / 32 = 2 -> EIE2 */
	uint32_t eie_bit = eiid % 32U;                      /* 65 % 32 = 1 -> bit 1 */
	uint32_t eie_icsr_addr = ICSR_EIE0 + eie_reg_index; /* 0xC0 + 2 = 0xC2 */

	zassert_equal(2, eie_reg_index, "EIID 65 -> EIE2");
	zassert_equal(1, eie_bit, "EIID 65 -> bit 1");
	zassert_equal(0xC2, eie_icsr_addr, "EIE2 address");
}

/* Test EIID range boundaries */
ZTEST(intc_riscv_aia, test_eiid_range_boundaries)
{
	/* AIA supports 11-bit EIID (0-2047), but practical limit depends on CONFIG_NUM_IRQS */

	/* Test EIID 0 (reserved, should not be used) */
	uint32_t eiid_0 = 0;

	zassert_equal(0, eiid_0 & APLIC_TARGET_EIID_MASK, "EIID 0 encoding");

	/* Test minimum valid EIID (1) */
	uint32_t eiid_1 = 1;

	zassert_equal(1, eiid_1 & APLIC_TARGET_EIID_MASK, "EIID 1 encoding");

	/* Test common EIID values used in tests */
	uint32_t eiid_65 = 65;

	zassert_equal(65, eiid_65 & APLIC_TARGET_EIID_MASK, "EIID 65 encoding");

	uint32_t eiid_70 = 70;

	zassert_equal(70, eiid_70 & APLIC_TARGET_EIID_MASK, "EIID 70 encoding");

	/* Test maximum 11-bit EIID (2047) */
	uint32_t eiid_max = 2047;

	zassert_equal(2047, eiid_max & APLIC_TARGET_EIID_MASK, "EIID 2047 encoding");

	/* Test that values beyond 11-bit are masked correctly */
	uint32_t eiid_overflow = 0xFFFFFFFFU;

	zassert_equal(0x7FF, eiid_overflow & APLIC_TARGET_EIID_MASK, "EIID overflow masking");
}

/*
 * Runtime Tests
 */

#define APLIC_BASE DT_REG_ADDR(DT_COMPAT_GET_ANY_STATUS_OKAY(riscv_aplic))

#define TEST_IRQ_ID    9 /* First APLIC source not used in DT */
#define TEST_IRQ_ID_L2 (IRQ_TO_L2(TEST_IRQ_ID) | CONFIG_2ND_LVL_INTR_00_OFFSET)

#define TEST_IRQ_PRIORITY 1

#define IRQ_CTL_STACK_SIZE (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

static K_THREAD_STACK_DEFINE(irq_ctl_stack, IRQ_CTL_STACK_SIZE);
static struct k_thread irq_ctl_thread;

static K_SEM_DEFINE(test_isr_sem, 0, 1);
static volatile uint32_t test_isr_cpu;

static bool test_isr_connected;

static void test_isr(const void *arg)
{
	ARG_UNUSED(arg);

	test_isr_cpu = arch_curr_cpu()->id;
	k_sem_give(&test_isr_sem);
}

static void test_isr_connect(void)
{
	irq_connect_dynamic(TEST_IRQ_ID_L2, TEST_IRQ_PRIORITY, test_isr, NULL, APLIC_SM_EDGE_RISE);
	test_isr_connected = true;
}

/*
 * Disconnect the handler after each test, also after one that failed half-way,
 * so that the next test does not connect it twice.
 */
static void test_isr_disconnect(const struct ztest_unit_test *test, void *data)
{
	ARG_UNUSED(test);
	ARG_UNUSED(data);

	if (!test_isr_connected) {
		return;
	}

	irq_disable(TEST_IRQ_ID_L2);
	irq_disconnect_dynamic(TEST_IRQ_ID_L2, TEST_IRQ_PRIORITY, test_isr, NULL,
			       APLIC_SM_EDGE_RISE);
	test_isr_connected = false;
}

ZTEST_RULE(intc_riscv_aia_test_isr, NULL, test_isr_disconnect);

enum irq_ctl_op {
	IRQ_CTL_ENABLE,
	IRQ_CTL_DISABLE,
	IRQ_CTL_QUERY,
};

struct irq_ctl_req {
	enum irq_ctl_op op;
	uint32_t ran_on;
	int enabled;
};

static void irq_ctl_entry(void *p1, void *p2, void *p3)
{
	struct irq_ctl_req *req = p1;
	unsigned int key;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Report the CPU that the call really runs on */
	key = irq_lock();

	req->ran_on = arch_curr_cpu()->id;

	switch (req->op) {
	case IRQ_CTL_ENABLE:
		irq_enable(TEST_IRQ_ID_L2);
		break;
	case IRQ_CTL_DISABLE:
		irq_disable(TEST_IRQ_ID_L2);
		break;
	case IRQ_CTL_QUERY:
		req->enabled = irq_is_enabled(TEST_IRQ_ID_L2);
		break;
	default:
		break;
	}

	irq_unlock(key);
}

/*
 * Run one operation on the test interrupt from a thread of its own, pinned to
 * the given CPU, and return what a query found.
 */
static int test_irq_ctl_on_cpu(unsigned int cpu, enum irq_ctl_op op)
{
	struct irq_ctl_req req = {.op = op, .ran_on = UINT32_MAX};
	k_tid_t tid;

	tid = k_thread_create(&irq_ctl_thread, irq_ctl_stack, K_THREAD_STACK_SIZEOF(irq_ctl_stack),
			      irq_ctl_entry, &req, NULL, NULL, K_PRIO_PREEMPT(0), 0, K_FOREVER);
#ifdef CONFIG_SCHED_CPU_MASK
	zassert_ok(k_thread_cpu_pin(tid, cpu), "cannot pin a thread to CPU %u", cpu);
#endif
	k_thread_start(tid);
	zassert_ok(k_thread_join(tid, K_SECONDS(1)), "thread for CPU %u did not finish", cpu);
	zassert_equal(cpu, req.ran_on, "thread ran on CPU %u, expected CPU %u", req.ran_on, cpu);

	return req.enabled;
}

/* Test that an interrupt is delivered to the CPU that enabled it */
ZTEST(intc_riscv_aia, test_aia_irq_enable_routes_to_enabling_cpu)
{
	/* Unpinned threads may all run on CPU 0, and the test would prove nothing */
	if (arch_num_cpus() > 1 && !IS_ENABLED(CONFIG_SCHED_CPU_MASK)) {
		Z_TEST_SKIP();
	}

	test_isr_connect();

	for (unsigned int cpu = 0; cpu < arch_num_cpus(); cpu++) {
		int ret;

		k_sem_reset(&test_isr_sem);
		test_isr_cpu = UINT32_MAX;

		/*
		 * irq_enable() sets the enable bit of the identity in the
		 * interrupt file of the CPU it runs on, so the interrupt can
		 * only be taken if the source is routed to that same CPU.
		 */
		test_irq_ctl_on_cpu(cpu, IRQ_CTL_ENABLE);

		/* Make the source pending, as its device would */
		sys_write32(TEST_IRQ_ID, APLIC_BASE + APLIC_SETIPNUM);
		ret = k_sem_take(&test_isr_sem, K_SECONDS(1));

		test_irq_ctl_on_cpu(cpu, IRQ_CTL_DISABLE);

		zassert_ok(ret, "interrupt enabled from CPU %u was not taken", cpu);
		zassert_equal(cpu, test_isr_cpu, "interrupt enabled from CPU %u ran on CPU %u", cpu,
			      test_isr_cpu);
	}
}

/* Test that every CPU sees the same enable state, whichever CPU changed it */
ZTEST(intc_riscv_aia, test_aia_irq_is_enabled_on_every_cpu)
{
	/* Unpinned threads may all run on CPU 0, and the test would prove nothing */
	if (arch_num_cpus() > 1 && !IS_ENABLED(CONFIG_SCHED_CPU_MASK)) {
		Z_TEST_SKIP();
	}

	test_isr_connect();

	for (unsigned int cpu = 0; cpu < arch_num_cpus(); cpu++) {
		test_irq_ctl_on_cpu(cpu, IRQ_CTL_ENABLE);

		for (unsigned int other = 0; other < arch_num_cpus(); other++) {
			zassert_true(test_irq_ctl_on_cpu(other, IRQ_CTL_QUERY),
				     "enabled from CPU %u, disabled as seen from CPU %u", cpu,
				     other);
		}

		test_irq_ctl_on_cpu(cpu, IRQ_CTL_DISABLE);

		for (unsigned int other = 0; other < arch_num_cpus(); other++) {
			zassert_false(test_irq_ctl_on_cpu(other, IRQ_CTL_QUERY),
				      "disabled from CPU %u, enabled as seen from CPU %u", cpu,
				      other);
		}
	}
}
