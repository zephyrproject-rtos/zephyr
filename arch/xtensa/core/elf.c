/*
 * Copyright (c) 2023 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/llext/elf.h>
#include <zephyr/llext/llext.h>
#include <zephyr/llext/llext_internal.h>
#include <zephyr/llext/loader.h>
#include <zephyr/arch/common/instr_mem.h>
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

/*
 * ELF relocation tables on Xtensa contain relocations of different types. They
 * specify how the relocation should be performed. Which relocations are used
 * depends on the type of the ELF object (e.g. shared or partially linked
 * object), structure of the object (single or multiple source files), compiler
 * flags used (e.g. -fPIC), etc. Also not all relocation table entries should be
 * acted upon. Some of them describe relocations that have already been
 * resolved by the linker. We have to distinguish them from actionable
 * relocations and only need to handle the latter ones.
 */
#define R_XTENSA_NONE           0
#define R_XTENSA_32             1
#define R_XTENSA_RTLD           2
#define R_XTENSA_GLOB_DAT       3
#define R_XTENSA_JMP_SLOT       4
#define R_XTENSA_RELATIVE       5
#define R_XTENSA_PLT            6
#define R_XTENSA_ASM_EXPAND	11
#define R_XTENSA_SLOT0_OP	20

static void r_xtensa_slot0_op_relocate(const elf_rela_t *rel, uint8_t *loc, ssize_t value)
{
	if (IS_ENABLED(CONFIG_ARCH_HAS_WORD_GRANULAR_ACCESS_INSTR_MEM) &&
	    arch_is_instr_mem(loc, 3)) {
		/* Load the 3-byte instruction */
		uint32_t instruction;

		arch_memcpy_from_instr(&instruction, loc, 3);

		/* Extract the bytes for opcode checking */
		uint8_t byte0 = instruction & 0xff;
		uint8_t byte1 = (instruction >> 8) & 0xff;
		uint8_t byte2 = (instruction >> 16) & 0xff;

		/* Check the low opcode and modify the instruction */
		if ((byte0 & 0xf) == 1 && !byte1 && !byte2) {
			/* L32R: low nibble is 1 */
			instruction = (instruction & 0xff0000ffU) | ((value & 0xff) << 8) |
				      (((value >> 8) & 0xff) << 16);
		} else if ((byte0 & 0xf) == 5 && !(byte0 & 0xc0) && !byte1 && !byte2) {
			/* CALLn: low nibble is 5 */
			instruction = (instruction & 0xff0000c0U) | (byte0 & 0x3f) |
				      (((value << 6) & 0xc0)) | (((value >> 2) & 0xff) << 8) |
				      (((value >> 10) & 0xff) << 16);
		} else {
			LOG_DBG("%p: unhandled OPC or no relocation %02x%02x%02x inf %#x offs %#x",
				(void *)loc, byte2, byte1, byte0, rel->r_info, rel->r_offset);
			return;
		}

		/* Write back the modified instruction */
		arch_memcpy_to_instr(loc, &instruction, 3);
	} else {
		/* Check the opcode */
		if ((loc[0] & 0xf) == 1 && !loc[1] && !loc[2]) {
			/* L32R: low nibble is 1 */
			loc[1] = value & 0xff;
			loc[2] = (value >> 8) & 0xff;
		} else if ((loc[0] & 0xf) == 5 && !(loc[0] & 0xc0) && !loc[1] && !loc[2]) {
			/* CALLn: low nibble is 5 */
			loc[0] = (loc[0] & 0x3f) | ((value << 6) & 0xc0);
			loc[1] = (value >> 2) & 0xff;
			loc[2] = (value >> 10) & 0xff;
		} else {
			LOG_DBG("%p: unhandled OPC or no relocation %02x%02x%02x inf %#x offs %#x",
				(void *)loc, loc[2], loc[1], loc[0], rel->r_info, rel->r_offset);
		}
	}
}

static uintptr_t read_got_entry(elf_word *got_entry)
{
	if (IS_ENABLED(CONFIG_ARCH_HAS_WORD_GRANULAR_ACCESS_INSTR_MEM) &&
	    arch_is_instr_mem(got_entry, sizeof(*got_entry))) {
		uintptr_t value;

		arch_memcpy_from_instr(&value, got_entry, sizeof(value));
		return value;
	} else {
		return *got_entry;
	}
}

static void update_got_entry(elf_word *got_entry, uintptr_t addr)
{
	if (IS_ENABLED(CONFIG_ARCH_HAS_WORD_GRANULAR_ACCESS_INSTR_MEM) &&
	    arch_is_instr_mem(got_entry, sizeof(*got_entry))) {
		arch_memcpy_to_instr(got_entry, &addr, sizeof(addr));
	} else {
		*got_entry = addr;
	}
}

/*
 * The word holds a VMA in the ELF file. Move it by the offset at which the
 * section it points into was placed.
 */
static int xtensa_relocate_relative(struct llext_loader *ldr, struct llext *ext,
				    elf_word *got_entry)
{
	elf_word vma = read_got_entry(got_entry);
	unsigned int sh_ndx;

	for (sh_ndx = 0; sh_ndx < ext->sect_cnt; sh_ndx++) {
		const elf_shdr_t *shdr = ext->sect_hdrs + sh_ndx;

		if ((shdr->sh_flags & SHF_ALLOC) != 0U && shdr->sh_addr <= vma &&
		    vma - shdr->sh_addr < shdr->sh_size) {
			break;
		}
	}

	/* A pointer may also point just past the end of a section */
	for (unsigned int i = 0; sh_ndx == ext->sect_cnt && i < ext->sect_cnt; i++) {
		const elf_shdr_t *shdr = ext->sect_hdrs + i;

		if ((shdr->sh_flags & SHF_ALLOC) != 0U && shdr->sh_size != 0U &&
		    vma - shdr->sh_addr == shdr->sh_size) {
			sh_ndx = i;
		}
	}

	if (sh_ndx == ext->sect_cnt) {
		LOG_ERR("%#x not found in any of the sections", vma);
		return -ENOENT;
	}

	uintptr_t base = (uintptr_t)llext_sect_addr(ldr, ext, sh_ndx);
	uintptr_t sh_addr = ext->sect_hdrs[sh_ndx].sh_addr;

	if (base == 0U) {
		LOG_ERR("section %u of %#x is not loaded", sh_ndx, vma);
		return -ENOEXEC;
	}

	/* Pre-located sections are already in place */
	if (base != sh_addr) {
		update_got_entry(got_entry, vma - sh_addr + base);
	}

	return 0;
}

int arch_elf_relocate(struct llext_loader *ldr, struct llext *ext, elf_rela_t *rel,
		      const elf_shdr_t *shdr)
{
	uint8_t *loc = (uint8_t *)llext_get_reloc_instruction_location(ldr, ext, shdr->sh_info,
									rel);
	const uintptr_t pc = llext_get_reloc_link_location(ldr, ext, shdr->sh_info, rel);
	elf_word *got_entry = (elf_word *)loc;
	int type = ELF32_R_TYPE(rel->r_info);
	uintptr_t link_addr;
	const char *name;
	elf_sym_t sym;
	int ret;

	switch (type) {
	case R_XTENSA_NONE:
	case R_XTENSA_ASM_EXPAND:
		return 0;
	case R_XTENSA_RELATIVE:
		if (llext_has_et_dyn_image(ext)) {
			update_got_entry(got_entry, read_got_entry(got_entry) + rel->r_addend +
						    llext_et_dyn_bias(ext));
			return 0;
		}
		return xtensa_relocate_relative(ldr, ext, got_entry);
	case R_XTENSA_32:
	case R_XTENSA_GLOB_DAT:
	case R_XTENSA_JMP_SLOT:
	case R_XTENSA_SLOT0_OP:
		break;
	default:
		LOG_DBG("Unsupported relocation type %u", type);
		return 0;
	}

	ret = llext_read_symbol(ldr, ext, rel, &sym);
	if (ret != 0) {
		LOG_ERR("Could not read symbol from binary!");
		return ret;
	}

	name = llext_symbol_name(ldr, ext, &sym);
	if (name == NULL) {
		LOG_ERR("out of bounds string table index %u for symbol name", sym.st_name);
		return -ENOEXEC;
	}

	ret = llext_lookup_symbol(ldr, ext, &link_addr, rel, &sym, name, shdr);
	if (ret != 0) {
		LOG_ERR("Could not find symbol %s!", name);
		return ret;
	}

	switch (type) {
	case R_XTENSA_32:
		/* The addend may be in place, in r_addend or split between them */
		update_got_entry(got_entry, read_got_entry(got_entry) + link_addr + rel->r_addend);
		break;
	case R_XTENSA_GLOB_DAT:
	case R_XTENSA_JMP_SLOT:
		update_got_entry(got_entry, link_addr + rel->r_addend);
		break;
	case R_XTENSA_SLOT0_OP:
		link_addr += rel->r_addend;
		r_xtensa_slot0_op_relocate(rel, loc,
					   (ssize_t)(link_addr - ((pc + 3) & ~3)) >> 2);
		break;
	default:
		break;
	}

	LOG_DBG("Applied relocation to %#x type %u at %p",
		*(uint32_t *)((uintptr_t)got_entry & ~3), type, (void *)got_entry);

	return 0;
}
