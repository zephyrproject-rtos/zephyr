/*
 * Copyright (c) 2023 Intel Corporation
 * Copyright (c) 2024 Arduino SA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/util.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/llext/loader.h>
#include <zephyr/llext/llext.h>
#include <zephyr/arch/common/instr_mem.h>
#include <zephyr/kernel.h>
#include <zephyr/cache.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

#include <string.h>

#include "llext_priv.h"
#include "llext_mem.h"

#ifdef CONFIG_LLEXT_HEAP_DYNAMIC
bool llext_heap_inited;
#endif

/* AArch64 ADRP page, independent of the MMU granule */
#define LLEXT_ADRP_PAGE_SIZE 4096U

/* PMP granularity is only defined when RISC-V PMP is built in. */
#ifdef CONFIG_PMP_GRANULARITY
#define LLEXT_PMP_GRANULARITY CONFIG_PMP_GRANULARITY
#else
#define LLEXT_PMP_GRANULARITY 1
#endif

/*
 * Initialize the memory partition associated with the specified memory region
 */
static void llext_init_mem_part(struct llext *ext, enum llext_mem mem_idx,
			uintptr_t start, size_t len)
{
#ifdef CONFIG_USERSPACE
	if (mem_idx < LLEXT_MEM_PARTITIONS) {
		ext->mem_parts[mem_idx].start = start;
		ext->mem_parts[mem_idx].size = len;

		switch (mem_idx) {
		case LLEXT_MEM_TEXT:
#ifdef CONFIG_LLEXT_VENEERS
		case LLEXT_MEM_VENEER:
#endif
			ext->mem_parts[mem_idx].attr = K_MEM_PARTITION_P_RX_U_RX;
			break;
		case LLEXT_MEM_DATA:
		case LLEXT_MEM_BSS:
			ext->mem_parts[mem_idx].attr = K_MEM_PARTITION_P_RW_U_RW;
			break;
		case LLEXT_MEM_RODATA:
			ext->mem_parts[mem_idx].attr = K_MEM_PARTITION_P_RO_U_RO;
			break;
		default:
			break;
		}
	}
#endif

	LOG_DBG("region %d: start %#zx, size %zd", mem_idx, (size_t)start, len);
}

static bool llext_ptr_in_dyn_image(const struct llext *ext, const void *ptr)
{
	uintptr_t addr = (uintptr_t)ptr;

	return llext_has_et_dyn_image(ext) && addr >= ext->dyn_base &&
	       addr < ext->dyn_base + ext->dyn_span;
}

static bool llext_et_dyn_image_region(const struct llext_loader *ldr, enum llext_mem mem_idx)
{
	const elf_shdr_t *region = ldr->sects + mem_idx;

	switch (mem_idx) {
	case LLEXT_MEM_TEXT:
	case LLEXT_MEM_DATA:
	case LLEXT_MEM_RODATA:
	case LLEXT_MEM_BSS:
	case LLEXT_MEM_EXPORT:
	case LLEXT_MEM_PREINIT:
	case LLEXT_MEM_INIT:
	case LLEXT_MEM_FINI:
		break;
	default:
		return false;
	}

	return region->sh_type != SHT_NULL && region->sh_size != 0U &&
	       (region->sh_flags & SHF_ALLOC) != 0U;
}

static int llext_write_region(struct llext_loader *ldr, struct llext *ext, enum llext_mem mem_idx)
{
	elf_shdr_t *region = ldr->sects + mem_idx;
	uintptr_t base = (uintptr_t)ext->mem[mem_idx];
	size_t offset = region->sh_offset;
	size_t length = region->sh_size;
	/* The ET_DYN image is zeroed on allocation and padding may overlap a neighbor. */
	bool zero = !llext_ptr_in_dyn_image(ext, ext->mem[mem_idx]);
	int ret;

	if (region->sh_type == SHT_NOBITS) {
		if (zero) {
			memset(ext->mem[mem_idx], 0, region->sh_size);
		}
		return 0;
	}

	if (region->sh_flags & SHF_ALLOC) {
		size_t prepad = region->sh_info;

		if (zero) {
			memset((void *)base, 0, prepad);
		}
		base += prepad;
		offset += prepad;
		length -= prepad;
	}

	ret = llext_seek(ldr, offset);
	if (ret != 0) {
		return ret;
	}

	return llext_read(ldr, (void *)base, length);
}

/* One buffer, so PC-relative text-to-GOT distances stay intact. */
static int llext_prepare_et_dyn_image(struct llext_loader *ldr, struct llext *ext)
{
	uintptr_t vma_lo = UINTPTR_MAX;
	uintptr_t vma_hi = 0;
	size_t align = 4;

	if (IS_ENABLED(CONFIG_HARVARD)) {
		LOG_ERR("ET_DYN shared libraries are not supported on Harvard architectures");
		return -ENOTSUP;
	}

	for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_COUNT; mem_idx++) {
		elf_shdr_t *region = ldr->sects + mem_idx;

		if (!llext_et_dyn_image_region(ldr, mem_idx)) {
			continue;
		}
		if (region->sh_size > UINTPTR_MAX - region->sh_addr) {
			LOG_ERR("ET_DYN region %d end overflows", mem_idx);
			return -ENOEXEC;
		}
		if (region->sh_addr < vma_lo) {
			vma_lo = region->sh_addr;
		}
		if (region->sh_addr + region->sh_size > vma_hi) {
			vma_hi = region->sh_addr + region->sh_size;
		}
		if (region->sh_addralign > align) {
			align = region->sh_addralign;
		}
	}

	if (vma_lo == UINTPTR_MAX || vma_hi <= vma_lo) {
		LOG_ERR("ET_DYN file has no allocatable program sections");
		return -ENOEXEC;
	}

	/* ADRP needs the link VMA's offset in its 4 KiB page. */
	if (IS_ENABLED(CONFIG_ARM64)) {
		align = MAX(align, LLEXT_ADRP_PAGE_SIZE);
	}
	if (IS_ENABLED(CONFIG_MMU)) {
		align = MAX(align, LLEXT_PAGE_SIZE);
	}

	uintptr_t map_lo = ROUND_DOWN(vma_lo, align);
	size_t span = (size_t)(vma_hi - map_lo);

	if (IS_ENABLED(CONFIG_MMU)) {
		if (span > SIZE_MAX - (LLEXT_PAGE_SIZE - 1)) {
			LOG_ERR("ET_DYN image span %#zx too large", span);
			return -ENOEXEC;
		}
		span = ROUND_UP(span, LLEXT_PAGE_SIZE);
	}

	for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_COUNT; mem_idx++) {
		const elf_shdr_t *region = ldr->sects + mem_idx;
		size_t off = region->sh_addr - map_lo;

		if (llext_et_dyn_image_region(ldr, mem_idx) &&
		    (off > span || region->sh_size > span - off)) {
			LOG_ERR("ET_DYN region %d does not fit the image", mem_idx);
			return -ENOEXEC;
		}
	}

	size_t bytes = span;

#ifdef CONFIG_LLEXT_HEAP_MEMBLK
	if (bytes > SIZE_MAX - (CONFIG_LLEXT_HEAP_MEMBLK_BLOCK_SIZE - 1)) {
		LOG_ERR("ET_DYN image span %#zx too large", span);
		return -ENOEXEC;
	}
	bytes = ROUND_UP(bytes, CONFIG_LLEXT_HEAP_MEMBLK_BLOCK_SIZE);
#endif

	void *raw = llext_aligned_alloc_instr(ext, align, bytes);

	if (raw == NULL) {
		LOG_ERR("Failed to allocate %zu bytes for ET_DYN image", bytes);
		return -ENOMEM;
	}

	/* Aligned alloc already matches map_lo's congruence class (0 mod align). */
	memset(raw, 0, span);

	ext->dyn_base = (uintptr_t)raw;
	ext->dyn_link_vma = map_lo;
	ext->dyn_span = span;
	ext->alloc_size += bytes;

	for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_COUNT; mem_idx++) {
		if (!llext_et_dyn_image_region(ldr, mem_idx)) {
			continue;
		}

		ext->mem[mem_idx] = (uint8_t *)raw + (ldr->sects[mem_idx].sh_addr - map_lo);
		ext->mem_on_heap[mem_idx] = false;
	}

	LOG_DBG("ET_DYN image base %p span %#zx (linked VMA %#zx)", raw, span, (size_t)vma_lo);

	return 0;
}

/*
 * Calculate the minimum size and alignment that can satisfy MMU/MPU
 * requirements for a range of program-accessible memory.
 */
static void llext_protected_alloc(uintptr_t *alloc, uintptr_t *align)
{
	if (IS_ENABLED(CONFIG_MMU)) {
		/* MMU targets map memory in page-sized chunks. Round
		 * the region to multiples of those.
		 */
		*alloc = ROUND_UP(*alloc, LLEXT_PAGE_SIZE);
		*align = MAX(*align, LLEXT_PAGE_SIZE);
	} else if (IS_ENABLED(CONFIG_USERSPACE)) {
		if (IS_ENABLED(CONFIG_MPU_REQUIRES_POWER_OF_TWO_ALIGNMENT)) {
			/* Some MPU architectures (ARMv7-M, older ARC) require regions
			 * to be sized and aligned to the same power of two.
			 */
			uintptr_t block_sz = MAX(MAX(*alloc, *align),
					       MAX(LLEXT_PAGE_SIZE, LLEXT_PMP_GRANULARITY));

			block_sz = 1 << LOG2CEIL(block_sz); /* align to next power of two */
			*alloc = block_sz;
			*align = block_sz;
		} else if (IS_ENABLED(CONFIG_ARM_MPU) || IS_ENABLED(CONFIG_ARC_MPU)) {
			/* ARMv8-M and newer ARC MPUs use 32-byte alignment. */
			*alloc = ROUND_UP(*alloc, LLEXT_PAGE_SIZE);
			*align = MAX(*align, LLEXT_PAGE_SIZE);
		} else if (IS_ENABLED(CONFIG_RISCV_PMP)) {
			/* PMP ranges start and end on a granule */
			*alloc = ROUND_UP(*alloc, LLEXT_PMP_GRANULARITY);
			*align = MAX(*align, LLEXT_PMP_GRANULARITY);
		} else if (IS_ENABLED(CONFIG_XTENSA_MPU)) {
			*alloc = ROUND_UP(*alloc, LLEXT_PAGE_SIZE);
			*align = MAX(*align, LLEXT_PAGE_SIZE);
		}
	}
}

#ifdef CONFIG_LLEXT_REGION_BLOCKS
static enum llext_block llext_region_block(const elf_shdr_t *region)
{
	return (region->sh_flags & SHF_WRITE) ? LLEXT_BLOCK_RW : LLEXT_BLOCK_RX;
}

/*
 * Lay the program regions out in two blocks, executable/read-only and
 * writable, and allocate each block as one protected range.
 */
static int llext_alloc_blocks(struct llext_loader *ldr, struct llext *ext,
			      const struct llext_load_param *ldr_parm)
{
	uintptr_t size[LLEXT_BLOCK_COUNT] = {0};
	uintptr_t align[LLEXT_BLOCK_COUNT] = {0};
	uintptr_t offset[LLEXT_MEM_PARTITIONS] = {0};

	for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_PARTITIONS; mem_idx++) {
		elf_shdr_t *region = ldr->sects + mem_idx;
		enum llext_block b = llext_region_block(region);
		uintptr_t a = MAX(region->sh_addralign, 1);

		if (region->sh_size == 0 || ext->mem[mem_idx] != NULL) {
			continue;
		}
		offset[mem_idx] = ROUND_UP(size[b], a);
		size[b] = offset[mem_idx] + region->sh_size;
		align[b] = MAX(align[b], a);
	}

	ext->rw_extra_offset = 0;
	ext->rw_extra_size = ldr_parm->rw_extra;
	if (ldr_parm->rw_extra != 0) {
		/* the caller's area follows the writable regions, pointer-aligned */
		ext->rw_extra_offset = ROUND_UP(size[LLEXT_BLOCK_RW], sizeof(void *));
		size[LLEXT_BLOCK_RW] = ext->rw_extra_offset + ldr_parm->rw_extra;
		align[LLEXT_BLOCK_RW] = MAX(align[LLEXT_BLOCK_RW], sizeof(void *));
	}

	for (enum llext_block b = 0; b < LLEXT_BLOCK_COUNT; b++) {
		if (size[b] == 0) {
			continue;
		}
		llext_protected_alloc(&size[b], &align[b]);
#ifdef CONFIG_LLEXT_HEAP_MEMBLK
		size[b] = ROUND_UP(size[b], CONFIG_LLEXT_HEAP_MEMBLK_BLOCK_SIZE);
#endif
		if (b == LLEXT_BLOCK_RX) {
			ext->blocks[b] = llext_aligned_alloc_instr(ext, align[b], size[b]);
		} else {
			ext->blocks[b] = llext_aligned_alloc_data(ext, align[b], size[b]);
		}
		if (ext->blocks[b] == NULL) {
			LOG_ERR("Failed allocating %zd bytes %zd-aligned for block %d",
				(size_t)size[b], (size_t)align[b], b);
			return -ENOMEM;
		}
		ext->block_size[b] = size[b];
		ext->alloc_size += size[b];
		if ((b == LLEXT_BLOCK_RW) && (ldr_parm->rw_extra != 0)) {
			memset((uint8_t *)ext->blocks[b] + ext->rw_extra_offset, 0,
			       size[b] - ext->rw_extra_offset);
		}
#ifdef CONFIG_USERSPACE
		{
			/* one partition per block: TEXT stands for RX, DATA for RW */
			bool rx = (b == LLEXT_BLOCK_RX);
			struct k_mem_partition *part =
				&ext->mem_parts[rx ? LLEXT_MEM_TEXT : LLEXT_MEM_DATA];

			part->start = (uintptr_t)ext->blocks[b];
			part->size = size[b];
			part->attr = rx ? K_MEM_PARTITION_P_RX_U_RX : K_MEM_PARTITION_P_RW_U_RW;
		}
#endif
		LOG_DBG("block %d: start %p, size %zd", b, ext->blocks[b], (size_t)size[b]);
	}

	for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_PARTITIONS; mem_idx++) {
		elf_shdr_t *region = ldr->sects + mem_idx;

		if (region->sh_size == 0 || ext->mem[mem_idx] != NULL) {
			continue;
		}
		ext->mem[mem_idx] = (uint8_t *)ext->blocks[llext_region_block(region)] +
				    offset[mem_idx];
		ext->mem_size[mem_idx] = region->sh_size;
		ext->mem_on_heap[mem_idx] = false;
	}

	return 0;
}

static void llext_free_blocks(struct llext *ext)
{
	for (enum llext_block b = 0; b < LLEXT_BLOCK_COUNT; b++) {
		if (ext->blocks[b] == NULL) {
			continue;
		}
#ifdef CONFIG_MMU
		if (ext->mmu_permissions_set && b == LLEXT_BLOCK_RX) {
			k_mem_update_flags(ext->blocks[b], ext->block_size[b], K_MEM_PERM_RW);
		}
#endif
		if (b == LLEXT_BLOCK_RX) {
			llext_free_instr(ext, ext->blocks[b]);
		} else {
			llext_free_data(ext, ext->blocks[b]);
		}
		ext->blocks[b] = NULL;
		ext->block_size[b] = 0;
	}
	for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_PARTITIONS; mem_idx++) {
		if (!ext->mem_on_heap[mem_idx]) {
			ext->mem[mem_idx] = NULL;
		}
	}
}
#endif /* CONFIG_LLEXT_REGION_BLOCKS */

static int llext_copy_region(struct llext_loader *ldr, struct llext *ext,
			      enum llext_mem mem_idx, const struct llext_load_param *ldr_parm)
{
	int ret;
	elf_shdr_t *region = ldr->sects + mem_idx;
	uintptr_t region_alloc = region->sh_size;
	uintptr_t region_align = region->sh_addralign;

	if (!region_alloc) {
		return 0;
	}

	if (llext_ptr_in_dyn_image(ext, ext->mem[mem_idx])) {
		ext->mem_size[mem_idx] = region->sh_size;
		llext_init_mem_part(ext, mem_idx, (uintptr_t)ext->mem[mem_idx], region->sh_size);
		return llext_write_region(ldr, ext, mem_idx);
	}

	ext->mem_size[mem_idx] = region_alloc;

	/*
	 * Calculate the minimum region size and alignment that can satisfy
	 * MMU/MPU requirements. This only applies to regions that contain
	 * program-accessible data (not to string tables, for example).
	 */
	if (region->sh_flags & SHF_ALLOC) {
		llext_protected_alloc(&region_alloc, &region_align);
	}

	if (ldr->storage == LLEXT_STORAGE_WRITABLE ||           /* writable storage         */
	    (ldr->storage == LLEXT_STORAGE_PERSISTENT &&        /* || persistent storage    */
	     !(region->sh_flags & SHF_WRITE) &&                 /*    && read-only region   */
	     !(region->sh_flags & SHF_LLEXT_HAS_RELOCS))) {     /*    && no relocs to apply */
		/*
		 * Try to reuse data areas from the ELF buffer, if possible.
		 * If any of the following tests fail, a normal allocation
		 * will be attempted.
		 */
		if (region->sh_type != SHT_NOBITS) {
			/* Region has data in the file, check if peek() is supported */
			ext->mem[mem_idx] = llext_peek(ldr, region->sh_offset);
			if (ext->mem[mem_idx]) {
				if ((IS_ALIGNED(ext->mem[mem_idx], region_align) ||
				     ldr_parm->pre_located) &&
				    ((mem_idx != LLEXT_MEM_TEXT) ||
				     arch_is_instr_mem(ext->mem[mem_idx], region_alloc))) {
					/* Map this region directly to the ELF buffer */
					llext_init_mem_part(ext, mem_idx,
							    (uintptr_t)ext->mem[mem_idx],
							    region_alloc);
					ext->mem_on_heap[mem_idx] = false;
					return 0;
				}

				if ((mem_idx == LLEXT_MEM_TEXT) &&
				    !arch_is_instr_mem(ext->mem[mem_idx], region_alloc)) {
					LOG_WRN("Cannot reuse ELF buffer for region %d, not "
						"instruction memory: %p-%p",
						mem_idx, ext->mem[mem_idx],
						(void *)((uintptr_t)(ext->mem[mem_idx]) +
							 region->sh_size));
				}
				if (!IS_ALIGNED(ext->mem[mem_idx], region_align)) {
					LOG_WRN("Cannot peek region %d: %p not aligned to %#zx",
						mem_idx, ext->mem[mem_idx], (size_t)region_align);
				}
			}
		} else if (ldr_parm->pre_located
#ifdef CONFIG_LLEXT_VENEERS
		   && mem_idx != LLEXT_MEM_VENEER
#endif
		   ) {
			/*
			 * In pre-located files all regions, including BSS,
			 * are placed by the user with a linker script. No
			 * additional memory allocation is needed here.
			 */
			ext->mem[mem_idx] = NULL;
			ext->mem_on_heap[mem_idx] = false;
			return 0;
		}
	}

	if (ldr_parm->pre_located
#ifdef CONFIG_LLEXT_VENEERS
	    && mem_idx != LLEXT_MEM_VENEER
#endif
	    ) {
		/*
		 * The ELF file is supposed to be pre-located, but some
		 * regions are not accessible or not in the correct place.
		 */
		return -EFAULT;
	}

#ifdef CONFIG_LLEXT_HEAP_MEMBLK
	/* If allocating to heap, allocation must be multiple of block size */
	region_alloc = ROUND_UP(region_alloc, CONFIG_LLEXT_HEAP_MEMBLK_BLOCK_SIZE);
#endif

	/* Allocate a suitably aligned area for the region. */
	if (region->sh_flags & SHF_EXECINSTR) {
		ext->mem[mem_idx] = llext_aligned_alloc_instr(ext, region_align, region_alloc);
	} else {
		ext->mem[mem_idx] = llext_aligned_alloc_data(ext, region_align, region_alloc);
	}

	if (!ext->mem[mem_idx]) {
		LOG_ERR("Failed allocating %zd bytes %zd-aligned for region %d",
			(size_t)region_alloc, (size_t)region_align, mem_idx);
		return -ENOMEM;
	}

	ext->alloc_size += region_alloc;

	llext_init_mem_part(ext, mem_idx, (uintptr_t)ext->mem[mem_idx],
		region_alloc);

	ret = llext_write_region(ldr, ext, mem_idx);
	if (ret != 0) {
		goto err;
	}

	ext->mem_on_heap[mem_idx] = true;

	return 0;

err:
	if (region->sh_flags & SHF_EXECINSTR) {
		llext_free_instr(ext, ext->mem[mem_idx]);
	} else {
		llext_free_data(ext, ext->mem[mem_idx]);
	}
	ext->mem[mem_idx] = NULL;
	return ret;
}

int llext_copy_strings(struct llext_loader *ldr, struct llext *ext,
		       const struct llext_load_param *ldr_parm)
{
	llext_heap_reset(ext);

	int ret = llext_copy_region(ldr, ext, LLEXT_MEM_SHSTRTAB, ldr_parm);

	if (!ret) {
		ret = llext_copy_region(ldr, ext, LLEXT_MEM_STRTAB, ldr_parm);
	}

	return ret;
}

int llext_copy_regions(struct llext_loader *ldr, struct llext *ext,
		       const struct llext_load_param *ldr_parm)
{
	if (LLEXT_ET_DYN_IMAGE) {
		/* One image cannot be split into memory domain partitions. */
		if (IS_ENABLED(CONFIG_USERSPACE)) {
			LOG_ERR("ET_DYN image not supported with USERSPACE");
			return -ENOTSUP;
		}

		if (ldr_parm->pre_located) {
			LOG_ERR("ET_DYN image cannot be pre-located");
			return -ENOTSUP;
		}

		if (ldr_parm->section_detached != NULL) {
			for (unsigned int i = 0; i < ext->sect_cnt; i++) {
				if (ldr_parm->section_detached(ext->sect_hdrs + i)) {
					LOG_ERR("ET_DYN image cannot have detached section %u", i);
					return -ENOTSUP;
				}
			}
		}

		int ret = llext_prepare_et_dyn_image(ldr, ext);

		if (ret < 0) {
			return ret;
		}
	}

#ifdef CONFIG_LLEXT_REGION_BLOCKS
	if (!LLEXT_ET_DYN_IMAGE && !ldr_parm->pre_located) {
		int ret = llext_alloc_blocks(ldr, ext, ldr_parm);

		if (ret < 0) {
			return ret;
		}
		for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_PARTITIONS; mem_idx++) {
			if (ext->mem[mem_idx] == NULL || ext->mem_on_heap[mem_idx]) {
				continue;
			}
			ret = llext_write_region(ldr, ext, mem_idx);
			if (ret < 0) {
				return ret;
			}
		}
	}
#endif /* CONFIG_LLEXT_REGION_BLOCKS */

	for (enum llext_mem mem_idx = 0; mem_idx < LLEXT_MEM_COUNT; mem_idx++) {
		/* strings and block-placed regions have already been copied */
		if (ext->mem[mem_idx] && !llext_ptr_in_dyn_image(ext, ext->mem[mem_idx])) {
			continue;
		}

		int ret = llext_copy_region(ldr, ext, mem_idx, ldr_parm);

		if (ret < 0) {
			return ret;
		}
	}

	if (IS_ENABLED(CONFIG_LLEXT_LOG_LEVEL_DBG)) {
		LOG_DBG("gdb add-symbol-file flags:");
		for (int i = 0; i < ext->sect_cnt; ++i) {
			elf_shdr_t *shdr = ext->sect_hdrs + i;
			enum llext_mem mem_idx = ldr->sect_map[i].mem_idx;
			const char *name = llext_section_name(ldr, ext, shdr);

			/* only show sections mapped to program memory */
			if (mem_idx < LLEXT_MEM_EXPORT) {
				if (name == NULL) {
					LOG_WRN("-s (out of bounds section name string table "
						"index) %#zx",
						(size_t)llext_loaded_sect_ptr(ldr, ext, i));
				} else {
					LOG_DBG("-s %s %#zx", name,
						(size_t)llext_loaded_sect_ptr(ldr, ext, i));
				}
			}
		}
	}

	return 0;
}

#ifdef CONFIG_MMU
static uint32_t llext_et_dyn_page_flags(const struct llext *ext, const elf_phdr_t *phdrs,
					unsigned int phnum, uintptr_t page)
{
	/* Compare link VMAs, segment ends were checked against overflow. */
	uintptr_t vma = page - llext_et_dyn_bias(ext);
	uint32_t p_flags = 0U;

	for (unsigned int i = 0; i < phnum; i++) {
		if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0U) {
			continue;
		}

		uintptr_t start = phdrs[i].p_vaddr;
		uintptr_t end = start + phdrs[i].p_memsz;

		if (vma < end && start <= vma + (LLEXT_PAGE_SIZE - 1U)) {
			p_flags |= phdrs[i].p_flags;
		}
	}

	return p_flags;
}

static int llext_set_et_dyn_page_permissions(const struct llext *ext, const elf_phdr_t *phdrs,
					     unsigned int phnum)
{
	uintptr_t image_end = ext->dyn_base + ext->dyn_span;

	for (uintptr_t page = ext->dyn_base; page < image_end; page += LLEXT_PAGE_SIZE) {
		void *addr = (void *)page;
		uint32_t p_flags = llext_et_dyn_page_flags(ext, phdrs, phnum, page);
		uint32_t flags = 0U;
		int ret;

		if (p_flags == 0U) {
			/* Not in any segment, keep the default RW. */
			continue;
		}
		/* AArch64 will not execute a writable page. */
		if ((p_flags & PF_W) != 0U && (p_flags & PF_X) != 0U) {
			LOG_ERR("ET_DYN page %p is both writable and executable", addr);
			return -ENOEXEC;
		}

		if ((p_flags & PF_W) != 0U) {
			flags |= K_MEM_PERM_RW;
		}
		if ((p_flags & PF_X) != 0U) {
			flags |= K_MEM_PERM_EXEC;
		}

		sys_cache_data_flush_range(addr, LLEXT_PAGE_SIZE);

		ret = k_mem_update_flags(addr, LLEXT_PAGE_SIZE, flags);
		if (ret != 0) {
			LOG_ERR("Failed setting permissions of page %p: %d", addr, ret);
			return ret;
		}

		if ((flags & K_MEM_PERM_EXEC) != 0U) {
			sys_cache_instr_invd_range(addr, LLEXT_PAGE_SIZE);
		}
	}

	return 0;
}

static int llext_adjust_et_dyn_permissions(struct llext_loader *ldr, struct llext *ext)
{
	size_t phdrs_size = (size_t)ldr->hdr.e_phnum * sizeof(elf_phdr_t);
	elf_phdr_t *phdrs;
	int ret;

	if (ldr->hdr.e_phnum == 0U) {
		LOG_ERR("ET_DYN file has no program headers");
		return -ENOEXEC;
	}

	if (ldr->hdr.e_phentsize != sizeof(elf_phdr_t)) {
		LOG_ERR("Invalid program header size %u", ldr->hdr.e_phentsize);
		return -ENOEXEC;
	}

	phdrs = llext_alloc_metadata(phdrs_size);
	if (phdrs == NULL) {
		return -ENOMEM;
	}

	/* A loader may return less than requested, leaving the rest as PT_NULL. */
	memset(phdrs, 0, phdrs_size);

	ret = llext_seek(ldr, ldr->hdr.e_phoff);
	if (ret == 0) {
		ret = llext_read(ldr, phdrs, phdrs_size);
	}

	if (ret == 0) {
		for (unsigned int i = 0; i < ldr->hdr.e_phnum; i++) {
			if (phdrs[i].p_type == PT_LOAD &&
			    phdrs[i].p_memsz > UINTPTR_MAX - phdrs[i].p_vaddr) {
				LOG_ERR("PT_LOAD segment %u end overflows", i);
				ret = -ENOEXEC;
				break;
			}
		}
	}

	if (ret == 0) {
		/* llext_free_regions() restores RW on the whole image if this fails midway. */
		ext->mmu_permissions_set = true;
		ret = llext_set_et_dyn_page_permissions(ext, phdrs, ldr->hdr.e_phnum);
	}

	llext_free_metadata(phdrs);

	return ret;
}
#endif /* CONFIG_MMU */

static int llext_mem_finalize_et_dyn(struct llext_loader *ldr, struct llext *ext)
{
#ifdef CONFIG_MMU
	return llext_adjust_et_dyn_permissions(ldr, ext);
#else
	ARG_UNUSED(ldr);

	sys_cache_data_flush_range((void *)ext->dyn_base, ext->dyn_span);
	sys_cache_instr_invd_range((void *)ext->dyn_base, ext->dyn_span);

	return 0;
#endif
}

int llext_mem_finalize(struct llext_loader *ldr, struct llext *ext,
		      const struct llext_load_param *ldr_parm)
{
	if (llext_has_et_dyn_image(ext)) {
		int ret = llext_mem_finalize_et_dyn(ldr, ext);

		if (ret != 0) {
			return ret;
		}
	}

#if defined(CONFIG_MMU) && defined(CONFIG_LLEXT_REGION_BLOCKS)
	if (!ldr_parm->pre_located && (ext->blocks[LLEXT_BLOCK_RX] != NULL)) {
		void *addr = ext->blocks[LLEXT_BLOCK_RX];
		size_t size = ext->block_size[LLEXT_BLOCK_RX];
		int ret;

		sys_cache_data_flush_range(addr, size);
		ret = k_mem_update_flags(addr, size, K_MEM_PERM_EXEC);
		if (ret != 0) {
			LOG_ERR("Failed to update memory flags for the executable block: %d", ret);
			return ret;
		}
		ext->mmu_permissions_set = true;
		sys_cache_instr_invd_range(addr, size);
	}
#endif /* CONFIG_MMU && CONFIG_LLEXT_REGION_BLOCKS */

	for (int i = 0; i < LLEXT_MEM_COUNT; ++i) {
		void *addr = ext->mem[i];
		size_t size = ext->mem_size[i];
		/* a region inside a block has the block's permissions */
		bool update_perms = !ldr_parm->pre_located && ext->mem_on_heap[i];
		uint32_t flags;

		if (addr == NULL || size == 0 || llext_ptr_in_dyn_image(ext, addr)) {
			continue;
		}

#ifdef CONFIG_MMU
		size = ROUND_UP(size, LLEXT_PAGE_SIZE);
#endif

		switch (i) {
		case LLEXT_MEM_TEXT:
#ifdef CONFIG_LLEXT_VENEERS
		case LLEXT_MEM_VENEER:
#endif
			flags = K_MEM_PERM_EXEC;
			break;
		case LLEXT_MEM_RODATA:
			flags = 0;
			break;
		default:
			/* DATA/BSS etc. are already K_MEM_PERM_RW by default */
			update_perms = false;
			break;
		}

		/* Make sure changes to memory regions are flushed to RAM */
		sys_cache_data_flush_range(addr, size);

#ifdef CONFIG_MMU
		/* Final permissions must be applied before icache invalidation */
		if (update_perms) {
			int ret = k_mem_update_flags(addr, size, flags);

			if (ret != 0) {
				LOG_ERR("Failed to update memory flags for region %d: %d",
					i, ret);
				return ret;
			}
			ext->mmu_permissions_set = true;
		}
#endif

		/*
		 * New code must reach PoU (flush above) before the stale
		 * instruction lines are dropped. Pre-located text is not
		 * rewritten at load time, but the veneer table is always
		 * generated on the heap, so it must be invalidated regardless.
		 */
		if ((update_perms && (flags & K_MEM_PERM_EXEC) != 0)
#ifdef CONFIG_LLEXT_VENEERS
		    || i == LLEXT_MEM_VENEER
#endif
		    ) {
			sys_cache_instr_invd_range(addr, size);
		}
	}


#ifdef CONFIG_CACHE_MANAGEMENT
	/* Detached section caches should be synchronized in place */
	if (ldr_parm->section_detached) {
		for (int i = 0; i < ext->sect_cnt; ++i) {
			elf_shdr_t *shdr = ext->sect_hdrs + i;

			if (ldr_parm->section_detached(shdr)) {
				void *base = llext_peek(ldr, shdr->sh_offset);

				if (base == NULL) {
					LOG_ERR("Failed to access detached section %d", i);
					return -ENOEXEC;
				}

				sys_cache_data_flush_range(base, shdr->sh_size);
				if (shdr->sh_flags & SHF_EXECINSTR && !ldr_parm->pre_located) {
					sys_cache_instr_invd_range(base, shdr->sh_size);
				}
			}
		}
	}
#endif
	return 0;
}

void llext_free_regions(struct llext *ext)
{
#ifdef CONFIG_LLEXT_REGION_BLOCKS
	llext_free_blocks(ext);
#endif /* CONFIG_LLEXT_REGION_BLOCKS */

	for (int i = 0; i < LLEXT_MEM_COUNT; i++) {
#ifdef CONFIG_MMU
		if (ext->mmu_permissions_set && ext->mem_size[i] != 0 && ext->mem_on_heap[i] &&
		    !llext_ptr_in_dyn_image(ext, ext->mem[i]) &&
		    (i == LLEXT_MEM_TEXT || i == LLEXT_MEM_RODATA
#ifdef CONFIG_LLEXT_VENEERS
		     || i == LLEXT_MEM_VENEER
#endif
		     )) {
			/* restore default RAM permissions of changed regions */
			k_mem_update_flags(ext->mem[i],
					   ROUND_UP(ext->mem_size[i], LLEXT_PAGE_SIZE),
					   K_MEM_PERM_RW);
		}
#endif
		if (ext->mem_on_heap[i]) {
			LOG_DBG("freeing memory region %d", i);

			if (i == LLEXT_MEM_TEXT
#ifdef CONFIG_LLEXT_VENEERS
			    || i == LLEXT_MEM_VENEER
#endif
			    ) {
				llext_free_instr(ext, ext->mem[i]);
			} else {
				llext_free_data(ext, ext->mem[i]);
			}

			ext->mem[i] = NULL;
		}
	}

	if (llext_has_et_dyn_image(ext)) {
		LOG_DBG("freeing ET_DYN image");
#ifdef CONFIG_MMU
		if (ext->mmu_permissions_set) {
			k_mem_update_flags((void *)ext->dyn_base, ext->dyn_span, K_MEM_PERM_RW);
		}
#endif
		for (int i = 0; i < LLEXT_MEM_COUNT; i++) {
			if (llext_ptr_in_dyn_image(ext, ext->mem[i])) {
				ext->mem[i] = NULL;
			}
		}
		llext_free_instr(ext, (void *)ext->dyn_base);
		ext->dyn_base = 0;
		ext->dyn_link_vma = 0;
		ext->dyn_span = 0;
	}

	llext_heap_reset(ext);
}

int llext_add_domain(struct llext *ext, struct k_mem_domain *domain)
{
#ifdef CONFIG_USERSPACE
	int ret = 0;

	for (int i = 0; i < LLEXT_MEM_PARTITIONS; i++) {
		if (ext->mem_parts[i].size == 0) {
			continue;
		}
		ret = k_mem_domain_add_partition(domain, &ext->mem_parts[i]);
		if (ret != 0) {
			LOG_ERR("Failed adding memory partition %d to domain %p",
				i, domain);
			return ret;
		}
	}

	return ret;
#else
	return -ENOSYS;
#endif
}

int llext_remove_domain(struct llext *ext, struct k_mem_domain *domain)
{
#ifdef CONFIG_USERSPACE
	int ret = 0;

	for (int i = 0; i < LLEXT_MEM_PARTITIONS; i++) {
		if (ext->mem_parts[i].size == 0) {
			continue;
		}
		ret = k_mem_domain_remove_partition(domain, &ext->mem_parts[i]);
		if (ret != 0) {
			LOG_ERR("Failed removing memory partition %d from domain %p",
				i, domain);
			return ret;
		}
	}

	return ret;
#else
	return -ENOSYS;
#endif
}

int llext_heap_init_harvard(void *instr_mem, size_t instr_bytes, void *data_mem, size_t data_bytes)
{
#if !defined(CONFIG_LLEXT_HEAP_DYNAMIC) || !defined(CONFIG_HARVARD)
	return -ENOSYS;
#else
	if (llext_heap_inited) {
		return -EEXIST;
	}

	k_heap_init(&llext_instr_heap, instr_mem, instr_bytes);
	k_heap_init(&llext_data_heap, data_mem, data_bytes);

	llext_heap_inited = true;
	return 0;
#endif
}

int llext_heap_init(void *mem, size_t bytes)
{
#if !defined(CONFIG_LLEXT_HEAP_DYNAMIC) || defined(CONFIG_HARVARD)
	return -ENOSYS;
#else
	if (llext_heap_inited) {
		return -EEXIST;
	}

	k_heap_init(&llext_heap, mem, bytes);

	llext_heap_inited = true;
	return 0;
#endif
}

#ifdef CONFIG_LLEXT_HEAP_DYNAMIC
static int llext_loaded(struct llext *ext, void *arg)
{
	return 1;
}
#endif

int llext_heap_uninit(void)
{
#ifdef CONFIG_LLEXT_HEAP_DYNAMIC
	if (!llext_heap_inited) {
		return -EEXIST;
	}
	if (llext_iterate(llext_loaded, NULL)) {
		return -EBUSY;
	}
	llext_heap_inited = false;
	return 0;
#else
	return -ENOSYS;
#endif
}
