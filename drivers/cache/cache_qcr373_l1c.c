/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */

#include <errno.h>

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/cache.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>

#include <nuclei_csr.h>

#define CCM_DC_INVAL       0x0U
#define CCM_DC_WB          0x1U
#define CCM_DC_WBINVAL     0x2U
#define CCM_DC_WBINVAL_ALL 0x6U
#define CCM_DC_WB_ALL      0x7U
#define CCM_IC_INVAL       0x8U
#define CCM_IC_INVAL_ALL   0xdU
#define CCM_DC_INVAL_ALL   0x17U

static void cache_sync(void)
{
	csr_write(CSR_CCM_FPIPE, 1U);
	__asm__ volatile("fence iorw, iorw" ::: "memory");
}

static int cache_maintain_all(uint32_t presence_mask, uint32_t command)
{
	unsigned int key;

	if ((csr_read(CSR_MCFG_INFO) & presence_mask) == 0U) {
		return -ENOTSUP;
	}

	key = irq_lock();
	csr_write(CSR_CCM_MCOMMAND, command);
	cache_sync();
	irq_unlock(key);

	return 0;
}

#ifdef CONFIG_ICACHE
static bool icache_present(void)
{
	return (csr_read(CSR_MCFG_INFO) & MCFG_INFO_ICACHE) != 0U;
}

void arch_icache_enable(void)
{
	if (icache_present()) {
		csr_set(CSR_MCACHE_CTL, MCACHE_CTL_IC_EN);
		__asm__ volatile("fence.i" ::: "memory");
	}
}

void arch_icache_disable(void)
{
	if (icache_present()) {
		csr_clear(CSR_MCACHE_CTL, MCACHE_CTL_IC_EN);
		__asm__ volatile("fence.i" ::: "memory");
	}
}

int arch_icache_invd_all(void)
{
	return cache_maintain_all(MCFG_INFO_ICACHE, CCM_IC_INVAL_ALL);
}

int arch_icache_invd_range(void *addr, size_t size)
{
	uintptr_t start = (uintptr_t)addr;
	uintptr_t line;
	uintptr_t last;
	unsigned int key;

	if (size == 0U) {
		return 0;
	}
	if (size - 1U > UINTPTR_MAX - start) {
		return -EINVAL;
	}
	if (!icache_present()) {
		return -ENOTSUP;
	}

	line = ROUND_DOWN(start, CONFIG_ICACHE_LINE_SIZE);
	last = ROUND_DOWN(start + (size - 1U), CONFIG_ICACHE_LINE_SIZE);
	key = irq_lock();

	/* The cache command advances the starting address by one line. */
	csr_write(CSR_CCM_MBEGINADDR, line);
	for (; line < last; line += CONFIG_ICACHE_LINE_SIZE) {
		csr_write(CSR_CCM_MCOMMAND, CCM_IC_INVAL);
	}
	csr_write(CSR_CCM_MCOMMAND, CCM_IC_INVAL);
	cache_sync();
	irq_unlock(key);

	return 0;
}

int arch_icache_flush_all(void)
{
	return -ENOTSUP;
}

int arch_icache_flush_and_invd_all(void)
{
	return -ENOTSUP;
}

int arch_icache_flush_range(void *addr, size_t size)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(size);

	return -ENOTSUP;
}

int arch_icache_flush_and_invd_range(void *addr, size_t size)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(size);

	return -ENOTSUP;
}
#endif /* CONFIG_ICACHE */

#ifdef CONFIG_DCACHE
#define DCACHE_CHUNK_BYTES     512U
#define DCACHE_LINES_PER_CHUNK MAX(1U, DCACHE_CHUNK_BYTES / CONFIG_DCACHE_LINE_SIZE)

static bool dcache_present(void)
{
	return (csr_read(CSR_MCFG_INFO) & MCFG_INFO_DCACHE) != 0U;
}

void arch_dcache_enable(void)
{
	if (dcache_present()) {
		csr_set(CSR_MCACHE_CTL, MCACHE_CTL_DC_EN);
	}
}

void arch_dcache_disable(void)
{
	unsigned int key;

	if (!dcache_present()) {
		return;
	}

	/* Keep interrupts locked through disable so an ISR cannot dirty a line. */
	key = irq_lock();
	csr_write(CSR_CCM_MCOMMAND, CCM_DC_WBINVAL_ALL);
	cache_sync();
	csr_clear(CSR_MCACHE_CTL, MCACHE_CTL_DC_EN);
	irq_unlock(key);
}

int arch_dcache_flush_all(void)
{
	return cache_maintain_all(MCFG_INFO_DCACHE, CCM_DC_WB_ALL);
}

int arch_dcache_invd_all(void)
{
	return cache_maintain_all(MCFG_INFO_DCACHE, CCM_DC_INVAL_ALL);
}

int arch_dcache_flush_and_invd_all(void)
{
	return cache_maintain_all(MCFG_INFO_DCACHE, CCM_DC_WBINVAL_ALL);
}

static int dcache_maintain_range(void *addr, size_t size, uint32_t command)
{
	const uintptr_t start = (uintptr_t)addr;
	const size_t line_size = CONFIG_DCACHE_LINE_SIZE;
	uintptr_t line;
	uintptr_t last;
	size_t lines;

	if (size == 0U) {
		return 0;
	}
	if (size - 1U > UINTPTR_MAX - start) {
		return -EINVAL;
	}
	/* Invalidate without writeback only when the range owns its end lines. */
	if (command == CCM_DC_INVAL && (!IS_ALIGNED(start, line_size) ||
					  !IS_ALIGNED(size, line_size))) {
		return -EINVAL;
	}
	if (!dcache_present()) {
		return -ENOTSUP;
	}

	line = ROUND_DOWN(start, line_size);
	last = ROUND_DOWN(start + size - 1U, line_size);
	lines = (last - line) / line_size + 1U;

	while (lines > 0U) {
		size_t batch = MIN(lines, DCACHE_LINES_PER_CHUNK);
		unsigned int key = irq_lock();

		/* Reprogram the address after an interrupt may have used CCM. */
		csr_write(CSR_CCM_MBEGINADDR, line);
		for (size_t i = 0U; i < batch; i++) {
			csr_write(CSR_CCM_MCOMMAND, command);
		}
		cache_sync();
		irq_unlock(key);

		line += batch * line_size;
		lines -= batch;
	}

	return 0;
}

int arch_dcache_flush_range(void *addr, size_t size)
{
	return dcache_maintain_range(addr, size, CCM_DC_WB);
}

int arch_dcache_invd_range(void *addr, size_t size)
{
	return dcache_maintain_range(addr, size, CCM_DC_INVAL);
}

int arch_dcache_flush_and_invd_range(void *addr, size_t size)
{
	return dcache_maintain_range(addr, size, CCM_DC_WBINVAL);
}
#endif /* CONFIG_DCACHE */
