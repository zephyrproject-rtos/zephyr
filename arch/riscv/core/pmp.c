/*
 * Copyright (c) 2022 BayLibre, SAS
 * Copyright (c) 2026 Picoheart Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Physical Memory Protection (PMP) is RISC-V parlance for an MPU.
 *
 * The PMP is comprized of a number of entries or slots. This number depends
 * on the hardware design. For each slot there is an address register and
 * a configuration register. While each address register is matched to an
 * actual CSR register, configuration registers are small and therefore
 * several of them are bundled in a few additional CSR registers.
 *
 * PMP slot configurations are updated in memory to avoid read-modify-write
 * cycles on corresponding CSR registers. Relevant CSR registers are always
 * written in batch from their shadow copy in RAM for better efficiency.
 *
 * In the kernel mode case we keep an m-mode copy for each thread. Each user
 * mode threads also has a u-mode copy. This makes faster context switching
 * as precomputed content just have to be written to actual registers with
 * no additional processing.
 *
 * Thread-specific m-mode and u-mode PMP entries start from the PMP slot
 * indicated by global_pmp_end_index[M_MODE] and global_pmp_end_index[U_MODE],
 * respectively. Lower slots are used by global entries which are never
 * modified.
 */

#include <zephyr/toolchain.h>
#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <zephyr/linker/linker-defs.h>
#include <pmp.h>
#include <zephyr/arch/arch_interface.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/dt-bindings/memory-attr/memory-attr-riscv.h>
#include <zephyr/mem_mgmt/mem_attr.h>

#define LOG_LEVEL CONFIG_MPU_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mpu);

#define PMP_DEBUG_DUMP 0

#ifdef CONFIG_64BIT
# define PR_ADDR "0x%016lx"
#else
# define PR_ADDR "0x%08lx"
#endif

#define PMP_TOR_SUPPORTED	!IS_ENABLED(CONFIG_PMP_NO_TOR)
#define PMP_NA4_SUPPORTED	!IS_ENABLED(CONFIG_PMP_NO_NA4)
#define PMP_NAPOT_SUPPORTED	!IS_ENABLED(CONFIG_PMP_NO_NAPOT)

#define PMP_ADDR(addr)			((addr) >> 2)
#define NAPOT_RANGE(size)		(((size) - 1) >> 1)
#define PMP_ADDR_NAPOT(addr, size)	PMP_ADDR(addr | NAPOT_RANGE(size))

#define PMP_NONE 0

#define PMP_PERM_MASK (PMP_R | PMP_W | PMP_X)

#ifdef CONFIG_PMP_DATA_EXECUTION_PREVENTION
/*
 * To prevent data execution for kernel threads, we need to reserve the last
 * PMP slot. In case of userspace, we need the second to last as well.
 */
#ifdef CONFIG_USERSPACE
#define PMP_USABLE_SLOTS (CONFIG_PMP_SLOTS - 2)
#else /* CONFIG_USERSPACE */
#define PMP_USABLE_SLOTS (CONFIG_PMP_SLOTS - 1)
#endif /* CONFIG_USERSPACE */
#else
#define PMP_USABLE_SLOTS CONFIG_PMP_SLOTS
#endif /* CONFIG_PMP_DATA_EXECUTION_PREVENTION */

/**
 * @brief Decodes PMP configuration and address registers into a memory region's
 * start/end addresses.
 *
 * @param cfg_byte The PMP configuration byte (pmpcfg_n).
 * @param pmp_addr A pointer to the full array of PMP address registers (pmpaddr_n).
 * @param index The current PMP entry index.
 * @param start Pointer to where the calculated start address should be stored.
 * @param end Pointer to where the calculated end address should be stored.
 */
IF_DISABLED(CONFIG_ZTEST, (static))
void pmp_decode_region(uint8_t cfg_byte, unsigned long *pmp_addr, unsigned int index,
		       unsigned long *start, unsigned long *end)
{
	unsigned long tmp;
	unsigned long pmp_addr_val = pmp_addr[index];
	unsigned long pmp_prev_addr_val = (index == 0) ? 0 : pmp_addr[index - 1];

	switch (cfg_byte & PMP_A) {
	case PMP_TOR:
		*start = (index == 0) ? 0 : (pmp_prev_addr_val << 2);
		*end   = (pmp_addr_val << 2) - 1;
		break;
	case PMP_NA4:
		*start = pmp_addr_val << 2;
		*end   = *start + 3;
		break;
	case PMP_NAPOT:
		tmp = (pmp_addr_val << 2) | 0x3;
		*start = tmp & (tmp + 1);
		*end   = tmp | (tmp + 1);
		break;
	default:
		*start = 0;
		*end   = 0;
		break;
	}
}

static void print_pmp_entries(unsigned int pmp_start, unsigned int pmp_end,
			      unsigned long *pmp_addr, unsigned long *pmp_cfg,
			      const char *banner)
{
	uint8_t *pmp_n_cfg = (uint8_t *)pmp_cfg;
	unsigned int index;

	LOG_DBG("PMP %s:", banner);
	for (index = pmp_start; index < pmp_end; index++) {
		unsigned long start, end;

		pmp_decode_region(pmp_n_cfg[index], pmp_addr, index, &start, &end);

		if (end == 0) {
			LOG_DBG("%3d: "PR_ADDR" 0x%02x", index,
				pmp_addr[index],
				pmp_n_cfg[index]);
		} else {
			LOG_DBG("%3d: "PR_ADDR" 0x%02x --> "
				PR_ADDR"-"PR_ADDR" %c%c%c%s",
				index, pmp_addr[index], pmp_n_cfg[index],
				start, end,
				(pmp_n_cfg[index] & PMP_R) ? 'R' : '-',
				(pmp_n_cfg[index] & PMP_W) ? 'W' : '-',
				(pmp_n_cfg[index] & PMP_X) ? 'X' : '-',
				(pmp_n_cfg[index] & PMP_L) ? " LOCKED" : "");
		}
	}
}

/**
 * @brief Reads the PMP configuration CSRs (pmpcfgX) based on architecture and slot count.
 *
 * This helper function abstracts the logic required to read the correct CSRs
 * (pmpcfg0, pmpcfg1, pmpcfg2, pmpcfg3) depending on whether the system is
 * 32-bit or 64-bit and the total number of PMP slots configured.
 *
 * @param pmp_cfg Pointer to the array where the CSR contents will be stored.
 * @param pmp_cfg_size The size of the pmp_cfg array, measured in unsigned long entries.
 */
IF_DISABLED(CONFIG_ZTEST, (static inline))
void z_riscv_pmp_read_config(unsigned long *pmp_cfg, size_t pmp_cfg_size)
{
	__ASSERT(pmp_cfg_size == (size_t)(CONFIG_PMP_SLOTS / PMPCFG_STRIDE),
		 "Invalid PMP config array size");

#ifdef CONFIG_64BIT
	/* RV64: pmpcfg0 holds entries 0-7; pmpcfg2 holds entries 8-15. */
	pmp_cfg[0] = csr_read(pmpcfg0);
#if CONFIG_PMP_SLOTS > 8
	pmp_cfg[1] = csr_read(pmpcfg2);
#endif
#if CONFIG_PMP_SLOTS > 16
	pmp_cfg[2] = csr_read(pmpcfg4);
#endif
#if CONFIG_PMP_SLOTS > 24
	pmp_cfg[3] = csr_read(pmpcfg6);
#endif
#if CONFIG_PMP_SLOTS > 32
	pmp_cfg[4] = csr_read(pmpcfg8);
#endif
#if CONFIG_PMP_SLOTS > 40
	pmp_cfg[5] = csr_read(pmpcfg10);
#endif
#if CONFIG_PMP_SLOTS > 48
	pmp_cfg[6] = csr_read(pmpcfg12);
#endif
#if CONFIG_PMP_SLOTS > 56
	pmp_cfg[7] = csr_read(pmpcfg14);
#endif
#else
	/* RV32: Each pmpcfg register holds 4 entries. */
	pmp_cfg[0] = csr_read(pmpcfg0);
	pmp_cfg[1] = csr_read(pmpcfg1);
#if CONFIG_PMP_SLOTS > 8
	pmp_cfg[2] = csr_read(pmpcfg2);
	pmp_cfg[3] = csr_read(pmpcfg3);
#endif
#if CONFIG_PMP_SLOTS > 16
	pmp_cfg[4] = csr_read(pmpcfg4);
	pmp_cfg[5] = csr_read(pmpcfg5);
#endif
#if CONFIG_PMP_SLOTS > 24
	pmp_cfg[6] = csr_read(pmpcfg6);
	pmp_cfg[7] = csr_read(pmpcfg7);
#endif
#if CONFIG_PMP_SLOTS > 32
	pmp_cfg[8] = csr_read(pmpcfg8);
	pmp_cfg[9] = csr_read(pmpcfg9);
#endif
#if CONFIG_PMP_SLOTS > 40
	pmp_cfg[10] = csr_read(pmpcfg10);
	pmp_cfg[11] = csr_read(pmpcfg11);
#endif
#if CONFIG_PMP_SLOTS > 48
	pmp_cfg[12] = csr_read(pmpcfg12);
	pmp_cfg[13] = csr_read(pmpcfg13);
#endif
#if CONFIG_PMP_SLOTS > 56
	pmp_cfg[14] = csr_read(pmpcfg14);
	pmp_cfg[15] = csr_read(pmpcfg15);
#endif
#endif
}

/**
 * @brief Reads the PMP address CSRs (pmpaddrX) for all configured slots.
 *
 * This helper function abstracts the iterative logic required to read the
 * individual PMP address registers (pmpaddr0, pmpaddr1, ..., pmpaddrN)
 * up to the total number of PMP slots configured by CONFIG_PMP_SLOTS.
 *
 * @param pmp_addr Pointer to the array where the CSR contents will be stored.
 * @param pmp_addr_size The size of the pmp_addr array, measured in unsigned long entries.
 */
IF_DISABLED(CONFIG_ZTEST, (static inline))
void z_riscv_pmp_read_addr(unsigned long *pmp_addr, size_t pmp_addr_size)
{
	__ASSERT(pmp_addr_size == (size_t)(CONFIG_PMP_SLOTS), "PMP address array size mismatch");

#define PMPADDR_READ(x) pmp_addr[x] = csr_read(pmpaddr##x)

	FOR_EACH(PMPADDR_READ, (;), 0, 1, 2, 3, 4, 5, 6, 7);
#if CONFIG_PMP_SLOTS > 8
	FOR_EACH(PMPADDR_READ, (;), 8, 9, 10, 11, 12, 13, 14, 15);
#endif
#if CONFIG_PMP_SLOTS > 16
	FOR_EACH(PMPADDR_READ, (;), 16, 17, 18, 19, 20, 21, 22, 23);
#endif
#if CONFIG_PMP_SLOTS > 24
	FOR_EACH(PMPADDR_READ, (;), 24, 25, 26, 27, 28, 29, 30, 31);
#endif
#if CONFIG_PMP_SLOTS > 32
	FOR_EACH(PMPADDR_READ, (;), 32, 33, 34, 35, 36, 37, 38, 39);
#endif
#if CONFIG_PMP_SLOTS > 40
	FOR_EACH(PMPADDR_READ, (;), 40, 41, 42, 43, 44, 45, 46, 47);
#endif
#if CONFIG_PMP_SLOTS > 48
	FOR_EACH(PMPADDR_READ, (;), 48, 49, 50, 51, 52, 53, 54, 55);
#endif
#if CONFIG_PMP_SLOTS > 56
	FOR_EACH(PMPADDR_READ, (;), 56, 57, 58, 59, 60, 61, 62, 63);
#endif

#undef PMPADDR_READ
}

static void dump_pmp_regs(const char *banner)
{
	unsigned long pmp_addr[CONFIG_PMP_SLOTS];
	unsigned long pmp_cfg[CONFIG_PMP_SLOTS / PMPCFG_STRIDE];

	z_riscv_pmp_read_addr(pmp_addr, (size_t)(CONFIG_PMP_SLOTS));
	z_riscv_pmp_read_config(pmp_cfg, (size_t)(CONFIG_PMP_SLOTS / PMPCFG_STRIDE));
	print_pmp_entries(0, CONFIG_PMP_SLOTS, pmp_addr, pmp_cfg, banner);
}

#ifdef CONFIG_PMP_NAPOT_USE_MULTI_SLOTS
/**
 * @brief Try to cover a memory region with multiple NAPOT entries
 *
 * This function splits a non-naturally-aligned memory region into multiple
 * naturally-aligned power-of-2 blocks, each covered by a NAPOT entry.
 *
 * Algorithm (similar to buddy allocator in reverse):
 * 1. Find the largest power-of-2 block that:
 *    - Starts at current address (naturally aligned)
 *    - Does not exceed remaining size
 * 2. Create a NAPOT entry for this block
 * 3. Move to next block and repeat until entire region is covered
 *
 * Example: [0x1800, 0x3800) splits into:
 *   - [0x1800, 0x2000) size=0x800  (max aligned block at 0x1800)
 *   - [0x2000, 0x3000) size=0x1000 (max aligned block at 0x2000)
 *   - [0x3000, 0x3800) size=0x800  (max aligned block at 0x3000)
 *
 * @param index_p Current PMP slot index, updated on success
 * @param perm PMP permission flags
 * @param start Start address of memory region
 * @param size Size of memory region
 * @param pmp_addr Array of pmpaddr values
 * @param pmp_cfg Array of pmpcfg values
 * @param index_limit Maximum available PMP slots
 * @return true on success, false if not enough slots or unsupported
 */

static bool try_multi_entries_set(unsigned int *index_p, uint8_t perm, uintptr_t start, size_t size,
			  unsigned long *pmp_addr, unsigned long *pmp_cfg,
			  unsigned int index_limit)
{
	uint8_t *pmp_n_cfg = (uint8_t *)pmp_cfg;
	unsigned int index = *index_p;
	unsigned int start_index = index;
	uintptr_t end = start + size;
	uintptr_t current = start;

	while (current < end) {
		if (index >= index_limit) {
			LOG_ERR("out of PMP slots for NAPOT multi-entries (start=%#lx size=%#zx)",
				start, size);
			goto fail;
		}

		size_t remaining = end - current;

		/* Find the largest power-of-2 block that fits both:
		 * - Naturally aligned at current address: the lowest set bit of
		 *   current, extracted with count-trailing-zeros (full width
		 *   when current == 0).
		 * - Within remaining space: round remaining down to a power of 2
		 *   using count-leading-zeros, which is a single instruction on
		 *   RISC-V (clz) instead of an iterative shift loop.
		 *
		 * Example: current=0x1800, remaining=0x2000
		 *   span = 0x2000, aligned = 0x800 -> block_size = 0x800
		 */
		size_t span = (size_t)1 << ((sizeof(size_t) * 8 - 1) -
					    __builtin_clzl((unsigned long)remaining));
		size_t max_aligned = span;

		if (current != 0) {
			max_aligned = (size_t)1 << __builtin_ctzl((unsigned long)current);
		}
		size_t block_size = (span < max_aligned) ? span : max_aligned;

		/* Ensure block meets minimum PMP granularity requirement */
		if (block_size < CONFIG_PMP_GRANULARITY) {
			LOG_ERR("remaining size too small for granularity (start=%#lx size=%#zx)",
				start, size);
			goto fail;
		}

		/* NA4 (4-byte) mode may not be supported */
		if (block_size == 4 && !PMP_NA4_SUPPORTED) {
			LOG_ERR("NA4 not supported, cannot map 4-byte block (start=%#lx size=%#zx)",
				start, size);
			goto fail;
		}
		/* Set PMP entry: use NA4 for 4-byte blocks, NAPOT otherwise */
		if (PMP_NA4_SUPPORTED && block_size == 4) {
			pmp_addr[index] = PMP_ADDR(current);
			pmp_n_cfg[index] = perm | PMP_NA4;
		} else {
			pmp_addr[index] = PMP_ADDR_NAPOT(current, block_size);
			pmp_n_cfg[index] = perm | PMP_NAPOT;
		}

		LOG_DBG("NAPOT multi-entry[%d]: start=%#lx size=%#lx",
			index, (unsigned long)current, (unsigned long)block_size);

		index++;
		current += block_size;
	}

	*index_p = index;
	return true;

fail:
	/*
	 * Clear any entries we already wrote in this call. Restoring *index_p
	 * alone is not enough: z_riscv_pmp_init() finishes with
	 * write_pmp_entries(0, CONFIG_PMP_SLOTS, false, ...), which programs
	 * every slot regardless of index, and the entries we wrote here carry
	 * the caller's PMP_L (e.g. the locked global regions). A partial
	 * failure would otherwise leave a live locked entry granting perm over
	 * a subrange of the region, unremovable until reset.
	 */
	for (unsigned int i = start_index; i < index; i++) {
		pmp_n_cfg[i] = 0;
	}
	*index_p = start_index;
	return false;
}
#endif /* CONFIG_PMP_NAPOT_USE_MULTI_SLOTS */

/**
 * @brief Set PMP shadow register values in memory
 *
 * Register content is built using this function which selects the most
 * appropriate address matching mode automatically. Note that the special
 * case start=0 size=0 is valid and means the whole address range.
 *
 * @param index_p Location of the current PMP slot index to use. This index
 *                will be updated according to the number of slots used.
 * @param perm PMP permission flags
 * @param start Start address of the memory area to cover
 * @param size Size of the memory area to cover
 * @param pmp_addr Array of pmpaddr values (starting at entry 0).
 * @param pmp_cfg Array of pmpcfg values (starting at entry 0).
 * @param index_limit Index value representing the size of the provided arrays.
 * @return true on success, false when out of free PMP slots.
 */
static bool set_pmp_entry(unsigned int *index_p, uint8_t perm,
			  uintptr_t start, size_t size,
			  unsigned long *pmp_addr, unsigned long *pmp_cfg,
			  unsigned int index_limit)
{
	uint8_t *pmp_n_cfg = (uint8_t *)pmp_cfg;
	unsigned int index = *index_p;
	bool ok = true;

	__ASSERT((start & (CONFIG_PMP_GRANULARITY - 1)) == 0, "misaligned start address");
	__ASSERT((size & (CONFIG_PMP_GRANULARITY - 1)) == 0, "misaligned size");

	if (index >= index_limit) {
		LOG_ERR("out of PMP slots");
		ok = false;
	} else if (PMP_TOR_SUPPORTED &&
		   ((index == 0 && start == 0) ||
		    (index != 0 && pmp_addr[index - 1] == PMP_ADDR(start)))) {
		/* We can use TOR using only one additional slot */
		pmp_addr[index] = PMP_ADDR(start + size);
		pmp_n_cfg[index] = perm | PMP_TOR;
		index += 1;
	} else if (PMP_NA4_SUPPORTED && size == 4) {
		pmp_addr[index] = PMP_ADDR(start);
		pmp_n_cfg[index] = perm | PMP_NA4;
		index += 1;
	} else if (PMP_NAPOT_SUPPORTED &&
		   ((size  & (size - 1)) == 0) /* power of 2 */ &&
		   ((start & (size - 1)) == 0) /* naturally aligned */ &&
		   (PMP_NA4_SUPPORTED || (size != 4))) {
		pmp_addr[index] = PMP_ADDR_NAPOT(start, size);
		pmp_n_cfg[index] = perm | PMP_NAPOT;
		index += 1;
	} else if (PMP_TOR_SUPPORTED && index + 1 >= index_limit) {
		LOG_ERR("out of PMP slots");
		ok = false;
	} else if (PMP_TOR_SUPPORTED) {
		pmp_addr[index] = PMP_ADDR(start);
		pmp_n_cfg[index] = perm & PMP_L;
		index += 1;
		pmp_addr[index] = PMP_ADDR(start + size);
		pmp_n_cfg[index] = perm | PMP_TOR;
		index += 1;
	} else {
#ifdef CONFIG_PMP_NAPOT_USE_MULTI_SLOTS
		/* try_multi_entries_set() logs its own failure reason */
		ok = try_multi_entries_set(&index, perm, start, size, pmp_addr, pmp_cfg,
						index_limit);
#else
		LOG_ERR("inappropriate PMP range (start=%#lx size=%#zx)", start, size);
		ok = false;
#endif /* CONFIG_PMP_NAPOT_USE_MULTI_SLOTS */
	}

	*index_p = index;
	return ok;
}

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL
static inline bool set_pmp_mprv_catchall(unsigned int *index_p,
					 unsigned long *pmp_addr, unsigned long *pmp_cfg,
					 unsigned int index_limit)
{
	/*
	 * We'll be using MPRV. Make a fallback entry with everything
	 * accessible as if no PMP entries were matched which is otherwise
	 * the default behavior for m-mode without MPRV.
	 */
	return set_pmp_entry(index_p, PMP_R | PMP_W | PMP_X,
			     0, 0, pmp_addr, pmp_cfg, index_limit);
}
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL */

/**
 * @brief Write a range of PMP entries to corresponding PMP registers
 *
 * PMP registers are accessed with the csr instruction which only takes an
 * immediate value as the actual register. This is performed more efficiently
 * in assembly code (pmp.S) than what is possible with C code.
 *
 * Requirement: start < end && end <= CONFIG_PMP_SLOTS
 *
 * @param start Start of the PMP range to be written
 * @param end End (exclusive) of the PMP range to be written
 * @param clear_trailing_entries True if trailing entries must be turned off
 * @param pmp_addr Array of pmpaddr values (starting at entry 0).
 * @param pmp_cfg Array of pmpcfg values (starting at entry 0).
 */
extern void z_riscv_write_pmp_entries(unsigned int start, unsigned int end,
				      bool clear_trailing_entries,
				      const unsigned long *pmp_addr,
				      const unsigned long *pmp_cfg);

/**
 * @brief Write a range of PMP entries to corresponding PMP registers
 *
 * This performs some coherence checks before calling z_riscv_write_pmp_entries().
 *
 * @param start Start of the PMP range to be written
 * @param end End (exclusive) of the PMP range to be written
 * @param clear_trailing_entries True if trailing entries must be turned off
 * @param pmp_addr Array of pmpaddr values (starting at entry 0).
 * @param pmp_cfg Array of pmpcfg values (starting at entry 0).
 * @param index_limit Index value representing the size of the provided arrays.
 */
static void write_pmp_entries(unsigned int start, unsigned int end,
			      bool clear_trailing_entries,
			      unsigned long *pmp_addr, unsigned long *pmp_cfg,
			      unsigned int index_limit)
{
	__ASSERT(start < end && end <= index_limit &&
		 index_limit <= CONFIG_PMP_SLOTS,
		 "bad PMP range (start=%u end=%u)", start, end);

	/* Be extra paranoid in case assertions are disabled */
	if (start >= end || end > index_limit) {
		k_panic();
	}

	if (clear_trailing_entries) {
		/*
		 * There are many config entries per pmpcfg register.
		 * Make sure to clear trailing garbage in the last
		 * register to be written if any. Remaining registers
		 * will be cleared in z_riscv_write_pmp_entries().
		 */
		uint8_t *pmp_n_cfg = (uint8_t *)pmp_cfg;
		unsigned int index;

		for (index = end; index % PMPCFG_STRIDE != 0; index++) {
			pmp_n_cfg[index] = 0;
		}
	}

	print_pmp_entries(start, end, pmp_addr, pmp_cfg, "register write");

	z_riscv_write_pmp_entries(start, end, clear_trailing_entries,
				  pmp_addr, pmp_cfg);
}

#ifdef CONFIG_MEM_ATTR
/**
 * @brief Install PMP entries from devicetree mem-attr regions.
 *
 * Iterates over devicetree-provided memory-attr regions and programs PMP
 * via set_pmp_entry(). Ordering matters because PMP checks entries from lowest
 * to highest index and uses the first entry that matches the address.
 *
 * @param index_p Location of the current PMP slot index to use. This index
 *                will be updated according to the number of slots used.
 * @param pmp_addr Array of pmpaddr values (starting at entry 0).
 * @param pmp_cfg Array of pmpcfg values (starting at entry 0).
 * @param index_limit Index value representing the size of the provided arrays.
 * @return Number of PMP slots consumed by installed mem-attr regions.
 *
 * @note DT_MEM_RISCV_TYPE_IO_X Limitation:
 * Since the current PMP entries are non-locked, the eXecute (X)
 * permission restriction applied by DT_MEM_RISCV_TYPE_IO_X does
 * not prevent execution in higher privilege modes (M-mode/kernel).
 * This is because the mstatus.MPRV register bit only affects
 * M-mode load/store operations, not instruction fetches.
 * The execute restriction still applies to User mode because PMP
 * is always enforced for lower privilege modes.
 */
static unsigned int set_pmp_mem_attr(unsigned int *index_p,
				     unsigned long *pmp_addr, unsigned long *pmp_cfg,
				     unsigned int index_limit)
{
	const struct mem_attr_region_t *region;
	unsigned int entry_cnt = *index_p;
	size_t num_regions;

	num_regions = mem_attr_get_regions(&region);

	for (size_t idx = 0; idx < num_regions; ++idx) {

		uint8_t perm = DT_MEM_RISCV_TO_PMP_PERM(region[idx].dt_attr);

		if ((perm || (region[idx].dt_attr & DT_MEM_RISCV_TYPE_EMPTY)) &&
		    !set_pmp_entry(index_p, perm, (uintptr_t)(region[idx].dt_addr),
				   (size_t)(region[idx].dt_size), pmp_addr, pmp_cfg, index_limit)) {
			LOG_ERR("cannot install mem-attr region %zu "
				"(start=%#lx size=%#zx)",
				idx, (unsigned long)region[idx].dt_addr,
				(size_t)region[idx].dt_size);
			k_panic();
		}
	}

	entry_cnt = *index_p - entry_cnt;

	return entry_cnt;
}
#endif /* CONFIG_MEM_ATTR */

/**
 * @brief Clear and disable all Physical Memory Protection (PMP) entries.
 *
 * This function clears all PMP configuration CSRs (pmpcfgX) by writing
 * zero to them for all entries defined by CONFIG_PMP_SLOTS.
 *
 * This unconditional write sets the Address Matching Mode ('A' field) to
 * 'OFF' (0x00) for every entry, effectively disabling the PMP mechanism.
 *
 * This routine does not check the Lock bit. Changes to locked PMP entries
 * will be silently ignored by the hardware.
 *
 * It is implemented in assembly (pmp.S) for efficient RISC-V CSR access.
 */
extern void z_riscv_clear_all_pmp_entries(void);

void z_riscv_pmp_clear_all(void)
{
	/*
	 * Ensure we are in M-mode and that memory accesses use M-mode privileges
	 * (MPRV=0). We also set MPP to M-mode to establish a predictable prior privilege level.
	 */
	csr_clear(mstatus, MSTATUS_MPRV);
	csr_set(mstatus, MSTATUS_MPP);

	z_riscv_clear_all_pmp_entries();
}

/* clang-format off */
/**
 * @brief Abstract the last 3 arguments to set_pmp_entry() and
 *        write_pmp_entries( for m-mode.
 */
#define PMP_M_MODE(thread) \
	thread->arch.m_mode_pmpaddr_regs, \
	thread->arch.m_mode_pmpcfg_regs, \
	PMP_USABLE_SLOTS

/**
 * @brief Abstract the last 3 arguments to set_pmp_entry() and
 *        write_pmp_entries( for u-mode.
 */
#define PMP_U_MODE(thread) \
	thread->arch.u_mode_pmpaddr_regs, \
	thread->arch.u_mode_pmpcfg_regs, \
	PMP_USABLE_SLOTS
/* clang-format on */

/*
 * Stores the initial values of the pmpcfg CSRs, covering all global
 * m-mode and u-mode PMP entries. This array is sized to hold all pmpcfg
 * registers necessary for CONFIG_PMP_SLOTS. It is used to seed the
 * per-thread PMP configuration copies. Locked entries aren't modifiable
 * but we could have non-locked entries here too.
 */
static unsigned long global_pmp_cfg[CONFIG_PMP_SLOTS / PMPCFG_STRIDE];

/*
 * Defines an enumeration for PMP operating modes (M or U) to index the
 * PMP state arrays.
 */
enum pmp_mode {
	M_MODE = 0,
#if defined(CONFIG_USERSPACE)
	U_MODE,
#endif /* CONFIG_USERSPACE */
	MODE_TOTAL
};

/* Last address of global PMP entry range for each mode (M or U). */
static unsigned long global_pmp_last_addr[MODE_TOTAL];
/* End of global PMP entry range for each mode (M or U). */
static unsigned int global_pmp_end_index[MODE_TOTAL];

#if defined(CONFIG_MEM_ATTR) && defined(CONFIG_USERSPACE)
/* Stores the initial pmpaddr values for the memory attribute region. */
static unsigned long mem_attr_pmp_addr[CONFIG_PMP_SLOTS];
#endif

#ifdef CONFIG_MEM_ATTR
int z_riscv_pmp_change_permissions(size_t region_idx, uint8_t perm)
{
	if (perm & ~PMP_PERM_MASK) {
		LOG_ERR("Invalid PMP permission 0x%x. Only R, W, X (0x%x) are allowed.", perm,
			PMP_PERM_MASK);
		return -EINVAL;
	}

	const struct mem_attr_region_t *region;
	size_t num_regions;

	num_regions = mem_attr_get_regions(&region);

	if (region_idx >= num_regions) {
		LOG_ERR("region_idx %zu is out of bounds (num_regions: %zu)", region_idx,
			num_regions);
		return -EINVAL;
	}

	uintptr_t region_start_address = region[region_idx].dt_addr;
	size_t region_size = region[region_idx].dt_size;
	int entry_index = -1;

	size_t pmp_cfg_size = CONFIG_PMP_SLOTS / PMPCFG_STRIDE;
	unsigned long pmp_addr[CONFIG_PMP_SLOTS];
	unsigned long pmp_cfg[pmp_cfg_size];

	/*
	 * The PMP configuration update (reading and writing) must be performed with
	 * interrupts disabled. This prevents thread preemption from splitting the
	 * atomic read-modify-write operation, which could lead to a catastrophic
	 * half-configured state. Unlike other PMP functions, this is not called
	 * from an already-atomic context.
	 */
	unsigned int key = arch_irq_lock();

	z_riscv_pmp_read_addr(pmp_addr, (size_t)(CONFIG_PMP_SLOTS));
	z_riscv_pmp_read_config(pmp_cfg, pmp_cfg_size);

	uint8_t *pmp_n_cfg = (uint8_t *)pmp_cfg;

	for (unsigned int index = 0; index < CONFIG_PMP_SLOTS; ++index) {
		unsigned long start, end;

		pmp_decode_region(pmp_n_cfg[index], pmp_addr, index, &start, &end);
		if (start == region_start_address &&
		    end == (region_start_address + region_size - 1)) {
			entry_index = index;
			break;
		}
	}

	if (entry_index == -1) {
		LOG_ERR("PMP entry for address 0x%lx not found", region_start_address);
		arch_irq_unlock(key);
		return -ENOENT;
	}

	/*
	 * Clear the old R/W/X bits while preserving all other bits and tet the new R/W/X bits from
	 * the 'perm' variable.
	 */
	pmp_n_cfg[entry_index] &= ~PMP_PERM_MASK;
	pmp_n_cfg[entry_index] |= perm;

	/*
	 * Disable (non-locked) PMP entries for m-mode while we update them.
	 * While at it, also clear MSTATUS_MPP as it must be cleared for
	 * MSTATUS_MPRV to be effective later.
	 */
	csr_clear(mstatus, MSTATUS_MPRV | MSTATUS_MPP);
	write_pmp_entries(entry_index, entry_index + 1, false, pmp_addr, pmp_cfg,
			  ARRAY_SIZE(pmp_addr));
	csr_set(mstatus, MSTATUS_MPRV);
	arch_irq_unlock(key);

	return 0;
}
#endif /* CONFIG_MEM_ATTR */

/**
 * @Brief Initialize the PMP with global entries on each CPU
 */
void z_riscv_pmp_init(void)
{
	unsigned long pmp_addr[CONFIG_PMP_SLOTS] = {0};
	unsigned long pmp_cfg[CONFIG_PMP_SLOTS / PMPCFG_STRIDE] = {0};
	uint8_t *pmp_n_cfg = (uint8_t *)pmp_cfg;
	unsigned int index = 0;
	unsigned int attr_cnt = 0;

	ARG_UNUSED(attr_cnt);
	ARG_UNUSED(pmp_n_cfg);

#ifdef CONFIG_PMP_DATA_EXECUTION_PREVENTION
	/*
	 * Remove execute permission from whole address space. This is placed
	 * in the last register so that it has the least priority and can be
	 * overridden by previous ones.
	 * This needs to be a locked region so that it applies to kernel threads
	 * which run in M mode.
	 */
	pmp_addr[CONFIG_PMP_SLOTS - 1] = PMP_ADDR_NAPOT(0, 0);
	pmp_n_cfg[CONFIG_PMP_SLOTS - 1] = PMP_R | PMP_W | PMP_L | PMP_NAPOT;
#endif /* CONFIG_PMP_DATA_EXECUTION_PREVENTION */

#ifdef CONFIG_NULL_POINTER_EXCEPTION_DETECTION_PMP
	/*
	 * Use a PMP slot to make region (starting at address 0x0) inaccessible
	 * for detecting null pointer dereferencing.
	 */
	set_pmp_entry(&index, PMP_NONE | COND_CODE_1(CONFIG_PMP_NO_LOCK_GLOBAL, (0x0), (PMP_L)),
		      0,
		      ROUND_UP(CONFIG_NULL_POINTER_EXCEPTION_REGION_SIZE, CONFIG_PMP_GRANULARITY),
		      pmp_addr, pmp_cfg, ARRAY_SIZE(pmp_addr));
#endif

	/* The read-only area is always there for every mode */
	set_pmp_entry(&index,
		      PMP_R | PMP_X | COND_CODE_1(CONFIG_PMP_NO_LOCK_GLOBAL, (0x0),
		      (COND_CODE_1(CONFIG_PMP_UNLOCK_ROM_FOR_DEBUG, (0x0),
		      (PMP_L)))),
		      (uintptr_t)__rom_region_start,
		      (size_t)__rom_region_size,
		      pmp_addr, pmp_cfg, ARRAY_SIZE(pmp_addr));

#if defined(CONFIG_COVERAGE_GCOV) && defined(CONFIG_USERSPACE)
	/*
	 * Instrumented code updates the gcov counters in every mode, so user
	 * threads need write access to them too.
	 */
	if ((uintptr_t)__gcov_bss_size > 0) {
		uint8_t perm = PMP_R | PMP_W;

		perm |= COND_CODE_1(CONFIG_PMP_NO_LOCK_GLOBAL, (0x0), (PMP_L));

		set_pmp_entry(&index, perm, (uintptr_t)__gcov_bss_start, (size_t)__gcov_bss_size,
			      pmp_addr, pmp_cfg, ARRAY_SIZE(pmp_addr));
	}
#endif

	/* SoC-specific PMP regions defined via iterable sections */
	STRUCT_SECTION_FOREACH(pmp_soc_region, region) {
		uintptr_t start = (uintptr_t)region->start;
		size_t size = (uintptr_t)region->end - start;

		if (size > 0) {
			set_pmp_entry(&index, region->perm | COND_CODE_1(CONFIG_PMP_NO_LOCK_GLOBAL,
								 (0x0), (PMP_L)), start,
									  size, pmp_addr, pmp_cfg,
									  PMP_USABLE_SLOTS);
		}
	}

#ifdef CONFIG_PMP_STACK_GUARD
#ifdef CONFIG_MULTITHREADING
	/* clang-format off */
	/*
	 * Set the stack guard for this CPU's IRQ stack by making the bottom
	 * addresses inaccessible. This will never change so we do it here.
	 */
	set_pmp_entry(&index, PMP_NONE | COND_CODE_1(CONFIG_PMP_NO_LOCK_GLOBAL, (0x0), (PMP_L)),
		      (uintptr_t)z_interrupt_stacks[_current_cpu->id],
		      Z_RISCV_STACK_GUARD_SIZE,
		      pmp_addr, pmp_cfg, PMP_USABLE_SLOTS);
#else
	/* Without multithreading setup stack guards for IRQ and main stacks */
	set_pmp_entry(&index, PMP_NONE | COND_CODE_1(CONFIG_PMP_NO_LOCK_GLOBAL, (0x0), (PMP_L)),
		      (uintptr_t)z_interrupt_stacks,
		      Z_RISCV_STACK_GUARD_SIZE,
		      pmp_addr, pmp_cfg, PMP_USABLE_SLOTS);

	set_pmp_entry(&index, PMP_NONE | COND_CODE_1(CONFIG_PMP_NO_LOCK_GLOBAL, (0x0), (PMP_L)),
		      (uintptr_t)z_main_stack,
		      Z_RISCV_STACK_GUARD_SIZE,
		      pmp_addr, pmp_cfg, PMP_USABLE_SLOTS);
	/* clang-format on */

#endif /* CONFIG_MULTITHREADING */
#ifdef CONFIG_SMP
	unsigned int irq_index = index;
#endif /* CONFIG_SMP */
#endif

#ifdef CONFIG_MEM_ATTR
	/*
	 * Set the memory attribute region as temporary PMP entries for early
	 * kernel initialization. This provides essential protection before
	 * the kernel mode memory attribute permission is fully operational.
	 */
	attr_cnt = set_pmp_mem_attr(&index, pmp_addr, pmp_cfg, PMP_USABLE_SLOTS);
#endif /* CONFIG_MEM_ATTR */

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL
	/*
	 * This early, we want to protect unlock PMP entries as soon as
	 * possible. But we need a temporary default "catch all" PMP entry for
	 * MPRV to work. Later on, this entry will be set for each thread by
	 * z_riscv_pmp_kernelmode_prepare().
	 */
	set_pmp_mprv_catchall(&index, pmp_addr, pmp_cfg, ARRAY_SIZE(pmp_addr));

	/* And forget about that last entry as we won't need it later */
	index--;
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL */

	/*
	 * Write entries to PMP regs.
	 * Because CONFIG_PMP_DATA_EXECUTION_PREVENTION uses the last one, we always write
	 * all entries during one-time initialization.
	 */
	write_pmp_entries(0, CONFIG_PMP_SLOTS, false, pmp_addr, pmp_cfg, ARRAY_SIZE(pmp_addr));

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/* Activate our non-locked PMP entries for m-mode */
	csr_clear(mstatus, MSTATUS_MPP);
	csr_set(mstatus, MSTATUS_MPRV);
#endif

#ifdef CONFIG_SMP
#ifdef CONFIG_PMP_STACK_GUARD
	/*
	 * The IRQ stack guard area is different for each CPU.
	 * Make sure TOR entry sharing won't be attempted with it by
	 * remembering a bogus address for those entries.
	 */
	pmp_addr[irq_index - 1] = -1L;
#endif

	/* Make sure secondary CPUs produced the same values */
	if (global_pmp_end_index[M_MODE] != 0) {
		__ASSERT(global_pmp_end_index[M_MODE] == index, "");
		__ASSERT(global_pmp_cfg[index / PMPCFG_STRIDE] == pmp_cfg[index / PMPCFG_STRIDE],
			 "");
		__ASSERT(global_pmp_last_addr[M_MODE] == pmp_addr[index - 1], "");
	}
#endif

	memcpy(global_pmp_cfg, pmp_cfg, sizeof(pmp_cfg));
	global_pmp_last_addr[M_MODE] = pmp_addr[index - 1];
	global_pmp_end_index[M_MODE] = index;

#ifdef CONFIG_USERSPACE
	global_pmp_last_addr[U_MODE] = pmp_addr[index - attr_cnt - 1];
	global_pmp_end_index[U_MODE] = index - attr_cnt;
#endif /* CONFIG_USERSPACE */

#if defined(CONFIG_MEM_ATTR) && defined(CONFIG_USERSPACE)
	/*
	 * Copy the memory attribute pmpaddr entries to the global buffer.
	 * These kernel mode pmpaddr entries are saved for restoration when
	 * switching back from user mode.
	 */
	memcpy(mem_attr_pmp_addr, &pmp_addr[global_pmp_end_index[U_MODE]],
	       attr_cnt * PMPCFG_STRIDE);
#endif

	if (PMP_DEBUG_DUMP) {
		dump_pmp_regs("initial register dump");
	}
}

/**
 * @Brief Initialize the per-thread PMP register copy with global values.
 */
#if defined(CONFIG_PMP_KERNEL_MODE_DYNAMIC) || defined(CONFIG_USERSPACE)
static inline unsigned int z_riscv_pmp_thread_init(enum pmp_mode mode,
						   unsigned long *pmp_addr, unsigned long *pmp_cfg,
						   unsigned int index_limit)
{
	ARG_UNUSED(index_limit);

	/*
	 * Retrieve the pmpcfg register with partial content from global entries.
	 */
	memcpy(pmp_cfg, global_pmp_cfg, sizeof(global_pmp_cfg));

	/*
	 * Retrieve the pmpaddr value matching the last global PMP slot.
	 * This is so that set_pmp_entry() can safely attempt TOR with it.
	 */
	unsigned int pmp_end_index = global_pmp_end_index[mode];

	pmp_addr[pmp_end_index - 1] = global_pmp_last_addr[mode];

#if defined(CONFIG_MEM_ATTR) && defined(CONFIG_USERSPACE)
	/*
	 * This block restores the PMP entries used for memory attributes (set in
	 * mem_attr_pmp_addr) that were overwritten when switching from user mode
	 * back to kernel mode. It only applies when running in M_MODE pmp mode.
	 */
	if (mode == M_MODE) {
		memcpy(&pmp_addr[global_pmp_end_index[U_MODE]], mem_attr_pmp_addr,
		       (global_pmp_end_index[M_MODE] - global_pmp_end_index[U_MODE]) *
			       PMPCFG_STRIDE);
	}
#endif

	return pmp_end_index;
}
#endif

#if defined(CONFIG_USERSPACE) && defined(CONFIG_PMP_DATA_EXECUTION_PREVENTION)
/*
 * Because the last register needs to be locked to apply to kernel
 * threads, we cannot remove it before changing to userspace. To prevent
 * user threads from having access to all data, put a region above it
 * without any permission before switching to user mode.
 *
 * This needs to be cleared when returning from userspace, because PMP
 * will stop evaluating when hitting the first configured region that
 * matches the address, even if it does not apply because it is not
 * locked and it is running in M mode.
 *
 * The blocker always uses the second to last slot. Its CSR numbers are
 * macros: csr_*_imm() pass them as asm immediates, which GCC cannot
 * derive from const variables when optimizations are off.
 */
#define PMP_BLOCKER_SLOT     (CONFIG_PMP_SLOTS - 2)
/* PMPADDR CSR for this slot */
#define PMP_BLOCKER_ADDR_CSR (CSR_PMPADDR_BASE + PMP_BLOCKER_SLOT)
/* PMPCFG CSR containing this slot */
#define PMP_BLOCKER_CFG_CSR                                                                        \
	(CSR_PMPCFG_BASE + (RV_REGSIZE / 4) * (PMP_BLOCKER_SLOT / PMPCFG_STRIDE))

static void set_userspace_blocker(bool set)
{
	/* Shift position of our index within PMPCFG CSR */
	const unsigned long pmp_cfg_csr_byte_shift = (PMP_BLOCKER_SLOT % PMPCFG_STRIDE) * 8;
	unsigned long pmp_addr;
	unsigned long pmp_cfg;
	uint8_t pmp_cfg_byte;

	if (set) {
		pmp_addr = PMP_ADDR_NAPOT(0, 0);
		pmp_cfg_byte = PMP_NONE | PMP_NAPOT;
	} else {
		pmp_addr = 0;
		pmp_cfg_byte = 0;
	}

	/* Write PMPADDR CSR */
	csr_write_imm(PMP_BLOCKER_ADDR_CSR, pmp_addr);
	/* Read PMPCFG CSR, clear byte position of our index, add new value at the
	 * position, and write everything back
	 */
	pmp_cfg = csr_read_imm(PMP_BLOCKER_CFG_CSR);
	pmp_cfg &= ~(0xFFUL << pmp_cfg_csr_byte_shift);
	pmp_cfg |= ((unsigned long)pmp_cfg_byte << pmp_cfg_csr_byte_shift);
	csr_write_imm(PMP_BLOCKER_CFG_CSR, pmp_cfg);
}
#endif /* CONFIG_USERSPACE && CONFIG_PMP_DATA_EXECUTION_PREVENTION */

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
#if defined(CONFIG_PMP_STACK_GUARD) && defined(CONFIG_MULTITHREADING)
/**
 * @brief Start address of the stack guard of a thread.
 */
uintptr_t z_riscv_pmp_stack_guard_start(struct k_thread *thread)
{
#ifdef CONFIG_USERSPACE
	if (thread->arch.priv_stack_start != 0) {
		return thread->arch.priv_stack_start;
	}

	if (z_stack_is_user_capable(thread->stack_obj)) {
		return thread->stack_info.start - K_THREAD_STACK_RESERVED;
	}
#endif /* CONFIG_USERSPACE */

	return thread->stack_info.start - K_KERNEL_STACK_RESERVED;
}
#endif /* CONFIG_PMP_STACK_GUARD && CONFIG_MULTITHREADING */

/**
 * @brief Prepare the PMP kernelmode content for given thread.
 *
 * This is called once during new thread creation.
 */
void z_riscv_pmp_kernelmode_prepare(struct k_thread *thread)
{
	unsigned int index = z_riscv_pmp_thread_init(M_MODE, PMP_M_MODE(thread));

#if defined(CONFIG_PMP_STACK_GUARD) && defined(CONFIG_MULTITHREADING)
	/* make the bottom addresses of our stack inaccessible */
	set_pmp_entry(&index, PMP_NONE, z_riscv_pmp_stack_guard_start(thread),
		      Z_RISCV_STACK_GUARD_SIZE, PMP_M_MODE(thread));
#endif /* CONFIG_PMP_STACK_GUARD */

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL
	set_pmp_mprv_catchall(&index, PMP_M_MODE(thread));
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL */

	/* remember how many entries we use */
	thread->arch.m_mode_pmp_end_index = index;
}

/**
 * @brief Write PMP kernel mode content to actual PMP registers
 *
 * This is called on every context switch.
 */
void z_riscv_pmp_kernelmode_enable(struct k_thread *thread)
{
	unsigned int global_end_index;

	LOG_DBG("pmp_kernelmode_enable for thread %p", thread);

	/*
	 * Disable (non-locked) PMP entries for m-mode while we update them.
	 * While at it, also clear MSTATUS_MPP as it must be cleared for
	 * MSTATUS_MPRV to be effective later.
	 */
	csr_clear(mstatus, MSTATUS_MPRV | MSTATUS_MPP);

#ifdef CONFIG_USERSPACE
	global_end_index = global_pmp_end_index[U_MODE];
#else
	global_end_index = global_pmp_end_index[M_MODE];
#endif /* CONFIG_USERSPACE */

	/* Write our m-mode MPP entries */
	if (thread->arch.m_mode_pmp_end_index > global_end_index) {
		write_pmp_entries(global_end_index, thread->arch.m_mode_pmp_end_index,
				  false /* no need to clear to the end */, PMP_M_MODE(thread));
	}

#if defined(CONFIG_PMP_DATA_EXECUTION_PREVENTION) && defined(CONFIG_USERSPACE)
	set_userspace_blocker(false);
#endif /* CONFIG_PMP_DATA_EXECUTION_PREVENTION && CONFIG_USERSPACE */

	if (PMP_DEBUG_DUMP) {
		dump_pmp_regs("m-mode register dump");
	}

	/* Activate our non-locked PMP entries in m-mode */
	csr_set(mstatus, MSTATUS_MPRV);
}

/**
 * @brief Remove PMP kernel mode content to actual PMP registers
 */
void z_riscv_pmp_kernelmode_disable(void)
{
#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL
	unsigned long pmp_addr[CONFIG_PMP_SLOTS];
	unsigned long pmp_cfg[CONFIG_PMP_SLOTS / PMPCFG_STRIDE];
	unsigned int index = global_pmp_end_index[M_MODE];

	/* Retrieve the pmpaddr value matching the last global PMP slot. */
	pmp_addr[index - 1] = global_pmp_last_addr[M_MODE];
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL */

	/* Disable (non-locked) PMP entries for m-mode while we update them. */
	csr_clear(mstatus, MSTATUS_MPRV);

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL
	/*
	 * Set a temporary default "catch all" PMP entry for MPRV to work,
	 * except for the global locked entries.
	 */
	set_pmp_mprv_catchall(&index, pmp_addr, pmp_cfg, ARRAY_SIZE(pmp_addr));

	/* Write "catch all" entry and clear unlocked entries to PMP regs. */
	write_pmp_entries(global_pmp_end_index[M_MODE], index,
			  true, pmp_addr, pmp_cfg, ARRAY_SIZE(pmp_addr));

	if (PMP_DEBUG_DUMP) {
		dump_pmp_regs("catch all register dump");
	}
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC_CATCHALL */
}
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */

#ifdef CONFIG_USERSPACE

/**
 * @brief Initialize the usermode portion of the PMP configuration.
 *
 * This is called once during new thread creation.
 */
void z_riscv_pmp_usermode_init(struct k_thread *thread)
{
	/* Only indicate that the u-mode PMP is not prepared yet */
	thread->arch.u_mode_pmp_end_index = 0;
}

/**
 * @brief Prepare the u-mode PMP content for given thread.
 *
 * This is called once before making the transition to usermode.
 */
void z_riscv_pmp_usermode_prepare(struct k_thread *thread)
{
	unsigned int index = z_riscv_pmp_thread_init(U_MODE, PMP_U_MODE(thread));

	LOG_DBG("pmp_usermode_prepare for thread %p", thread);

	/* Map the usermode stack */
	set_pmp_entry(&index, PMP_R | PMP_W,
		      thread->stack_info.start, thread->stack_info.size,
		      PMP_U_MODE(thread));

	thread->arch.u_mode_pmp_domain_offset = index;
	thread->arch.u_mode_pmp_end_index = index;
	thread->arch.u_mode_pmp_update_nr = 0;
}

/**
 * @brief Convert partition information into PMP entries
 */
static void resync_pmp_domain(struct k_thread *thread,
			      struct k_mem_domain *domain)
{
	unsigned int index = thread->arch.u_mode_pmp_domain_offset;
	int p_idx, remaining_partitions;
	bool ok;

	k_spinlock_key_t key = k_spin_lock(&z_mem_domain_lock);

	remaining_partitions = domain->num_partitions;
	for (p_idx = 0; remaining_partitions > 0; p_idx++) {
		struct k_mem_partition *part = &domain->partitions[p_idx];

		if (part->size == 0) {
			/* skip empty partition */
			continue;
		}

		remaining_partitions--;

		if (part->size < 4) {
			/* * 4 bytes is the minimum we can map */
			LOG_ERR("non-empty partition too small");
			__ASSERT(false, "");
			continue;
		}

#ifdef CONFIG_MEM_ATTR
		/*
		 * Determine whether the partition is covered by a memory
		 * attribute region.
		 *
		 * Constraint due to number of PMP entry limitation:
		 * The logic asserts against any cases that requires splitting
		 * a partition into multiple permissions, such as partial
		 * overlap or the partition fully containing the memory
		 * attribute region but not fully match.
		 *
		 * Supported cases:
		 * 1. Partition excludes all memory attribute regions
		 *    The partition's permission is applied directly.
		 * 2. Partition is contained in a memory attribute region:
		 *    The partition's permission is masked with the memory
		 *    attribute.
		 */
		const struct mem_attr_region_t *region;
		uint8_t attr_mask = PMP_R | PMP_W | PMP_X;

		for (int idx = 0; idx < mem_attr_get_regions(&region); idx++) {
			uintptr_t dt_start = (uintptr_t)(region[idx].dt_addr);
			uintptr_t dt_end = dt_start + (size_t)(region[idx].dt_size);
			bool covered = false;

			/* No overlap at all, skip this memory region */
			if ((part->start + part->size) <= dt_start || part->start >= dt_end) {
				continue;
			}

			/* Check if the partition is contained in the memory attribute region. */
			covered = part->start >= dt_start && (part->start + part->size) <= dt_end;
			__ASSERT(covered, "No allowed partition partially overlaps memory region");

			attr_mask = DT_MEM_RISCV_TO_PMP_PERM(region[idx].dt_attr);
			break;
		}

		ok = set_pmp_entry(&index, part->attr.pmp_attr & attr_mask, part->start, part->size,
				   PMP_U_MODE(thread));
#else
		ok = set_pmp_entry(&index, part->attr.pmp_attr, part->start, part->size,
				   PMP_U_MODE(thread));
#endif

		/*
		 * The available slot count is an optimistic estimate (see
		 * arch_mem_domain_max_partitions_get), so a domain may hold more
		 * partitions than fit in this thread's remaining PMP entries. If we
		 * run out, stop programming rather than asserting: the thread runs
		 * with the partitions that fit and faults - only that thread - on an
		 * access to an unmapped one, which is recoverable, whereas an assert
		 * here runs during a context switch and takes down the whole system.
		 */
		if (!ok) {
			LOG_ERR("no PMP slot left for %d remaining partitions in domain %p",
				remaining_partitions + 1, domain);
			break;
		}
	}

	thread->arch.u_mode_pmp_end_index = index;
	thread->arch.u_mode_pmp_update_nr = domain->arch.pmp_update_nr;

	k_spin_unlock(&z_mem_domain_lock, key);
}

/**
 * @brief Write PMP usermode content to actual PMP registers
 *
 * This is called on every context switch.
 */
void z_riscv_pmp_usermode_enable(struct k_thread *thread)
{
	struct k_mem_domain *domain = thread->mem_domain_info.mem_domain;

	LOG_DBG("pmp_usermode_enable for thread %p with domain %p", thread, domain);

	if (thread->arch.u_mode_pmp_end_index == 0) {
		/* z_riscv_pmp_usermode_prepare() has not been called yet */
		return;
	}

	if (thread->arch.u_mode_pmp_update_nr != domain->arch.pmp_update_nr) {
		/*
		 * Resynchronize our PMP entries with
		 * the latest domain partition information.
		 */
		resync_pmp_domain(thread, domain);
	}

#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	/* Make sure m-mode PMP usage is disabled before we reprogram it */
	csr_clear(mstatus, MSTATUS_MPRV);
#endif

	/* clang-format off */
	/* Write our u-mode MPP entries */
	write_pmp_entries(global_pmp_end_index[U_MODE],
			  thread->arch.u_mode_pmp_end_index,
			  true /* must clear to the end */,
			  PMP_U_MODE(thread));
	/* clang-format on */

#ifdef CONFIG_PMP_DATA_EXECUTION_PREVENTION
	set_userspace_blocker(true);
#endif /* CONFIG_PMP_DATA_EXECUTION_PREVENTION */

	if (PMP_DEBUG_DUMP) {
		dump_pmp_regs("u-mode register dump");
	}
}

int arch_mem_domain_max_partitions_get(void)
{
	int available_pmp_slots = PMP_USABLE_SLOTS;

	/* remove those slots dedicated to global entries */
	available_pmp_slots -= global_pmp_end_index[U_MODE];

	/*
	 * User thread stack mapping:
	 * 1 slot if CONFIG_MPU_REQUIRES_POWER_OF_TWO_ALIGNMENT=y,
	 * most likely 2 slots otherwise.
	 */
	available_pmp_slots -=
		IS_ENABLED(CONFIG_MPU_REQUIRES_POWER_OF_TWO_ALIGNMENT) ? 1 : 2;

	/*
	 * Each partition may require either 1 or 2 PMP slots depending
	 * on a couple factors that are not known in advance. Even when
	 * arch_mem_domain_partition_add() is called, we can't tell if a
	 * given partition will fit in the remaining PMP slots of an
	 * affected thread if it hasn't executed in usermode yet.
	 *
	 * Give the most optimistic answer here (which should be pretty
	 * accurate if CONFIG_MPU_REQUIRES_POWER_OF_TWO_ALIGNMENT=y) and be
	 * prepared to deny availability in resync_pmp_domain() if this
	 * estimate was too high.
	 */
	return available_pmp_slots;
}

int arch_mem_domain_init(struct k_mem_domain *domain)
{
	domain->arch.pmp_update_nr = 0;
	return 0;
}

int arch_mem_domain_partition_add(struct k_mem_domain *domain,
				  uint32_t partition_id)
{
	ARG_UNUSED(partition_id);

	/* Force resynchronization for every thread using this domain */
	domain->arch.pmp_update_nr += 1;
	return 0;
}

int arch_mem_domain_partition_remove(struct k_mem_domain *domain,
				     uint32_t partition_id)
{
	ARG_UNUSED(partition_id);

	/* Force resynchronization for every thread using this domain */
	domain->arch.pmp_update_nr += 1;
	return 0;
}

int arch_mem_domain_thread_add(struct k_thread *thread)
{
	/* Force resynchronization for this thread */
	thread->arch.u_mode_pmp_update_nr = 0;
	return 0;
}

int arch_mem_domain_thread_remove(struct k_thread *thread)
{
	ARG_UNUSED(thread);

	return 0;
}

void arch_mem_domain_apply_current(void)
{
	unsigned int key = arch_irq_lock();

	/* the kernel runs behind the user view of the PMP: rewrite it before carrying on */
	z_riscv_pmp_usermode_enable(_current);
#ifdef CONFIG_PMP_KERNEL_MODE_DYNAMIC
	z_riscv_pmp_kernelmode_enable(_current);
#endif /* CONFIG_PMP_KERNEL_MODE_DYNAMIC */
	arch_irq_unlock(key);
}
#define IS_WITHIN(inner_start, inner_size, outer_start, outer_size) \
	((inner_start) >= (outer_start) && (inner_size) <= (outer_size) && \
	 ((inner_start) - (outer_start)) <= ((outer_size) - (inner_size)))

int arch_buffer_validate(const void *addr, size_t size, int write)
{
	uintptr_t start = (uintptr_t)addr;
	int ret = -1;

	/* Check if this is on the stack */
	if (IS_WITHIN(start, size,
		      _current->stack_info.start, _current->stack_info.size)) {
		return 0;
	}

	/* Check if this is within the global read-only area */
	if (!write) {
		uintptr_t ro_start = (uintptr_t)__rom_region_start;
		size_t ro_size = (size_t)__rom_region_size;

		if (IS_WITHIN(start, size, ro_start, ro_size)) {
			return 0;
		}

		/*
		 * On SoCs whose flash-mapped read-only data lives in a window
		 * separate from the executable text (so __rom_region only spans
		 * the text), the rodata - which holds const data and string
		 * literals passed to syscalls - is covered by its own globally
		 * readable region. Accept it here too.
		 */
		uintptr_t rodata_start = (uintptr_t)__rodata_region_start;
		uintptr_t rodata_end = (uintptr_t)__rodata_region_end;

		if (rodata_end > rodata_start &&
		    IS_WITHIN(start, size, rodata_start, rodata_end - rodata_start)) {
			return 0;
		}
	}

	/* Look for a matching partition in our memory domain */
	struct k_mem_domain *domain = _current->mem_domain_info.mem_domain;
	int p_idx, remaining_partitions;
	k_spinlock_key_t key = k_spin_lock(&z_mem_domain_lock);

	remaining_partitions = domain->num_partitions;
	for (p_idx = 0; remaining_partitions > 0; p_idx++) {
		struct k_mem_partition *part = &domain->partitions[p_idx];

		if (part->size == 0) {
			/* unused partition */
			continue;
		}

		remaining_partitions--;

		if (!IS_WITHIN(start, size, part->start, part->size)) {
			/* unmatched partition */
			continue;
		}

		/* partition matched: determine access result */
		if ((part->attr.pmp_attr & (write ? PMP_W : PMP_R)) != 0) {
			ret = 0;
		}
		break;
	}

	k_spin_unlock(&z_mem_domain_lock, key);
	return ret;
}

#endif /* CONFIG_USERSPACE */
