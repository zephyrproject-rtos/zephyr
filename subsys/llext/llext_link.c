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

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

#include <string.h>

#include "llext_priv.h"

#ifdef CONFIG_LLEXT_EXPORT_BUILTINS_BY_SLID
#define SYM_NAME_OR_SLID(name, slid) ((const char *) slid)
#else
#define SYM_NAME_OR_SLID(name, slid) name
#endif

__weak int arch_elf_relocate(struct llext_loader *ldr, struct llext *ext, elf_rela_t *rel,
			     const elf_shdr_t *shdr)
{
	return -ENOTSUP;
}

__weak int arch_elf_relocate_local(struct llext_loader *ldr, struct llext *ext,
				    const elf_rela_t *rel, const elf_sym_t *sym, uint8_t *rel_addr,
				    const struct llext_load_param *ldr_parm)
{
	return -ENOTSUP;
}

__weak int arch_elf_relocate_global(struct llext_loader *ldr, struct llext *ext,
				    const elf_rela_t *rel, const elf_sym_t *sym, uint8_t *rel_addr,
				    const void *link_addr)
{
	return -ENOTSUP;
}

/*
 * Resolve addresses within the copied / merged memory regions tracked by
 * ext->mem[] and ldr->sect_map
 */
static uint8_t *llext_file_offset_to_addr(struct llext_loader *ldr, struct llext *ext,
					  ssize_t offset)
{
	for (int i = 0; i < ext->sect_cnt; ++i) {
		elf_shdr_t *shdr = ext->sect_hdrs + i;
		enum llext_mem mem_idx = ldr->sect_map[i].mem_idx;

		/*
		 * Skip anything we cannot address: SHT_NOBITS sections occupy
		 * no space in the file, so their [sh_offset, sh_offset + sh_size)
		 * range overlaps that of the following section; and sections that
		 * were never assigned a mem_idx (e.g. TLS sections) have no address in
		 * ext->mem[], even though a relocation may still reference them
		 * and their bytes may still be reachable elsewhere. Returning NULL
		 * for these is correct: the caller treats it as "not patchable"
		 * and skips the relocation.
		 */
		if (shdr->sh_type == SHT_NOBITS || !(shdr->sh_flags & SHF_ALLOC) ||
		    mem_idx == LLEXT_MEM_COUNT) {
			continue;
		}

		if (offset >= (ssize_t)shdr->sh_offset) {
			ssize_t sect_offset = offset - (ssize_t)shdr->sh_offset;

			if (sect_offset < (ssize_t)shdr->sh_size) {
				if (ldr->sect_map[i].detached) {
					return llext_peek(ldr, offset);
				}
				return (uint8_t *)ext->mem[mem_idx] + ldr->sect_map[i].offset +
				       sect_offset;
			}
		}
	}

	return NULL;
}

/*
 * Find the memory region containing the supplied offset and return the
 * corresponding file offset
 */
ssize_t llext_file_offset(struct llext_loader *ldr, uintptr_t offset)
{
	unsigned int i;

	for (i = 0; i < LLEXT_MEM_COUNT; i++) {
		if (ldr->sects[i].sh_addr <= offset &&
		    ldr->sects[i].sh_addr + ldr->sects[i].sh_size > offset) {
			return offset - ldr->sects[i].sh_addr + ldr->sects[i].sh_offset;
		}
	}

	return -ENOEXEC;
}

/*
 * We increment use-count every time a new dependent is added, and have to
 * decrement it again, when one is removed. Ideally we should be able to add
 * arbitrary numbers of dependencies, but using lists for this doesn't work,
 * because multiple extensions can have common dependencies. Dynamically
 * allocating dependency entries would be too wasteful. In this initial
 * implementation we use an array of dependencies, if at some point we run out
 * of array entries, we'll implement re-allocation.
 * We add dependencies incrementally as we discover them, but we only ever
 * expect them to be removed all at once, when their user is removed. So the
 * dependency array is always "dense" - it cannot have NULL entries between
 * valid ones.
 */
static int llext_dependency_add(struct llext *ext, struct llext *dependency)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ext->dependency); i++) {
		if (ext->dependency[i] == dependency) {
			return 0;
		}

		if (!ext->dependency[i]) {
			ext->dependency[i] = dependency;
			dependency->use_count++;

			return 0;
		}
	}

	return -ENOSPC;
}

void llext_dependency_remove_all(struct llext *ext)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ext->dependency) && ext->dependency[i]; i++) {
		struct llext *dep = ext->dependency[i];

		__ASSERT(dep->use_count != 0U, "LLEXT dependency use-count underrun!");
		dep->use_count--;

		/* The dependency was unloaded while ext still used it */
		if (dep->use_count == 0U) {
			llext_destroy(dep);
		}
		/* No need to NULL-ify the pointer - ext is freed after this */
	}
}

struct llext_extension_sym {
	struct llext *ext;
	const char *sym;
	const void *addr;
	unsigned int matches;
	bool strict;
};

static int llext_find_extension_sym_iterate(struct llext *ext, void *arg)
{
	struct llext_extension_sym *se = arg;
	const void *addr;

	if (IS_ENABLED(CONFIG_LLEXT_AUTH) && se->strict && !llext_auth_provider_eligible(ext)) {
		return 0;
	}

	addr = llext_find_sym(&ext->exp_tab, se->sym);
	if (addr == NULL) {
		return 0;
	}

	if (se->matches++ == 0U) {
		se->addr = addr;
		se->ext = ext;
	}

	/* A verified consumer must see every provider to detect ambiguity */
	return se->strict ? 0 : 1;
}

static const void *llext_find_extension_sym(const char *sym_name, struct llext **ext,
					    unsigned int *matches)
{
	struct llext_extension_sym se = {
		.sym = sym_name,
		.strict = IS_ENABLED(CONFIG_LLEXT_AUTH) && llext_auth_strict(),
	};

	llext_iterate(llext_find_extension_sym_iterate, &se);
	if (ext) {
		*ext = se.ext;
	}

	*matches = se.matches;

	return se.addr;
}

/*
 * Resolve an undefined global symbol from the built-in export table, then
 * from the extension's own symbols if search_own is set, then from other
 * loaded extensions. A provider extension is recorded as a dependency, so it cannot
 * be unloaded while this extension uses it.
 */
static int llext_resolve_undefined(struct llext *ext, const char *name, const elf_sym_t *sym,
				   bool search_own, const void **addr)
{
	struct llext *dep;
	unsigned int matches;
	int ret;

	*addr = llext_find_sym(NULL, SYM_NAME_OR_SLID(name, sym->st_value));
	if (*addr != NULL) {
		if (IS_ENABLED(CONFIG_LLEXT_AUTH)) {
			ret = llext_auth_check_builtin(name, *addr);
			if (ret != 0) {
				*addr = NULL;
				return ret;
			}
		}

		return 0;
	}

	if (search_own) {
		*addr = llext_find_sym(&ext->sym_tab, name);
		if (*addr != NULL) {
			return 0;
		}
	}

	*addr = llext_find_extension_sym(name, &dep, &matches);
	if (*addr == NULL) {
		return -ENOENT;
	}

	if (IS_ENABLED(CONFIG_LLEXT_AUTH) && matches > 1U) {
		LOG_ERR("Symbol %s is exported by %u extensions", name, matches);
		llext_auth_link_fail(LLEXT_AUTH_LINK_AMBIGUOUS);
		*addr = NULL;
		return -EEXIST;
	}

	ret = llext_dependency_add(ext, dep);
	if (ret != 0) {
		LOG_ERR("Cannot depend on %s for symbol %s: limit of %d providers reached",
			dep->name, name, LLEXT_MAX_DEPENDENCIES);
		*addr = NULL;
		return ret;
	}

	return 0;
}

/*
 * Read the symbol entry corresponding to a relocation from the binary.
 */
int llext_read_symbol(struct llext_loader *ldr, struct llext *ext, const elf_rela_t *rel,
		      elf_sym_t *sym)
{
	int ret = 0;

	if (ext->mem[LLEXT_MEM_SYMTAB]) {
		unsigned int sym_cnt = ext->mem_size[LLEXT_MEM_SYMTAB] / sizeof(elf_sym_t);

		if (ELF_R_SYM(rel->r_info) >= sym_cnt) {
			LOG_ERR("Symbol index out of bounds: %zu >= %u",
				(size_t)ELF_R_SYM(rel->r_info), sym_cnt);
			return -EINVAL;
		}

		memcpy(sym,
		       (void *)((uint8_t *)ext->mem[LLEXT_MEM_SYMTAB] +
				ELF_R_SYM(rel->r_info) * sizeof(elf_sym_t)),
		       sizeof(elf_sym_t));
	} else {
		ret = llext_seek(ldr, ldr->sects[LLEXT_MEM_SYMTAB].sh_offset +
					      ELF_R_SYM(rel->r_info) * sizeof(elf_sym_t));
		if (ret != 0) {
			return ret;
		}

		ret = llext_read(ldr, sym, sizeof(elf_sym_t));
	}

	return ret;
}

/*
 * Determine address of a symbol.
 */
int llext_lookup_symbol(struct llext_loader *ldr, struct llext *ext, uintptr_t *link_addr,
			const elf_rela_t *rel, const elf_sym_t *sym, const char *name,
			const elf_shdr_t *shdr)
{
	if (ELF_R_SYM(rel->r_info) == 0) {
		/*
		 * no symbol
		 * example:  R_ARM_V4BX relocation, R_ARM_RELATIVE
		 */
		*link_addr = 0;
	} else if (sym->st_shndx == SHN_UNDEF) {
		/* If symbol is undefined, then we need to look it up */
		const void *addr;
		int ret = llext_resolve_undefined(ext, name, sym, false, &addr);

		if (ret != 0 && ret != -ENOENT) {
			return ret;
		}

		*link_addr = (uintptr_t)addr;

		/* An unresolved weak import of a shared library stays NULL. */
		if (*link_addr == 0 && llext_has_et_dyn_image(ext) &&
		    ELF_ST_BIND(sym->st_info) == STB_WEAK) {
			return 0;
		}

		if (*link_addr == 0) {
			LOG_ERR("Undefined symbol with no entry in "
				"symbol table %s, offset %zd, link section %d",
				name, (size_t)rel->r_offset, shdr->sh_link);

			if (!IS_ENABLED(CONFIG_LLEXT_EXPORT_DEVICES)) {
				/**
				 * Attempting to import device objects from LLEXT but forgetting to
				 * enable the corresponding Kconfig option will result in cryptic
				 * dynamic linking errors. Try to detect this situation by checking
				 * if the symbol's name starts with the prefix used to name device
				 * objects, and print a special warning directing users towards the
				 * missing Kconfig option in such circumstances.
				 */
				const char *const dev_prefix = STRINGIFY(DEVICE_NAME_GET(EMPTY));
				const int prefix_len = strlen(dev_prefix);

				if (strncmp(name, dev_prefix, prefix_len) == 0) {
					LOG_WRN("(Device objects are not available for import "
						"because CONFIG_LLEXT_EXPORT_DEVICES is not enabled)");
				}
			}
			return -ENODATA;
		}

		LOG_DBG("found symbol %s at %#lx", name, *link_addr);
	} else if (sym->st_shndx == SHN_ABS) {
		/* Absolute symbol */
		if (IS_ENABLED(CONFIG_LLEXT_AUTH)) {
			int ret = llext_auth_check_abs(name);

			if (ret != 0) {
				return ret;
			}
		}

		*link_addr = sym->st_value;
	} else if ((sym->st_shndx < ldr->hdr.e_shnum) &&
		   !IN_RANGE(sym->st_shndx, SHN_LORESERVE, SHN_HIRESERVE)) {
		/* This check rejects all relocations whose target symbol has a section index higher
		 * than the maximum possible in this ELF file, or belongs in the reserved range:
		 * they will be caught by the `else` below and cause an error to be returned. This
		 * aborts the LLEXT's loading and prevents execution of improperly relocated code,
		 * which is dangerous.
		 *
		 * Note that the unsupported SHN_COMMON section is rejected as part of this check.
		 * Also note that SHN_ABS would be rejected as well, but we want to handle it
		 * properly: for this reason, this check must come AFTER handling the case where the
		 * symbol's section index is SHN_ABS!
		 *
		 *
		 * For regular symbols, the link address is obtained by adding st_value to the start
		 * address of the section in which the target symbol resides.
		 */
		const elf_shdr_t *sym_shdr = ext->sect_hdrs + sym->st_shndx;

		/* TLS is not mapped, st_value is an offset in the TLS block */
		if ((sym_shdr->sh_flags & SHF_TLS) != 0U) {
			*link_addr = sym->st_value;
			return 0;
		}

		const void *sect_base = llext_loaded_sect_ptr(ldr, ext, sym->st_shndx);

		if (sect_base == NULL) {
			LOG_ERR("cannot apply relocation: symbol section %u is not loaded",
				sym->st_shndx);
			return -ENOEXEC;
		}

		*link_addr = (uintptr_t)sect_base + sym->st_value;
		/* In an ET_DYN image st_value is a VMA. */
		if (llext_has_et_dyn_image(ext)) {
			uintptr_t sh_addr = sym_shdr->sh_addr;

			if ((uintptr_t)sym->st_value < sh_addr) {
				LOG_ERR("ET_DYN symbol value %#zx is below section VMA %#zx",
					(size_t)sym->st_value, (size_t)sh_addr);
				return -ENOEXEC;
			}
			*link_addr -= sh_addr;
		}
	} else {
		LOG_ERR("cannot apply relocation: "
			"target symbol has unexpected section index %d (%#x)",
			sym->st_shndx, sym->st_shndx);
		return -ENOEXEC;
	}

	return 0;
}

static int llext_link_plt(struct llext_loader *ldr, struct llext *ext, elf_shdr_t *shdr,
			  const struct llext_load_param *ldr_parm, elf_shdr_t *tgt)
{
	unsigned int sh_cnt = shdr->sh_size / shdr->sh_entsize;
	/*
	 * CPU address where the .text section is stored, we use .text just as a
	 * reference point
	 */
	uint8_t *text = ext->mem[LLEXT_MEM_TEXT];
	int link_err = 0;

	const char *sect_name = llext_section_name(ldr, ext, shdr);

	if (sect_name == NULL) {
		LOG_WRN("PLT: out of bounds string table index %u for section name, "
			"trying to continue",
			shdr->sh_name);
	}

	LOG_DBG("Found %p in PLT %u size %zu cnt %u text %p", (void *)sect_name, shdr->sh_type,
		(size_t)shdr->sh_entsize, sh_cnt, (void *)text);

	const elf_shdr_t *sym_shdr = ldr->sects + LLEXT_MEM_SYMTAB;
	unsigned int sym_cnt = sym_shdr->sh_size / sym_shdr->sh_entsize;

	for (unsigned int i = 0; i < sh_cnt; i++) {
		elf_rela_t rela;

		int ret = llext_seek(ldr, shdr->sh_offset + i * shdr->sh_entsize);

		if (!ret) {
			ret = llext_read(ldr, &rela, sizeof(rela));
		}

		if (ret != 0) {
			LOG_WRN("PLT: failed to read RELA #%u, trying to continue", i);
			continue;
		}

		/* Index in the symbol table */
		unsigned int j = ELF_R_SYM(rela.r_info);

		if (j >= sym_cnt) {
			LOG_WRN("PLT: idx %u >= %u", j, sym_cnt);
			continue;
		}

		elf_sym_t sym;

		ret = llext_read_symbol(ldr, ext, &rela, &sym);
		if (ret != 0) {
			LOG_WRN("PLT: failed to read symbol table #%u RELA #%u, trying to continue",
				j, i);
			continue;
		}

		uint32_t stt = ELF_ST_TYPE(sym.st_info);

		if (stt != STT_FUNC &&
		    stt != STT_SECTION &&
		    stt != STT_OBJECT &&
		    (stt != STT_NOTYPE || sym.st_shndx != SHN_UNDEF)) {
			continue;
		}

		const char *name = llext_symbol_name(ldr, ext, &sym);

		if (name == NULL) {
			LOG_ERR("PLT: out of bounds string table index %u for symbol name",
				sym.st_name);
			link_err = -ENOEXEC;
			continue;
		}

		uint8_t *rel_addr = NULL;

		if (tgt) {
			/* Relocatable / partially linked ELF. */
			const void *sect_ptr = llext_loaded_sect_ptr(ldr, ext, shdr->sh_info);

			if (!sect_ptr) {
				LOG_WRN("PLT: section %u not loaded, skipping", shdr->sh_info);
				continue;
			}

			if (rela.r_offset >= tgt->sh_size) {
				/* Type 0 is R_<arch>_NONE, which writes nothing and may
				 * sit at the section end.
				 */
				if (ELF_R_TYPE(rela.r_info) == 0) {
					continue;
				}
				LOG_ERR("PLT: r_offset %#zx out of target section "
					"(size %#zx)",
					(size_t)rela.r_offset, (size_t)tgt->sh_size);
				if (link_err == 0) {
					link_err = -ENOEXEC;
				}
				continue;
			}

			rel_addr = (uint8_t *)((uintptr_t)sect_ptr + rela.r_offset);
		} else {
			/* Shared / dynamically linked ELF */
			ssize_t offset = llext_file_offset(ldr, rela.r_offset);

			if (offset < 0) {
				LOG_WRN("Offset %#zx not found in ELF, trying to continue",
					(size_t)rela.r_offset);
				continue;
			}

			rel_addr = llext_file_offset_to_addr(ldr, ext, offset);

			if (rel_addr == NULL) {
				LOG_WRN("PLT: offset %#zx not mapped to any loaded section, "
					"skipping",
					offset);
				continue;
			}
		}

		uint32_t stb = ELF_ST_BIND(sym.st_info);
		const void *link_addr;

		switch (stb) {
		case STB_GLOBAL:
			ret = llext_resolve_undefined(ext, name, &sym, true, &link_addr);
			if (ret != 0 && ret != -ENOENT) {
				if (!link_err) {
					link_err = ret;
				}
				break;
			}

			if (!link_addr) {
				LOG_WRN("PLT: cannot find idx %u name %s", j, name);
				/* Will fail after reporting all missing symbols */
				if (!link_err) {
					link_err = -ENOENT;
				}
				break;
			}

			/* Resolve the symbol */
			ret = arch_elf_relocate_global(ldr, ext, &rela, &sym, rel_addr, link_addr);
			if (!link_err) {
				link_err = ret;
			}
			break;
		case STB_LOCAL:
			ret = arch_elf_relocate_local(ldr, ext, &rela, &sym, rel_addr, ldr_parm);
			if (!link_err) {
				link_err = ret;
			}
		}

		if (!link_err) {
			LOG_DBG("symbol %s relocation @%p r-offset %#zx .text offset %#zx stb %u",
				name, (void *)rel_addr, (size_t)rela.r_offset,
				(size_t)ldr->sects[LLEXT_MEM_TEXT].sh_offset, stb);
		}
	}

	return link_err;
}

/* ET_DYN r_offset is a VMA, not an offset into sh_info. */
static int llext_link_dynamic(struct llext_loader *ldr, struct llext *ext, elf_shdr_t *shdr,
			      int *link_err)
{
	elf_word rel_cnt = shdr->sh_size / shdr->sh_entsize;

	for (elf_word j = 0; j < rel_cnt; j++) {
		elf_rela_t rel = {0};
		int ret;

		ret = llext_seek(ldr, shdr->sh_offset + j * shdr->sh_entsize);
		if (ret != 0) {
			return ret;
		}

		ret = llext_read(ldr, &rel, shdr->sh_entsize);
		if (ret != 0) {
			return ret;
		}

		if (rel.r_offset > (elf_addr)-sizeof(elf_addr) ||
		    llext_lookup_vma(ext, rel.r_offset) == NULL ||
		    llext_lookup_vma(ext, rel.r_offset + sizeof(elf_addr) - 1U) == NULL) {
			LOG_ERR("dynamic relocation %zu VMA %#zx is outside the image", (size_t)j,
				(size_t)rel.r_offset);
			return -ENOEXEC;
		}

		ret = arch_elf_relocate(ldr, ext, &rel, shdr);
		if (*link_err == 0) {
			*link_err = ret;
		}
	}

	return 0;
}

static int llext_link_static(struct llext_loader *ldr, struct llext *ext, elf_shdr_t *shdr,
			     const char *sect_name, int *link_err)
{
	int sect_idx = shdr - ext->sect_hdrs;
	elf_word rel_cnt = shdr->sh_size / shdr->sh_entsize;
	elf_rela_t rel = {0};
	int ret;

	if ((ext->sect_hdrs[shdr->sh_info].sh_flags & SHF_ALLOC) == 0U) {
		/* ignore relocations acting on volatile (debug) sections */
		return 0;
	}

	LOG_DBG("relocation section %s (%d) acting on section %d has %zd relocations",
		sect_name, sect_idx, shdr->sh_info, (size_t)rel_cnt);

	enum llext_mem mem_idx = ldr->sect_map[shdr->sh_info].mem_idx;

	if (mem_idx == LLEXT_MEM_COUNT) {
		LOG_ERR("Section %d not loaded in any memory region", shdr->sh_info);
		return -ENOEXEC;
	}

	size_t tgt_sect_size = ext->sect_hdrs[shdr->sh_info].sh_size;

	for (int j = 0; j < rel_cnt; j++) {
		/* get each relocation entry */
		ret = llext_seek(ldr, shdr->sh_offset + j * shdr->sh_entsize);
		if (ret != 0) {
			return ret;
		}

		ret = llext_read(ldr, &rel, shdr->sh_entsize);
		if (ret != 0) {
			return ret;
		}

		/*
		 * The relocation writes a field starting at r_offset
		 * within the target section. Reject an offset at or past
		 * the section end before applying it. This bounds the
		 * start of the write; the field width is relocation-type
		 * specific and left to the per-arch handler.
		 */
		if (rel.r_offset >= tgt_sect_size) {
			LOG_ERR("relocation r_offset %#zx out of section %d "
				"(size %#zx)",
				(size_t)rel.r_offset, shdr->sh_info, tgt_sect_size);
			return -ENOEXEC;
		}

#if CONFIG_LLEXT_LOG_LEVEL > LOG_LEVEL_INF /* also gets skipped without CONFIG_LOG */
		uintptr_t link_addr;
		uintptr_t op_loc = llext_get_reloc_instruction_location(ldr, ext,
									shdr->sh_info,
									&rel);
		elf_sym_t sym;
		const char *inv_str = "";
		const char *name;

		ret = llext_read_symbol(ldr, ext, &rel, &sym);
		if (ret == 0) {
			name = llext_symbol_name(ldr, ext, &sym);
			if (name == NULL) {
				LOG_ERR("out of bounds string table index %u "
					"for symbol name",
					sym.st_name);
				name = "<out of bounds>";
				ret = -ENOEXEC;
			} else {
				ret = llext_lookup_symbol(ldr, ext, &link_addr, &rel, &sym,
							  name, shdr);
			}
		} else {
			name = "<unknown>";
		}

		if (ret != 0) {
			inv_str = "(invalid) ";
			memset(&sym, 0, sizeof(sym));
			link_addr = 0;
		}

		LOG_DBG("%srelocation %d:%d info %#zx (type %zd, sym %zd) offset %zd"
			" sym_name %s sym_type %d sym_bind %d sym_ndx %d",
			inv_str, sect_idx, j, (size_t)rel.r_info, (size_t)ELF_R_TYPE(rel.r_info),
			(size_t)ELF_R_SYM(rel.r_info), (size_t)rel.r_offset,
			name, ELF_ST_TYPE(sym.st_info),
			ELF_ST_BIND(sym.st_info), sym.st_shndx);

		LOG_DBG("%swriting relocation type %d at %#lx with symbol %s (%#lx)",
			inv_str, (int)ELF_R_TYPE(rel.r_info), op_loc, name, link_addr);
#endif /* CONFIG_LLEXT_LOG_LEVEL > LOG_LEVEL_INF */

		/* relocation, collect first error */
		ret = arch_elf_relocate(ldr, ext, &rel, shdr);
		if (*link_err == 0) {
			*link_err = ret;
		}
	}

	return 0;
}

int llext_link(struct llext_loader *ldr, struct llext *ext, const struct llext_load_param *ldr_parm)
{
	const char *name;
	int link_err = 0;
	int i, ret;

	for (i = 0; i < ext->sect_cnt; ++i) {
		elf_shdr_t *shdr = ext->sect_hdrs + i;

		/* find proper relocation sections */
		switch (shdr->sh_type) {
		case SHT_REL:
			if (shdr->sh_entsize != sizeof(elf_rel_t)) {
				LOG_ERR("Invalid entry size %zd for SHT_REL section %d",
					(size_t)shdr->sh_entsize, i);
				return -ENOEXEC;
			}
			break;
		case SHT_RELA:
			if (IS_ENABLED(CONFIG_ARM)) {
				LOG_ERR("Found unsupported SHT_RELA section %d", i);
				return -ENOTSUP;
			}
			if (shdr->sh_entsize != sizeof(elf_rela_t)) {
				LOG_ERR("Invalid entry size %zd for SHT_RELA section %d",
					(size_t)shdr->sh_entsize, i);
				return -ENOEXEC;
			}
			break;
		default:
			/* ignore this section */
			continue;
		}

		if (shdr->sh_info >= ext->sect_cnt ||
		    shdr->sh_size % shdr->sh_entsize != 0) {
			LOG_ERR("Sanity checks failed for section %d "
				"(info %zd, size %zd, entsize %zd)", i,
				(size_t)shdr->sh_info,
				(size_t)shdr->sh_size,
				(size_t)shdr->sh_entsize);
			return -ENOEXEC;
		}

		name = llext_section_name(ldr, ext, shdr);

		if (name == NULL) {
			LOG_ERR("Section %d has out of bounds string table index %d "
				"for section name",
				i, shdr->sh_name);
			return -ENOEXEC;
		}

		/*
		 * FIXME: The Xtensa port is currently using a different way of
		 * handling relocations that ultimately results in separate
		 * arch-specific code paths. This code should be merged with
		 * the logic below once the differences are resolved.
		 */
		if (IS_ENABLED(CONFIG_XTENSA)) {
			elf_shdr_t *tgt;

			if (strcmp(name, ".rela.plt") == 0 ||
			    strcmp(name, ".rela.dyn") == 0) {
				tgt = NULL;
			} else {
				/*
				 * Entries in .rel.X and .rela.X sections describe references in
				 * section .X to local or global symbols. They point to entries
				 * in the symbol table, describing respective symbols
				 */
				tgt = ext->sect_hdrs + shdr->sh_info;
			}

			ret = llext_link_plt(ldr, ext, shdr, ldr_parm, tgt);
			if (ret < 0) {
				return ret;
			}
			continue;
		}

		if (llext_has_et_dyn_image(ext)) {
			if ((shdr->sh_flags & SHF_ALLOC) == 0U) {
				continue;
			}
			if (shdr->sh_link >= ext->sect_cnt ||
			    ldr->sect_map[shdr->sh_link].mem_idx != LLEXT_MEM_SYMTAB) {
				LOG_ERR("Dynamic relocation section %d not linked to .dynsym", i);
				return -ENOEXEC;
			}
			ret = llext_link_dynamic(ldr, ext, shdr, &link_err);
		} else {
			ret = llext_link_static(ldr, ext, shdr, name, &link_err);
		}
		if (ret != 0) {
			return ret;
		}
	}

	return link_err;
}
