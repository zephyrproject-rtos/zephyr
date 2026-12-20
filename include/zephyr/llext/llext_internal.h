/*
 * Copyright (c) 2024 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_LLEXT_LLEXT_INTERNAL_H_
#define ZEPHYR_INCLUDE_LLEXT_LLEXT_INTERNAL_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <zephyr/llext/llext.h>
#include <zephyr/llext/loader.h>

/**
 * @file
 * @brief Private header for linkable loadable extensions
 */

/** @cond ignore */


struct llext_elf_sect_map {
	enum llext_mem mem_idx;
	size_t offset;
	bool detached;
	bool pre_located;
};

const void *llext_loaded_sect_ptr(struct llext_loader *ldr, struct llext *ext, unsigned int sh_ndx);

/*
 * Address that relocations against section sh_ndx resolve to. This is the
 * link address of a pre-located section and the load address otherwise.
 */
const void *llext_sect_addr(struct llext_loader *ldr, struct llext *ext, unsigned int sh_ndx);

/*
 * ET_DYN files are loaded as one contiguous image. In this configuration
 * llext_load_elf_data() accepts no other ELF type.
 */
#define LLEXT_ET_DYN_IMAGE                                                                         \
	(IS_ENABLED(CONFIG_LLEXT_TYPE_ELF_SHAREDLIB) && IS_ENABLED(CONFIG_ARCH_HAS_LLEXT_ET_DYN))

/* The ET_DYN image of ext is allocated. */
static inline bool llext_has_et_dyn_image(const struct llext *ext)
{
	return LLEXT_ET_DYN_IMAGE && ext->dyn_base != 0U;
}

/* loaded address minus link VMA. */
static inline uintptr_t llext_et_dyn_bias(const struct llext *ext)
{
	return ext->dyn_base - ext->dyn_link_vma;
}

static inline void *llext_lookup_vma(const struct llext *ext, uintptr_t vma)
{
	if (vma < ext->dyn_link_vma || vma - ext->dyn_link_vma >= ext->dyn_span) {
		return NULL;
	}

	return (void *)(vma + llext_et_dyn_bias(ext));
}

/*
 * Without ET_DYN image support, ET_DYN files (Xtensa shared libraries) are
 * loaded section by section like ET_REL ones.
 */
static inline bool llext_is_sectioned_et_dyn(const struct llext_loader *ldr)
{
	return !IS_ENABLED(CONFIG_ARCH_HAS_LLEXT_ET_DYN) && ldr->hdr.e_type == ET_DYN;
}

/* Loaded address of a VMA in a sectioned ET_DYN file, NULL if not loaded */
uint8_t *llext_sect_vma_to_addr(struct llext_loader *ldr, struct llext *ext, uintptr_t vma);


static inline const char *llext_string(const struct llext_loader *ldr, const struct llext *ext,
	enum llext_mem mem_idx, unsigned int idx)
{
	if (idx >= ext->mem_size[mem_idx]) {
		return NULL;
	}

	return (const char *)ext->mem[mem_idx] + idx;
}

static inline uintptr_t llext_get_reloc_instruction_location(struct llext_loader *ldr,
							     struct llext *ext,
							     int shndx,
							     const elf_rela_t *rela)
{
	if (llext_has_et_dyn_image(ext)) {
		return (uintptr_t)llext_lookup_vma(ext, rela->r_offset);
	}

	if (llext_is_sectioned_et_dyn(ldr)) {
		return (uintptr_t)llext_sect_vma_to_addr(ldr, ext, rela->r_offset);
	}

	return (uintptr_t) llext_loaded_sect_ptr(ldr, ext, shndx) + rela->r_offset;
}

/*
 * Run-time address of the relocated location, used as P by PC-relative
 * relocations. In a pre-located section this is its link address.
 */
static inline uintptr_t llext_get_reloc_link_location(struct llext_loader *ldr,
						      struct llext *ext,
						      int shndx,
						      const elf_rela_t *rela)
{
	if (ldr->hdr.e_type == ET_REL) {
		return (uintptr_t)llext_sect_addr(ldr, ext, shndx) + rela->r_offset;
	}

	return llext_get_reloc_instruction_location(ldr, ext, shndx, rela);
}

static inline const char *llext_section_name(const struct llext_loader *ldr,
					     const struct llext *ext,
					     const elf_shdr_t *shdr)
{
	return llext_string(ldr, ext, LLEXT_MEM_SHSTRTAB, shdr->sh_name);
}

static inline const char *llext_symbol_name(const struct llext_loader *ldr,
					    const struct llext *ext,
					    const elf_sym_t *sym)
{
	if (ELF_ST_TYPE(sym->st_info) == STT_SECTION) {
		if (sym->st_shndx >= ext->sect_cnt) {
			return NULL;
		}
		return llext_section_name(ldr, ext, ext->sect_hdrs + sym->st_shndx);
	} else {
		return llext_string(ldr, ext, LLEXT_MEM_STRTAB, sym->st_name);
	}
}

/*
 * Determine address of a symbol.
 */
int llext_lookup_symbol(struct llext_loader *ldr, struct llext *ext, uintptr_t *link_addr,
			const elf_rela_t *rel, const elf_sym_t *sym, const char *name,
			const elf_shdr_t *shdr);

/*
 * Read the symbol entry corresponding to a relocation from the binary.
 */
int llext_read_symbol(struct llext_loader *ldr, struct llext *ext, const elf_rela_t *rel,
		      elf_sym_t *sym);

/** @endcond */

/**
 * @brief Architecture specific function for initializing the veneer table
 *
 * Called once before regions are allocated to allow the architecture to
 * populate ldr->sects[LLEXT_MEM_VENEER] with the required size for
 * trampoline stubs needed to extend the reach of out-of-range branches.
 *
 * @param[in] ldr  Extension loader data and context
 * @param[in] ext  Extension being linked
 * @returns 0 on success or a negative error code
 */
int arch_elf_veneer_init(struct llext_loader *ldr, struct llext *ext);

/**
 * @brief Reserve a veneer table for relocations against undefined symbols
 *
 * Helper for arch_elf_veneer_init(). Sizes ldr->sects[LLEXT_MEM_VENEER] for
 * one entry per relocation against an undefined symbol whose type is
 * accepted by @p needs_veneer. The table is zero-filled when allocated.
 *
 * @param[in] ldr           Extension loader data and context
 * @param[in] ext           Extension being linked
 * @param[in] needs_veneer  Whether a relocation type may need a veneer
 * @param[in] size          Size of one veneer entry
 * @param[in] align         Alignment of the veneer table
 * @retval 0 Success
 * @retval -EIO Relocation or symbol could not be read
 */
int llext_reserve_veneers(struct llext_loader *ldr, struct llext *ext,
			  bool (*needs_veneer)(uint32_t type), size_t size, size_t align);

/**
 * @brief Architecture specific function for local binding relocations
 *
 * @param[in] loader Extension loader data and context
 * @param[in] ext Extension to call function in
 * @param[in] rel Relocation data provided by elf
 * @param[in] sym Corresponding symbol table entry
 * @param[in] rel_addr Address where relocation should be performed
 * @param[in] ldr_parm Loader parameters
 * @returns 0 on success or a negative error code
 */
int arch_elf_relocate_local(struct llext_loader *loader, struct llext *ext, const elf_rela_t *rel,
			    const elf_sym_t *sym, uint8_t *rel_addr,
			    const struct llext_load_param *ldr_parm);

/**
 * @brief Architecture specific function for global binding relocations
 *
 * @param[in] loader Extension loader data and context
 * @param[in] ext Extension to call function in
 * @param[in] rel Relocation data provided by elf
 * @param[in] sym Corresponding symbol table entry
 * @param[in] rel_addr Address where relocation should be performed
 * @param[in] link_addr target address for table-based relocations
 * @returns 0 on success or a negative error code
 */
int arch_elf_relocate_global(struct llext_loader *loader, struct llext *ext, const elf_rela_t *rel,
			     const elf_sym_t *sym, uint8_t *rel_addr, const void *link_addr);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_LLEXT_LLEXT_INTERNAL_H_ */
