/*
 * Copyright (c) 2023 Intel Corporation
 * Copyright (c) 2024 Arduino SA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/util.h>
#include <zephyr/llext/elf.h>
#include <zephyr/llext/loader.h>
#include <zephyr/llext/llext.h>
#include <zephyr/llext/llext_internal.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/common/instr_mem.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

#include <string.h>

#include "llext_priv.h"

/*
 * NOTICE: Functions in this file do not clean up allocations in their error
 * paths; instead, this is performed once and for all when leaving the parent
 * `do_llext_load()` function. This approach consolidates memory management
 * in a single place, simplifying error handling and reducing the risk of
 * memory leaks.
 *
 * The following rationale applies:
 *
 * - The input `struct llext` and fields in `struct loader` are zero-filled
 *   at the beginning of the do_llext_load function, so that every pointer is
 *   set to NULL and every bool is false.
 * - If some function called by do_llext_load allocates memory, it does so by
 *   immediately writing the pointer in the `ext` and `ldr` structures.
 * - do_llext_load() will clean up the memory allocated by the functions it
 *   calls, taking into account if the load process was successful or not.
 */

static const char ELF_MAGIC[] = {0x7f, 'E', 'L', 'F'};

__weak int arch_elf_veneer_init(struct llext_loader *ldr, struct llext *ext)
{
	return 0;
}

#ifdef CONFIG_LLEXT_VENEERS
int llext_reserve_veneers(struct llext_loader *ldr, struct llext *ext,
			  bool (*needs_veneer)(uint32_t type), size_t size, size_t align)
{
	size_t n = 0;

	for (unsigned int i = 0; i < ext->sect_cnt; i++) {
		const elf_shdr_t *shdr = &ext->sect_hdrs[i];

		if ((shdr->sh_type != SHT_REL && shdr->sh_type != SHT_RELA) ||
		    shdr->sh_entsize == 0U ||
		    (ext->sect_hdrs[shdr->sh_info].sh_flags & SHF_ALLOC) == 0U) {
			continue;
		}

		for (size_t j = 0; j < shdr->sh_size / shdr->sh_entsize; j++) {
			/* r_offset and r_info are common to REL and RELA */
			elf_rela_t rel;
			elf_sym_t sym;

			if (llext_seek(ldr, shdr->sh_offset + j * shdr->sh_entsize) != 0 ||
			    llext_read(ldr, &rel, sizeof(elf_rel_t)) != 0) {
				return -EIO;
			}

			if (!needs_veneer(ELF_R_TYPE(rel.r_info))) {
				continue;
			}

			if (llext_read_symbol(ldr, ext, &rel, &sym) != 0) {
				return -EIO;
			}

			if (sym.st_shndx == SHN_UNDEF) {
				n++;
			}
		}
	}

	if (n == 0U) {
		return 0;
	}

	ldr->sects[LLEXT_MEM_VENEER].sh_size = n * size;
	ldr->sects[LLEXT_MEM_VENEER].sh_addralign = align;
	ldr->sects[LLEXT_MEM_VENEER].sh_type = SHT_NOBITS;
	ldr->sects[LLEXT_MEM_VENEER].sh_flags = SHF_ALLOC | SHF_EXECINSTR;

	LOG_DBG("Veneer table: %zu slot(s)", n);
	return 0;
}
#endif /* CONFIG_LLEXT_VENEERS */

const void *llext_loaded_sect_ptr(struct llext_loader *ldr, struct llext *ext, unsigned int sh_ndx)
{
	enum llext_mem mem_idx = ldr->sect_map[sh_ndx].mem_idx;

	if (mem_idx == LLEXT_MEM_COUNT) {
		return NULL;
	}

	if (ldr->sect_map[sh_ndx].detached) {
		return llext_peek(ldr, ext->sect_hdrs[sh_ndx].sh_offset);
	}

	return (const uint8_t *)ext->mem[mem_idx] + ldr->sect_map[sh_ndx].offset;
}

const void *llext_sect_addr(struct llext_loader *ldr, struct llext *ext, unsigned int sh_ndx)
{
	if (ldr->sect_map[sh_ndx].pre_located) {
		return (const void *)(uintptr_t)ext->sect_hdrs[sh_ndx].sh_addr;
	}

	return llext_loaded_sect_ptr(ldr, ext, sh_ndx);
}

/*
 * Load basic ELF file data
 */

static bool llext_machine_matches(elf_half machine)
{
	if (IS_ENABLED(CONFIG_ARM64)) {
		return machine == EM_AARCH64;
	}
	if (IS_ENABLED(CONFIG_ARM)) {
		return machine == EM_ARM;
	}
	if (IS_ENABLED(CONFIG_RISCV)) {
		return machine == EM_RISCV;
	}
	if (IS_ENABLED(CONFIG_X86)) {
		return machine == (IS_ENABLED(CONFIG_X86_64) ? EM_X86_64 : EM_386);
	}
	if (IS_ENABLED(CONFIG_ISA_ARCV3)) {
		return machine == (IS_ENABLED(CONFIG_64BIT) ? EM_ARC_COMPACT3_64 : EM_ARC_COMPACT3);
	}
	if (IS_ENABLED(CONFIG_ISA_ARCV2)) {
		return machine == EM_ARC_COMPACT2;
	}

	/* Other ports keep their existing acceptance rules. */
	return true;
}

static int llext_load_elf_data(struct llext_loader *ldr, struct llext *ext)
{
	int ret;

	/* read ELF header */

	ret = llext_seek(ldr, 0);
	if (ret != 0) {
		LOG_ERR("Failed to seek for ELF header");
		return ret;
	}

	ret = llext_read(ldr, &ldr->hdr, sizeof(ldr->hdr));
	if (ret != 0) {
		LOG_ERR("Failed to read ELF header");
		return ret;
	}

	/* check whether this is a valid ELF file */
	if (memcmp(ldr->hdr.e_ident, ELF_MAGIC, sizeof(ELF_MAGIC)) != 0) {
		LOG_HEXDUMP_ERR(ldr->hdr.e_ident, 16, "Invalid ELF, magic does not match");
		return -ENOEXEC;
	}

	if (ldr->hdr.e_ident[EI_DATA] !=
	    (IS_ENABLED(CONFIG_BIG_ENDIAN) ? ELFDATA2MSB : ELFDATA2LSB)) {
		LOG_ERR("ELF endianness %u does not match this build", ldr->hdr.e_ident[EI_DATA]);
		return -ENOEXEC;
	}

	if ((IS_ENABLED(CONFIG_64BIT) && ldr->hdr.e_ident[EI_CLASS] != ELFCLASS64) ||
	    (!IS_ENABLED(CONFIG_64BIT) && ldr->hdr.e_ident[EI_CLASS] != ELFCLASS32)) {
		LOG_ERR("ELF class %u does not match this build", ldr->hdr.e_ident[EI_CLASS]);
		return -ENOEXEC;
	}

	if (!llext_machine_matches(ldr->hdr.e_machine)) {
		LOG_ERR("ELF e_machine %u is not supported on this architecture",
			ldr->hdr.e_machine);
		return -ENOEXEC;
	}

	switch (ldr->hdr.e_type) {
	case ET_REL:
		LOG_DBG("Loading relocatable ELF");
		break;

	case ET_DYN:
		LOG_DBG("Loading shared ELF");
		break;

	default:
		LOG_ERR("Unsupported ELF file type %x", ldr->hdr.e_type);
		return -ENOEXEC;
	}

	/* Where ET_DYN files only load as one image, LLEXT_TYPE selects the accepted type. */
	if (IS_ENABLED(CONFIG_ARCH_HAS_LLEXT_ET_DYN) &&
	    !IS_ENABLED(CONFIG_ARCH_HAS_LLEXT_ET_DYN_SECTIONS) &&
	    ldr->hdr.e_type != (LLEXT_ET_DYN_IMAGE ? ET_DYN : ET_REL)) {
		LOG_ERR("ELF file type %x is not the selected LLEXT_TYPE", ldr->hdr.e_type);
		return -ENOEXEC;
	}

	/*
	 * Read all ELF section headers and initialize maps.  Buffers allocated
	 * below are freed when leaving do_llext_load(), so don't count them in
	 * alloc_size.
	 */

	if (ldr->hdr.e_shentsize != sizeof(elf_shdr_t)) {
		LOG_ERR("Invalid section header size %d", ldr->hdr.e_shentsize);
		return -ENOEXEC;
	}

	ext->sect_cnt = ldr->hdr.e_shnum;

	size_t sect_map_sz = ext->sect_cnt * sizeof(ldr->sect_map[0]);

	ldr->sect_map = llext_alloc_metadata(sect_map_sz);
	if (!ldr->sect_map) {
		LOG_ERR("Failed to allocate section map, size %zu", sect_map_sz);
		return -ENOMEM;
	}
	ext->alloc_size += sect_map_sz;
	for (int i = 0; i < ext->sect_cnt; i++) {
		ldr->sect_map[i].mem_idx = LLEXT_MEM_COUNT;
		ldr->sect_map[i].offset = 0;
		ldr->sect_map[i].detached = false;
		ldr->sect_map[i].pre_located = false;
	}

	ext->sect_hdrs = (elf_shdr_t *)llext_peek(ldr, ldr->hdr.e_shoff);
	if (ext->sect_hdrs) {
		ext->sect_hdrs_on_heap = false;
	} else {
		size_t sect_hdrs_sz = ext->sect_cnt * sizeof(ext->sect_hdrs[0]);

		ext->sect_hdrs_on_heap = true;
		ext->sect_hdrs = llext_alloc_metadata(sect_hdrs_sz);
		if (!ext->sect_hdrs) {
			LOG_ERR("Failed to allocate section headers, size %zu", sect_hdrs_sz);
			return -ENOMEM;
		}

		ret = llext_seek(ldr, ldr->hdr.e_shoff);
		if (ret != 0) {
			LOG_ERR("Failed to seek for section headers");
			return ret;
		}

		ret = llext_read(ldr, ext->sect_hdrs, sect_hdrs_sz);
		if (ret != 0) {
			LOG_ERR("Failed to read section headers");
			return ret;
		}
	}

	return 0;
}

/*
 * Find all relevant string and symbol tables
 */
static int llext_find_tables(struct llext_loader *ldr, struct llext *ext)
{
	int i;
	int shstrtab_ndx = ldr->hdr.e_shstrndx;
	int strtab_ndx = -1;
	int symtab_ndx = -1;

	memset(ldr->sects, 0, sizeof(ldr->sects));

	/* Find symbol table and section-name string table. */
	for (i = 0; i < ext->sect_cnt; ++i) {
		elf_shdr_t *shdr = ext->sect_hdrs + i;

		LOG_DBG("section %d at %#zx: name %d, type %d, flags %#zx, "
			"addr %#zx, align %#zx, size %zd, link %d, info %d",
			i,
			(size_t)shdr->sh_offset,
			shdr->sh_name,
			shdr->sh_type,
			(size_t)shdr->sh_flags,
			(size_t)shdr->sh_addr,
			(size_t)shdr->sh_addralign,
			(size_t)shdr->sh_size,
			shdr->sh_link,
			shdr->sh_info);

		if (shdr->sh_type == SHT_SYMTAB && ldr->hdr.e_type == ET_REL) {
			LOG_DBG("symtab at %d", i);
			symtab_ndx = i;
			strtab_ndx = shdr->sh_link;
		} else if (shdr->sh_type == SHT_DYNSYM && ldr->hdr.e_type == ET_DYN) {
			LOG_DBG("dynsym at %d", i);
			symtab_ndx = i;
			strtab_ndx = shdr->sh_link;
		} else if (shdr->sh_type == SHT_STRTAB && i == shstrtab_ndx) {
			LOG_DBG("shstrtab at %d", i);
			memcpy(&ldr->sects[LLEXT_MEM_SHSTRTAB], shdr, sizeof(*shdr));
			ldr->sect_map[i].mem_idx = LLEXT_MEM_SHSTRTAB;
		}
	}

	if (symtab_ndx >= 0) {
		elf_shdr_t *symtab = ext->sect_hdrs + symtab_ndx;

		memcpy(&ldr->sects[LLEXT_MEM_SYMTAB], symtab, sizeof(*symtab));
		ldr->sect_map[symtab_ndx].mem_idx = LLEXT_MEM_SYMTAB;
	} else {
		LOG_WRN("ELF has no symbol table, it may have been stripped");
	}

	if (strtab_ndx >= 0) {
		if (strtab_ndx >= (int)ext->sect_cnt) {
			LOG_ERR("String table index %d out of bounds, section count %u",
				strtab_ndx, ext->sect_cnt);
			return -ENOEXEC;
		}

		elf_shdr_t *strtab = ext->sect_hdrs + strtab_ndx;

		if (strtab->sh_type == SHT_STRTAB) {
			LOG_DBG("strtab at %d", strtab_ndx);
			memcpy(&ldr->sects[LLEXT_MEM_STRTAB], strtab, sizeof(*strtab));
			ldr->sect_map[strtab_ndx].mem_idx = LLEXT_MEM_STRTAB;
		}
	}

	if (!ldr->sects[LLEXT_MEM_SHSTRTAB].sh_type ||
	    !ldr->sects[LLEXT_MEM_STRTAB].sh_type ||
	    !ldr->sects[LLEXT_MEM_SYMTAB].sh_type) {
		LOG_ERR("Some sections are missing or present multiple times!");
		return -ENOEXEC;
	}

	if (ldr->sects[LLEXT_MEM_SYMTAB].sh_entsize != sizeof(elf_sym_t) ||
	    ldr->sects[LLEXT_MEM_SYMTAB].sh_size % ldr->sects[LLEXT_MEM_SYMTAB].sh_entsize != 0) {
		LOG_ERR("Invalid symbol table");
		return -ENOEXEC;
	}

	return 0;
}

/* First (bottom) and last (top) entries of a region, inclusive, for a specific field. */
#define REGION_BOT(reg, field) (size_t)(reg->field + reg->sh_info)
#define REGION_TOP(reg, field) (size_t)(reg->field + reg->sh_size - 1)

/* Check if two regions x and y have any overlap on a given field. Any shared value counts. */
#define REGIONS_OVERLAP_ON(x, y, f) \
	((REGION_BOT(x, f) <= REGION_BOT(y, f) && REGION_TOP(x, f) >= REGION_BOT(y, f)) || \
	 (REGION_BOT(y, f) <= REGION_BOT(x, f) && REGION_TOP(y, f) >= REGION_BOT(x, f)))

/*
 * Loops through all defined ELF sections and collapses those with similar
 * usage flags into LLEXT "regions", taking alignment constraints into account.
 * Checks the generated regions for overlaps and calculates the offset of each
 * section within its region.
 *
 * This information is stored in the ldr->sects and ldr->sect_map arrays.
 */
static int llext_map_sections(struct llext_loader *ldr, struct llext *ext,
			      const struct llext_load_param *ldr_parm)
{
	int i, j;
	const char *name;

	for (i = 0; i < ext->sect_cnt; ++i) {
		elf_shdr_t *shdr = ext->sect_hdrs + i;

		name = llext_section_name(ldr, ext, shdr);

		if (name == NULL) {
			LOG_ERR("section %d has out of bounds string table index %d "
				"for section name",
				i, shdr->sh_name);
			return -ENOEXEC;
		}

		if (ldr->sect_map[i].mem_idx != LLEXT_MEM_COUNT) {
			LOG_DBG("section %d name %s already mapped to region %d",
				i, name, ldr->sect_map[i].mem_idx);
			continue;
		}

		/* The ARC linker emits .heap and .stack even in shared objects. */
		if (IS_ENABLED(CONFIG_ARC) && LLEXT_ET_DYN_IMAGE && shdr->sh_type == SHT_NOBITS &&
		    (strcmp(name, ".heap") == 0 || strcmp(name, ".stack") == 0)) {
			LOG_DBG("section %d name %s skipped", i, name);
			continue;
		}

		/* Identify the section type by its flags */
		enum llext_mem mem_idx;

		switch (shdr->sh_type) {
		case SHT_NOBITS:
			mem_idx = LLEXT_MEM_BSS;
			break;
		case SHT_PROGBITS:
			if (shdr->sh_flags & SHF_EXECINSTR) {
				mem_idx = LLEXT_MEM_TEXT;
			} else if (shdr->sh_flags & SHF_WRITE) {
				mem_idx = LLEXT_MEM_DATA;
#ifdef CONFIG_LLEXT_RODATA_NO_RELOC
			} else if (strcmp(name, LLEXT_SECTION_RODATA_NO_RELOC) == 0) {
				mem_idx = LLEXT_MEM_RODATA_NO_RELOC;
#endif
			} else {
				mem_idx = LLEXT_MEM_RODATA;
			}
			break;
		case SHT_PREINIT_ARRAY:
			mem_idx = LLEXT_MEM_PREINIT;
			break;
		case SHT_INIT_ARRAY:
			mem_idx = LLEXT_MEM_INIT;
			break;
		case SHT_FINI_ARRAY:
			mem_idx = LLEXT_MEM_FINI;
			break;
		default:
			mem_idx = LLEXT_MEM_COUNT;
			break;
		}

		/*
		 * TLS sections (e.g. .tbss/.tdata) are not loaded as runtime
		 * regions in an llext: the extension executes in one of the
		 * loader's threads and shares that thread's TLS block. Local-exec
		 * references only need the symbol's thread-pointer-relative offset,
		 * which is carried in the relocation (st_value + TCB), so the
		 * section itself is never mapped. Skipping also avoids a TLS
		 * SHT_NOBITS section colliding with .bss in LLEXT_MEM_BSS.
		 */
		if (shdr->sh_flags & SHF_TLS) {
			LOG_DBG("section %d name %s is TLS, not mapped", i, name);
			continue;
		}

		/* Special exception for .exported_sym */
		if (strcmp(name, ".exported_sym") == 0) {
			mem_idx = LLEXT_MEM_EXPORT;
		}

		if (mem_idx == LLEXT_MEM_COUNT ||
		    !(shdr->sh_flags & SHF_ALLOC) ||
		    shdr->sh_size == 0) {
			LOG_DBG("section %d name %s skipped", i, name);
			continue;
		}

		switch (mem_idx) {
		case LLEXT_MEM_PREINIT:
		case LLEXT_MEM_INIT:
		case LLEXT_MEM_FINI:
			/*
			 * Validate that the section is a valid array of pointers.
			 * Both GCC and Clang may set sh_entsize to 0 (variable) or
			 * sizeof(void *). Accept both and validate size is divisible
			 * by pointer size, or allow any size if entsize is 0.
			 */
			if (shdr->sh_entsize != 0 && shdr->sh_entsize != sizeof(void *)) {
				LOG_ERR("Invalid %s array entry size %zu in section %d",
					name, (size_t)shdr->sh_entsize, i);
				return -ENOEXEC;
			}
			if (shdr->sh_entsize != 0 && (shdr->sh_size % shdr->sh_entsize != 0)) {
				LOG_ERR("Invalid %s array size %zu not multiple of entry size %zu "
					"in section %d",
					name, (size_t)shdr->sh_size,
					(size_t)shdr->sh_entsize, i);
				return -ENOEXEC;
			}
		default:
			break;
		}

		LOG_DBG("section %d name %s maps to region %d", i, name, mem_idx);

		ldr->sect_map[i].mem_idx = mem_idx;
		elf_shdr_t *region = ldr->sects + mem_idx;

		/*
		 * Some applications may require specific ELF sections to not
		 * be included in their default memory regions; e.g. the ELF
		 * file may contain executable sections that are designed to be
		 * placed in slower memory. Don't merge such sections into main
		 * regions.
		 */
		if (ldr_parm->section_detached && ldr_parm->section_detached(shdr)) {
			void *detached_sect_ptr = llext_peek(ldr, shdr->sh_offset);

			if (detached_sect_ptr == NULL) {
				LOG_ERR("Peek of detached text section %s at ELF offset %p "
					"unsupported or out of bounds",
					name, (void *)shdr->sh_offset);
				return -ENOTSUP;
			}

			if (mem_idx == LLEXT_MEM_TEXT &&
			    !arch_is_instr_mem(detached_sect_ptr, shdr->sh_size)) {
				LOG_ERR("ELF buffer's detached text section %s not in instruction "
					"memory: %p-%p",
					name, detached_sect_ptr,
					(void *)((char *)detached_sect_ptr + shdr->sh_size));
				return -ENOEXEC;
			}
			ldr->sect_map[i].detached = true;
			continue;
		}

		/* A pre-located file may still leave some sections unplaced */
		ldr->sect_map[i].pre_located = ldr_parm->pre_located &&
					       !llext_et_dyn_as_image(ldr, ldr_parm) &&
					       shdr->sh_addr != 0U;

		if (region->sh_type == SHT_NULL) {
			/* First section of this type, copy all info to the
			 * region descriptor.
			 */
			memcpy(region, shdr, sizeof(*region));
			continue;
		}

		/* Make sure this section is compatible with the existing region */
		if ((shdr->sh_flags & SHF_BASIC_TYPE_MASK) !=
		    (region->sh_flags & SHF_BASIC_TYPE_MASK)) {
			LOG_ERR("Unsupported section flags %#x / %#x for %s (region %d)",
				(uint32_t)shdr->sh_flags, (uint32_t)region->sh_flags,
				name, mem_idx);
			return -ENOEXEC;
		}

		/* Check if this region type is extendable */
		switch (mem_idx) {
		case LLEXT_MEM_BSS:
			/* SHT_NOBITS sections cannot be merged properly:
			 * as they use no space in the file, the logic
			 * below does not work; they must be treated as
			 * independent entities.
			 */
			LOG_ERR("Multiple SHT_NOBITS sections are not supported");
			return -ENOTSUP;
		case LLEXT_MEM_PREINIT:
		case LLEXT_MEM_INIT:
		case LLEXT_MEM_FINI:
			/* These regions are not extendable and must be
			 * referenced at most once in the ELF file.
			 */
			LOG_ERR("Region %d redefined", mem_idx);
			return -ENOEXEC;
		default:
			break;
		}

		if (ldr->hdr.e_type == ET_DYN) {
			/* VMA gap must match the file gap before these sections merge. */
			if (shdr->sh_addr - region->sh_addr !=
			    shdr->sh_offset - region->sh_offset) {
				LOG_ERR("Incompatible section addresses for %s (region %d)",
					name, mem_idx);
				return -ENOEXEC;
			}
		}

		/*
		 * Extend the current region to include the new section
		 * (overlaps are detected later)
		 */
		size_t address = MIN(region->sh_addr, shdr->sh_addr);
		size_t bot_ofs = MIN(region->sh_offset, shdr->sh_offset);
		size_t top_ofs = MAX(region->sh_offset + region->sh_size,
				     shdr->sh_offset + shdr->sh_size);
		size_t addralign = MAX(region->sh_addralign, shdr->sh_addralign);

		region->sh_addr = address;
		region->sh_offset = bot_ofs;
		region->sh_size = top_ofs - bot_ofs;
		region->sh_addralign = addralign;
	}

	/*
	 * Make sure each of the mapped sections satisfies its alignment
	 * requirement when placed in the region.
	 *
	 * The ELF standard already guarantees that each section's offset in
	 * the file satisfies its own alignment, and since only powers of 2 can
	 * be specified, a solution satisfying the largest alignment will also
	 * work for any smaller one. Aligning the ELF region to the largest
	 * requirement among the contained sections will then guarantee that
	 * all are properly aligned.
	 *
	 * However, adjusting the region's start address will make the region
	 * appear larger than it actually is, and might even make it overlap
	 * with others. To allow for further precise adjustments, the length of
	 * the calculated pre-padding area is stored in the 'sh_info' field of
	 * the region descriptor, which is not used on any SHF_ALLOC section.
	 */
	for (i = 0; i < LLEXT_MEM_COUNT; i++) {
		elf_shdr_t *region = ldr->sects + i;

		if (region->sh_type == SHT_NULL || region->sh_size == 0) {
			/* Skip empty regions */
			continue;
		}

		if (region->sh_addralign != 0U && !IS_POWER_OF_TWO(region->sh_addralign)) {
			LOG_ERR("Region %d has invalid alignment %#zx", i,
				(size_t)region->sh_addralign);
			return -ENOEXEC;
		}

		size_t prepad = region->sh_offset & (region->sh_addralign - 1);

		if (ldr->hdr.e_type == ET_DYN) {
			/* Only shared files populate sh_addr fields */
			if (prepad > region->sh_addr) {
				LOG_ERR("Bad section alignment in region %d", i);
				return -ENOEXEC;
			}

			region->sh_addr -= prepad;
		}
		region->sh_offset -= prepad;
		region->sh_size += prepad;
		region->sh_info = prepad;
	}

	/*
	 * Test that no computed region overlaps. This can happen if sections of
	 * different llext_mem type are interleaved in the ELF file or in VMAs.
	 */
	for (i = 0; i < LLEXT_MEM_COUNT; i++) {
		for (j = i+1; j < LLEXT_MEM_COUNT; j++) {
			elf_shdr_t *x = ldr->sects + i;
			elf_shdr_t *y = ldr->sects + j;

			if (x->sh_type == SHT_NULL || x->sh_size == 0 ||
			    y->sh_type == SHT_NULL || y->sh_size == 0) {
				/* Skip empty regions */
				continue;
			}

			/*
			 * The export symbol table may be surrounded by
			 * other data sections. Ignore overlaps in that
			 * case.
			 */
			if ((i == LLEXT_MEM_DATA || i == LLEXT_MEM_RODATA) &&
			    j == LLEXT_MEM_EXPORT) {
				continue;
			}

			/*
			 * Exported symbols region can also overlap
			 * with rodata.
			 */
			if (i == LLEXT_MEM_EXPORT || j == LLEXT_MEM_EXPORT) {
				continue;
			}

			if ((ldr->hdr.e_type == ET_DYN) &&
			    (x->sh_flags & SHF_ALLOC) && (y->sh_flags & SHF_ALLOC)) {
				/*
				 * Test regions that have VMA ranges for overlaps
				 */
				if (REGIONS_OVERLAP_ON(x, y, sh_addr)) {
					LOG_ERR("Region %d VMA range (%#zx-%#zx) "
						"overlaps with %d (%#zx-%#zx)",
						i, REGION_BOT(x, sh_addr), REGION_TOP(x, sh_addr),
						j, REGION_BOT(y, sh_addr), REGION_TOP(y, sh_addr));
					return -ENOEXEC;
				}
			}

			/*
			 * Test file offsets. BSS sections store no
			 * data in the file and must not be included
			 * in checks to avoid false positives.
			 */
			if (i == LLEXT_MEM_BSS || j == LLEXT_MEM_BSS) {
				continue;
			}

			/*
			 * Some toolchains (e.g. Clang) merge the symbol string
			 * table and the section header name table into a single
			 * ELF section, making STRTAB and SHSTRTAB refer to the
			 * same file region.  This is valid ELF; skip the check.
			 */
			if ((i == LLEXT_MEM_STRTAB && j == LLEXT_MEM_SHSTRTAB) ||
			    (i == LLEXT_MEM_SHSTRTAB && j == LLEXT_MEM_STRTAB)) {
				continue;
			}

			if (REGIONS_OVERLAP_ON(x, y, sh_offset)) {
				LOG_ERR("Region %d ELF file range (%#zx-%#zx) "
					"overlaps with %d (%#zx-%#zx)",
					i, REGION_BOT(x, sh_offset), REGION_TOP(x, sh_offset),
					j, REGION_BOT(y, sh_offset), REGION_TOP(y, sh_offset));
				return -ENOEXEC;
			}
		}
	}

	/*
	 * Calculate each ELF section's offset inside its memory region. This
	 * is done as a separate pass so the final regions are already defined.
	 * Also mark the regions that include relocation targets.
	 */
	for (i = 0; i < ext->sect_cnt; ++i) {
		elf_shdr_t *shdr = ext->sect_hdrs + i;
		enum llext_mem mem_idx = ldr->sect_map[i].mem_idx;

		if (shdr->sh_type == SHT_REL || shdr->sh_type == SHT_RELA) {
			if (shdr->sh_info >= ext->sect_cnt) {
				LOG_ERR("Relocation section %d has invalid "
					"target section index %zd",
					i, (size_t)shdr->sh_info);
				return -ENOEXEC;
			}
			enum llext_mem target_region = ldr->sect_map[shdr->sh_info].mem_idx;

			if (target_region != LLEXT_MEM_COUNT) {
				ldr->sects[target_region].sh_flags |= SHF_LLEXT_HAS_RELOCS;
			}
		}

		if (mem_idx != LLEXT_MEM_COUNT) {
			ldr->sect_map[i].offset = shdr->sh_offset - ldr->sects[mem_idx].sh_offset;
		}
	}

#ifdef CONFIG_LLEXT_RODATA_NO_RELOC
	if (ldr->sects[LLEXT_MEM_RODATA_NO_RELOC].sh_flags & SHF_LLEXT_HAS_RELOCS) {
		LOG_ERR("%s has relocations", LLEXT_SECTION_RODATA_NO_RELOC);
		return -ENOEXEC;
	}
#endif

	return 0;
}

static int llext_count_export_syms(struct llext_loader *ldr, struct llext *ext)
{
	size_t ent_size = ldr->sects[LLEXT_MEM_SYMTAB].sh_entsize;
	size_t syms_size = ldr->sects[LLEXT_MEM_SYMTAB].sh_size;
	int sym_cnt = syms_size / sizeof(elf_sym_t);
	const char *name;
	elf_sym_t sym;
	int i, ret;
	size_t pos;

	LOG_DBG("symbol count %u", sym_cnt);

	ext->sym_tab.sym_cnt = 0;
	for (i = 0, pos = ldr->sects[LLEXT_MEM_SYMTAB].sh_offset;
	     i < sym_cnt;
	     i++, pos += ent_size) {
		if (!i) {
			/* A dummy entry */
			continue;
		}

		ret = llext_seek(ldr, pos);
		if (ret != 0) {
			return ret;
		}

		ret = llext_read(ldr, &sym, ent_size);
		if (ret != 0) {
			return ret;
		}

		uint32_t stt = ELF_ST_TYPE(sym.st_info);
		uint32_t stb = ELF_ST_BIND(sym.st_info);
		uint32_t sect = sym.st_shndx;

		name = llext_symbol_name(ldr, ext, &sym);

		if (name == NULL) {
			LOG_ERR("Out of bounds string table index for symbol name %d in symbol %d",
				sym.st_name, i);
			return -ENOEXEC;
		}

		if ((stt == STT_FUNC || stt == STT_OBJECT) && stb == STB_GLOBAL) {
			LOG_DBG("function symbol %d, name %s, type tag %d, bind %d, sect %d",
				i, name, stt, stb, sect);
			ext->sym_tab.sym_cnt++;
		} else {
			LOG_DBG("unhandled symbol %d, name %s, type tag %d, bind %d, sect %d",
				i, name, stt, stb, sect);
		}
	}

	return 0;
}

static int llext_allocate_symtab(struct llext_loader *ldr, struct llext *ext)
{
	struct llext_symtable *sym_tab = &ext->sym_tab;
	size_t syms_size = sym_tab->sym_cnt * sizeof(struct llext_symbol);

	sym_tab->syms = llext_alloc_metadata(syms_size);
	if (!sym_tab->syms) {
		return -ENOMEM;
	}
	memset(sym_tab->syms, 0, syms_size);
	ext->alloc_size += syms_size;

	return 0;
}

/* Sorts symbol table using the heapsort algorithm in ascending order */
static void llext_sort_symbols(struct llext_symtable *sym_tab)
{
	struct llext_symbol *syms = sym_tab->syms;
	const size_t n = sym_tab->sym_cnt;
	size_t i, parent, child;
	struct llext_symbol tmp;

	if (n <= 1) {
		return;
	}

	/* Build max-heap: sift down from last parent to root */
	for (i = (n >> 1); i > 0; i--) {
		parent = i - 1;
		tmp = syms[parent];

		child = (parent << 1) + 1;
		while (child < n) {
			if (child + 1 < n && strcmp(syms[child + 1].name, syms[child].name) > 0) {
				child++;
			}
			if (strcmp(syms[child].name, tmp.name) <= 0) {
				break;
			}
			syms[parent] = syms[child];
			parent = child;
			child = (parent << 1) + 1;
		}
		syms[parent] = tmp;
	}

	/* Extract elements: swap root with last, then sift down */
	for (i = n - 1; i > 0; i--) {
		tmp = syms[0];
		syms[0] = syms[i];
		syms[i] = tmp;

		parent = 0;
		tmp = syms[0];

		child = 1;
		while (child < i) {
			if (child + 1 < i && strcmp(syms[child + 1].name, syms[child].name) > 0) {
				child++;
			}
			if (strcmp(syms[child].name, tmp.name) <= 0) {
				break;
			}
			syms[parent] = syms[child];
			parent = child;
			child = (parent << 1) + 1;
		}
		syms[parent] = tmp;
	}
}

static int llext_export_symbols(struct llext_loader *ldr, struct llext *ext,
				const struct llext_load_param *ldr_parm)
{
	struct llext_symtable *exp_tab = &ext->exp_tab;
	struct llext_symbol *sym;
	unsigned int i;

	if (IS_ENABLED(CONFIG_LLEXT_IMPORT_ALL_GLOBALS)) {
		/* Use already discovered global symbols */
		exp_tab->sym_cnt = ext->sym_tab.sym_cnt;
		sym = ext->sym_tab.syms;
	} else {
		/* Only use symbols in the .exported_sym section */
		exp_tab->sym_cnt = ldr->sects[LLEXT_MEM_EXPORT].sh_size
				   / sizeof(struct llext_symbol);
		sym = ext->mem[LLEXT_MEM_EXPORT];
	}

	if (!exp_tab->sym_cnt) {
		/* No symbols exported */
		return 0;
	}

	exp_tab->syms = llext_alloc_metadata(exp_tab->sym_cnt * sizeof(struct llext_symbol));
	if (!exp_tab->syms) {
		return -ENOMEM;
	}

	for (i = 0; i < exp_tab->sym_cnt; i++, sym++) {
		/*
		 * Offsets in objects, built for pre-defined addresses have to
		 * be translated to memory locations for symbol name access
		 * during dependency resolution.
		 */
		const char *name = NULL;

		if (ldr_parm->pre_located) {
			ssize_t name_offset = llext_file_offset(ldr, (uintptr_t)sym->name);

			if (name_offset > 0) {
				name = llext_peek(ldr, name_offset);
			}
		}
		if (!name) {
			name = sym->name;
		}

		exp_tab->syms[i].name = name;
		exp_tab->syms[i].addr = sym->addr;
		LOG_DBG("sym %p name %s", sym->addr, sym->name);
	}

	llext_sort_symbols(exp_tab);

	return 0;
}

static int llext_copy_symbols(struct llext_loader *ldr, struct llext *ext,
			      const struct llext_load_param *ldr_parm)
{
	size_t ent_size = ldr->sects[LLEXT_MEM_SYMTAB].sh_entsize;
	size_t syms_size = ldr->sects[LLEXT_MEM_SYMTAB].sh_size;
	int sym_cnt = syms_size / sizeof(elf_sym_t);
	struct llext_symtable *sym_tab = &ext->sym_tab;
	elf_sym_t sym;
	int i, j, ret;
	size_t pos;

	for (i = 0, pos = ldr->sects[LLEXT_MEM_SYMTAB].sh_offset, j = 0;
	     i < sym_cnt;
	     i++, pos += ent_size) {
		if (!i) {
			/* A dummy entry */
			continue;
		}

		ret = llext_seek(ldr, pos);
		if (ret != 0) {
			return ret;
		}

		ret = llext_read(ldr, &sym, ent_size);
		if (ret != 0) {
			return ret;
		}

		uint32_t stt = ELF_ST_TYPE(sym.st_info);
		uint32_t stb = ELF_ST_BIND(sym.st_info);
		unsigned int shndx = sym.st_shndx;

		if ((stt == STT_FUNC || stt == STT_OBJECT) &&
		    stb == STB_GLOBAL && shndx != SHN_UNDEF) {
			if (shndx >= ext->sect_cnt) {
				LOG_ERR("Symbol %d has invalid section index %u", i, shndx);
				return -ENOEXEC;
			}

			const char *name = llext_symbol_name(ldr, ext, &sym);

			if (name == NULL) {
				LOG_ERR("Symbol %d has out of bounds string table index %d for "
					"symbol name",
					i, sym.st_name);
				return -ENOEXEC;
			}

			__ASSERT(j <= sym_tab->sym_cnt, "Miscalculated symbol number %u\n", j);

			sym_tab->syms[j].name = name;

			elf_shdr_t *shdr = ext->sect_hdrs + shndx;
			uintptr_t section_addr = shdr->sh_addr;

			if (ldr_parm->pre_located &&
			    (!ldr_parm->section_detached || !ldr_parm->section_detached(shdr))) {
				sym_tab->syms[j].addr = (uint8_t *)sym.st_value +
					(ldr->hdr.e_type == ET_REL ? section_addr : 0);
			} else {
				const void *base;

				base = llext_loaded_sect_ptr(ldr, ext, shndx);
				if (!base) {
					/* If the section is not mapped, try to peek.
					 * Be noisy about it, since this is addressing
					 * data that was missed by llext_map_sections.
					 */
					base = llext_peek(ldr, shdr->sh_offset);
					if (base) {
						LOG_DBG("section %d peeked at %p", shndx, base);
					} else {
						LOG_ERR("No data for section %d", shndx);
						return -ENOTSUP;
					}
				}

				sym_tab->syms[j].addr = (uint8_t *)base + sym.st_value -
					(ldr->hdr.e_type == ET_REL ? 0 : section_addr);
			}

			LOG_DBG("function symbol %d name %s addr %p",
				j, name, sym_tab->syms[j].addr);
			j++;
		}
	}

	llext_sort_symbols(sym_tab);

	return 0;
}

/*
 * Load a valid ELF as an extension
 */
int do_llext_load(struct llext_loader *ldr, struct llext *ext,
		  const struct llext_load_param *ldr_parm)
{
	const struct llext_load_param default_ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	int ret;

	if (!ldr_parm) {
		ldr_parm = &default_ldr_parm;
	}

	/* Zero all memory that is affected by the loading process
	 * (see the NOTICE at the top of this file).
	 */
	memset(ext, 0, sizeof(*ext));
	ldr->sect_map = NULL;

	LOG_DBG("Loading ELF data...");
	ret = llext_prepare(ldr);
	if (ret != 0) {
		LOG_ERR("Failed to prepare the loader, ret %d", ret);
		goto out;
	}

	ret = llext_load_elf_data(ldr, ext);
	if (ret != 0) {
		LOG_ERR("Failed to load basic ELF data, ret %d", ret);
		goto out;
	}

	LOG_DBG("Finding ELF tables...");
	ret = llext_find_tables(ldr, ext);
	if (ret != 0) {
		LOG_ERR("Failed to find important ELF tables, ret %d", ret);
		goto out;
	}

	LOG_DBG("Allocate and copy strings...");
	ret = llext_copy_strings(ldr, ext, ldr_parm);
	if (ret != 0) {
		LOG_ERR("Failed to copy ELF string sections, ret %d", ret);
		goto out;
	}

	LOG_DBG("Mapping ELF sections...");
	ret = llext_map_sections(ldr, ext, ldr_parm);
	if (ret != 0) {
		LOG_ERR("Failed to map ELF sections, ret %d", ret);
		goto out;
	}

	LOG_DBG("Initializing veneer table...");
	ret = arch_elf_veneer_init(ldr, ext);
	if (ret != 0) {
		LOG_ERR("Failed to initialize veneer table, ret %d", ret);
		goto out;
	}

	LOG_DBG("Allocate and copy regions...");
	ret = llext_copy_regions(ldr, ext, ldr_parm);
	if (ret != 0) {
		LOG_ERR("Failed to copy regions, ret %d", ret);
		goto out;
	}

	/*
	 * The table of global symbols is only needed to build the export table
	 * with CONFIG_LLEXT_IMPORT_ALL_GLOBALS. Debug builds keep it for
	 * inspection. Skip it otherwise, as it can be large and is allocated
	 * when the heap is at its fullest.
	 */
	if (IS_ENABLED(CONFIG_LLEXT_IMPORT_ALL_GLOBALS) || IS_ENABLED(CONFIG_LLEXT_LOG_LEVEL_DBG)) {
		LOG_DBG("Counting exported symbols...");
		ret = llext_count_export_syms(ldr, ext);
		if (ret != 0) {
			LOG_ERR("Failed to count exported ELF symbols, ret %d", ret);
			goto out;
		}

		LOG_DBG("Allocating memory for symbol table...");
		ret = llext_allocate_symtab(ldr, ext);
		if (ret != 0) {
			LOG_ERR("Failed to allocate extension symbol table, ret %d", ret);
			goto out;
		}

		LOG_DBG("Copying symbols...");
		ret = llext_copy_symbols(ldr, ext, ldr_parm);
		if (ret != 0) {
			LOG_ERR("Failed to copy symbols, ret %d", ret);
			goto out;
		}
	}

	if (ldr_parm->relocate_local) {
		LOG_DBG("Linking ELF...");
		ret = llext_link(ldr, ext);
		if (ret != 0) {
			LOG_ERR("Failed to link, ret %d", ret);
			goto out;
		}
	}

	ret = llext_export_symbols(ldr, ext, ldr_parm);
	if (ret != 0) {
		LOG_ERR("Failed to export, ret %d", ret);
		goto out;
	}

	ret = llext_mem_finalize(ldr, ext, ldr_parm);
	if (ret != 0) {
		LOG_ERR("Failed to finalize extension memory, ret %d", ret);
		goto out;
	}

out:
	/*
	 * Free resources only used during loading, unless explicitly requested.
	 * Note that this exploits the fact that freeing a NULL pointer has no effect.
	 */

	if (ret != 0 || !ldr_parm->keep_section_info) {
		llext_free_inspection_data(ldr, ext);
	}

	/* The symbol table is not useful outside of the loading process (links
	 * between extensions use the export table); keep it only if debugging
	 * is enabled and no error is detected.
	 */
	if (!(IS_ENABLED(CONFIG_LLEXT_LOG_LEVEL_DBG) && ret == 0)) {
		llext_free_metadata(ext->sym_tab.syms);
		ext->sym_tab.sym_cnt = 0;
		ext->sym_tab.syms = NULL;
	}

	if (ret != 0) {
		LOG_DBG("Failed to load extension: %d", ret);

		/* Since the loading process failed, free the resources that
		 * were allocated for the lifetime of the extension as well,
		 * such as regions and exported symbols.
		 */
		llext_free_regions(ext);
		llext_free_metadata(ext->exp_tab.syms);
		ext->exp_tab.sym_cnt = 0;
		ext->exp_tab.syms = NULL;

		if (ext->sect_hdrs_on_heap) {
			llext_free_metadata(ext->sect_hdrs);
		}
		ext->sect_hdrs = NULL;
		ext->sect_hdrs_on_heap = false;
	} else {
		LOG_DBG("Loaded llext: %zu bytes in heap, .text at %p, .rodata at %p",
			ext->alloc_size, ext->mem[LLEXT_MEM_TEXT], ext->mem[LLEXT_MEM_RODATA]);
	}

	llext_finalize(ldr);

	return ret;
}

int llext_free_inspection_data(struct llext_loader *ldr, struct llext *ext)
{
	if (ldr->sect_map) {
		ext->alloc_size -= ext->sect_cnt * sizeof(ldr->sect_map[0]);
		llext_free_metadata(ldr->sect_map);
		ldr->sect_map = NULL;
	}

	return 0;
}
