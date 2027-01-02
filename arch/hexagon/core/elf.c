/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hexagon relocations for LLEXT
 *
 * Instruction relocations scatter a value over the immediate bits of an
 * instruction word given by a bit mask. Constant-extended (*_X) types
 * pair an immext word carrying bits 31:6 (R_HEX_B32_PCREL_X,
 * R_HEX_32_6_X) with an instruction carrying bits 5:0. Bit masks follow
 * the Hexagon ABI relocation table. GP-relative and TLS types are not
 * supported: build extensions with -G0. In a shared library the linker
 * resolves GOT and PLT references, leaving GLOB_DAT, JMP_SLOT, RELATIVE
 * and R_HEX_32 for the loader.
 */

#include <zephyr/llext/elf.h>
#include <zephyr/llext/llext.h>
#include <zephyr/llext/llext_internal.h>
#include <zephyr/llext/loader.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(elf, CONFIG_LLEXT_LOG_LEVEL);

#define R_HEX_NONE        0
#define R_HEX_B22_PCREL   1
#define R_HEX_B15_PCREL   2
#define R_HEX_B7_PCREL    3
#define R_HEX_LO16        4
#define R_HEX_HI16        5
#define R_HEX_32          6
#define R_HEX_16          7
#define R_HEX_8           8
#define R_HEX_B13_PCREL   14
#define R_HEX_B9_PCREL    15
#define R_HEX_B32_PCREL_X 16
#define R_HEX_32_6_X      17
#define R_HEX_B22_PCREL_X 18
#define R_HEX_B15_PCREL_X 19
#define R_HEX_B13_PCREL_X 20
#define R_HEX_B9_PCREL_X  21
#define R_HEX_B7_PCREL_X  22
#define R_HEX_16_X        23
#define R_HEX_12_X        24
#define R_HEX_11_X        25
#define R_HEX_10_X        26
#define R_HEX_9_X         27
#define R_HEX_8_X         28
#define R_HEX_6_X         30
#define R_HEX_32_PCREL    31
#define R_HEX_GLOB_DAT    33
#define R_HEX_JMP_SLOT    34
#define R_HEX_RELATIVE    35
#define R_HEX_6_PCREL_X   65

/* Parse field, bits 15:14: 01 = more in packet, 11 = end of packet, 00 = duplex */
#define HEXAGON_PARSE_MASK      0x0000c000U
#define HEXAGON_PARSE_NEXT      0x00004000U
#define HEXAGON_PARSE_END       0x0000c000U
#define HEXAGON_IS_DUPLEX(insn) (((insn) & HEXAGON_PARSE_MASK) == 0U)

/* Instruction class 0 holds immext, which is never a duplex */
#define HEXAGON_IS_IMMEXT(insn) (((insn) & 0xf0000000U) == 0U && !HEXAGON_IS_DUPLEX(insn))

/* A packet holds at most four words */
#define HEXAGON_PACKET_WORDS 4U

#define HEXAGON_ICLASS_MASK  0xff000000U
#define HEXAGON_ICLASS(insn) ((insn) & HEXAGON_ICLASS_MASK)

#define HEXAGON_JUMP_OPCODE 0x58000000U

/* Branch offsets are encoded in words */
#define HEXAGON_INSN_SHIFT 2U

/* An immext carries operand bits 31:6, the extended instruction bits 5:0 */
#define HEXAGON_EXT_SHIFT    6U
#define HEXAGON_EXT_LOW(val) ((val) & BIT_MASK(HEXAGON_EXT_SHIFT))

/* Relocation fields, after the Hexagon ABI word32_* masks */
#define HEXAGON_X26_MASK    0x0fff3fffU
#define HEXAGON_LO_MASK     0x00c03fffU
#define HEXAGON_B22_MASK    0x01ff3ffeU
#define HEXAGON_B15_MASK    0x00df20feU
#define HEXAGON_B13_MASK    0x00202ffeU
#define HEXAGON_B9_MASK     0x003000feU
#define HEXAGON_B7_MASK     0x00001f18U
#define HEXAGON_8X_MASK     0x00001fe0U
#define HEXAGON_9X_MASK     0x00003fe0U
#define HEXAGON_10X_MASK    0x00203fe0U
#define HEXAGON_11X_MASK    0x06003fe0U
#define HEXAGON_12X_MASK    0x000007e0U
#define HEXAGON_DUPLEX_MASK 0x03f00000U

/* Operand field of an instruction class (instruction bits 31:24) */
struct hexagon_iclass_mask {
	uint32_t iclass;
	uint32_t mask;
};

static const struct hexagon_iclass_mask hexagon_6x_masks[] = {
	{ 0x38000000U, 0x0000201fU }, { 0x39000000U, 0x0000201fU },
	{ 0x3e000000U, 0x00001f80U }, { 0x3f000000U, 0x00001f80U },
	{ 0x40000000U, 0x000020f8U }, { 0x41000000U, 0x000007e0U },
	{ 0x42000000U, 0x000020f8U }, { 0x43000000U, 0x000007e0U },
	{ 0x44000000U, 0x000020f8U }, { 0x45000000U, 0x000007e0U },
	{ 0x46000000U, 0x000020f8U }, { 0x47000000U, 0x000007e0U },
	{ 0x6a000000U, 0x00001f80U }, { 0x7c000000U, 0x001f2000U },
	{ 0x9a000000U, 0x00000f60U }, { 0x9b000000U, 0x00000f60U },
	{ 0x9c000000U, 0x00000f60U }, { 0x9d000000U, 0x00000f60U },
	{ 0x9f000000U, 0x001f0100U }, { 0xab000000U, 0x0000003fU },
	{ 0xad000000U, 0x0000003fU }, { 0xaf000000U, 0x00030078U },
	{ 0xd7000000U, 0x006020e0U }, { 0xd8000000U, 0x006020e0U },
	{ 0xdb000000U, 0x006020e0U }, { 0xdf000000U, 0x006020e0U },
};

static const struct hexagon_iclass_mask hexagon_8x_masks[] = {
	{ 0xde000000U, 0x00e020e8U }, { 0x3c000000U, 0x0000207fU },
};

static const struct hexagon_iclass_mask hexagon_11x_masks[] = {
	{ 0xa1000000U, 0x060020ffU },
};

static const struct hexagon_iclass_mask hexagon_16x_masks[] = {
	{ 0x48000000U, 0x061f20ffU }, { 0x49000000U, 0x061f3fe0U },
	{ 0x74000000U, 0x00001fe0U }, { 0x78000000U, 0x00df3fe0U },
	{ 0xb0000000U, 0x0fe03fe0U },
};

/* Operand field of insn from table, or dflt if its class is not listed */
static uint32_t hexagon_insn_mask(const struct hexagon_iclass_mask *table, size_t n, uint32_t insn,
				  uint32_t dflt)
{
	if (HEXAGON_IS_DUPLEX(insn)) {
		return HEXAGON_DUPLEX_MASK;
	}

	for (size_t i = 0; i < n; i++) {
		if (HEXAGON_ICLASS(insn) == table[i].iclass) {
			return table[i].mask;
		}
	}

	return dflt;
}

#define HEXAGON_INSN_MASK(table, insn, dflt) hexagon_insn_mask(table, ARRAY_SIZE(table), insn, dflt)

/* Operand field for bits 5:0 of a constant-extended operand, or 0 if unknown */
static uint32_t hexagon_ext_mask(uint32_t type, uint32_t insn)
{
	switch (type) {
	case R_HEX_6_PCREL_X:
	case R_HEX_6_X:
		return HEXAGON_INSN_MASK(hexagon_6x_masks, insn, 0U);
	case R_HEX_8_X:
		return HEXAGON_INSN_MASK(hexagon_8x_masks, insn, HEXAGON_8X_MASK);
	case R_HEX_9_X:
		return HEXAGON_9X_MASK;
	case R_HEX_10_X:
		return HEXAGON_10X_MASK;
	case R_HEX_11_X:
		return HEXAGON_INSN_MASK(hexagon_11x_masks, insn, HEXAGON_11X_MASK);
	case R_HEX_12_X:
		return HEXAGON_12X_MASK;
	case R_HEX_16_X:
		/* Classes not listed for 16_X use their 6_X field */
		return HEXAGON_INSN_MASK(hexagon_16x_masks, insn,
					 HEXAGON_INSN_MASK(hexagon_6x_masks, insn, 0U));
	default:
		return 0U;
	}
}

/* Word-aligned PC-relative branch field, shared by a type and its _X form */
struct hexagon_branch_field {
	uint32_t type;
	uint32_t type_x;
	uint32_t bits;
	uint32_t mask;
};

static const struct hexagon_branch_field hexagon_branch_fields[] = {
	{ R_HEX_B22_PCREL, R_HEX_B22_PCREL_X, 22U, HEXAGON_B22_MASK },
	{ R_HEX_B15_PCREL, R_HEX_B15_PCREL_X, 15U, HEXAGON_B15_MASK },
	{ R_HEX_B13_PCREL, R_HEX_B13_PCREL_X, 13U, HEXAGON_B13_MASK },
	{ R_HEX_B9_PCREL, R_HEX_B9_PCREL_X, 9U, HEXAGON_B9_MASK },
	{ R_HEX_B7_PCREL, R_HEX_B7_PCREL_X, 7U, HEXAGON_B7_MASK },
};

static const struct hexagon_branch_field *hexagon_branch_lookup(uint32_t type)
{
	for (size_t i = 0; i < ARRAY_SIZE(hexagon_branch_fields); i++) {
		if (type == hexagon_branch_fields[i].type ||
		    type == hexagon_branch_fields[i].type_x) {
			return &hexagon_branch_fields[i];
		}
	}

	return NULL;
}

/* Deposit the low bits of val into the set bits of mask, LSB first */
static uint32_t hexagon_scatter(uint32_t mask, uint32_t val)
{
	uint32_t out = 0U;

	for (uint32_t bit = 0U; bit < 32U; bit++) {
		if ((mask & BIT(bit)) != 0U) {
			out |= (val & 1U) << bit;
			val >>= 1;
		}
	}

	return out;
}

/* Whether val fits a signed field of bits bits */
static bool hexagon_fits(int32_t val, uint32_t bits)
{
	int32_t lim = (int32_t)BIT(bits - 1U);

	return val >= -lim && val < lim;
}

static void hexagon_patch(uintptr_t loc, uint32_t mask, uint32_t val)
{
	uint32_t insn = sys_get_le32((const uint8_t *)loc);

	insn = (insn & ~mask) | hexagon_scatter(mask, val);
	sys_put_le32(insn, (uint8_t *)loc);
}

#ifdef CONFIG_LLEXT_VENEERS
/* One packet: { immext(#off); jump ##off }, off relative to the packet */
struct hexagon_veneer {
	uint32_t immext;
	uint32_t jump;
};

static struct hexagon_veneer hexagon_veneer_encode(const struct hexagon_veneer *slot,
						   uint32_t target)
{
	uint32_t off = target - (uint32_t)(uintptr_t)slot;

	/* immext has an all-zero opcode */
	return (struct hexagon_veneer){
		.immext = HEXAGON_PARSE_NEXT |
			  hexagon_scatter(HEXAGON_X26_MASK, off >> HEXAGON_EXT_SHIFT),
		.jump = HEXAGON_JUMP_OPCODE | HEXAGON_PARSE_END |
			hexagon_scatter(HEXAGON_B22_MASK, HEXAGON_EXT_LOW(off)),
	};
}

/*
 * Return the veneer jumping to target, allocating one if needed, or NULL
 * when the table is full. Free slots are zero: the table is NOBITS and an
 * encoded immext always has HEXAGON_PARSE_NEXT set.
 */
static struct hexagon_veneer *hexagon_veneer_find_or_alloc(struct llext *ext, uint32_t target)
{
	struct hexagon_veneer *slots = ext->mem[LLEXT_MEM_VENEER];
	size_t count = ext->mem_size[LLEXT_MEM_VENEER] / sizeof(struct hexagon_veneer);

	for (size_t i = 0; i < count; i++) {
		struct hexagon_veneer v = hexagon_veneer_encode(&slots[i], target);

		if (slots[i].immext == 0U) {
			slots[i] = v;
			return &slots[i];
		}

		if (slots[i].immext == v.immext && slots[i].jump == v.jump) {
			return &slots[i];
		}
	}

	return NULL;
}

/*
 * Offset of the last symbol at or before offset in section shndx, or zero without one. A packet
 * cannot have a label inside it, so none starts before this and ends after it.
 */
static int hexagon_symbol_before(struct llext_loader *ldr, struct llext *ext, unsigned int shndx,
				 size_t offset, size_t *start)
{
	size_t count = ldr->sects[LLEXT_MEM_SYMTAB].sh_size / sizeof(elf_sym_t);

	*start = 0;

	for (size_t i = 1; i < count; i++) {
		/* llext_read_symbol() takes the index from a relocation */
		const elf_rela_t rel = {.r_info = i << 8};
		elf_sym_t sym;
		int ret = llext_read_symbol(ldr, ext, &rel, &sym);

		if (ret != 0) {
			return ret;
		}

		if (sym.st_shndx == shndx && sym.st_value <= offset && sym.st_value > *start) {
			*start = sym.st_value;
		}
	}

	return 0;
}

/*
 * Address of the first word of the packet holding the non-extended instruction at loc.
 *
 * The addend of the relocation is the offset of the branch operand plus the offset of loc in its
 * packet, and says nothing about either alone: it can be negative or exceed the packet size. The
 * start of the packet is found from the parse bits, looking back no further than lo, the closest
 * known start of a packet, and no further than the packet size allows.
 *
 * Data between lo and the packet whose parse bits read as the middle of a packet is taken as part
 * of it. Neither the bytes nor the addend can tell the two apart.
 */
static uintptr_t hexagon_packet_start(uintptr_t loc, uintptr_t lo)
{
	uintptr_t pkt = loc;

	while (pkt > lo && loc - pkt < HEXAGON_PACKET_WORDS * sizeof(uint32_t) - sizeof(uint32_t)) {
		uint32_t prev = sys_get_le32((const uint8_t *)pkt - sizeof(prev));

		if ((prev & HEXAGON_PARSE_MASK) == HEXAGON_PARSE_END || HEXAGON_IS_DUPLEX(prev)) {
			break;
		}
		/*
		 * An immext extends the word after it, which is then no longer a plain branch.
		 * Next to one that is not extended it is data, which only looks like an immext.
		 */
		if (pkt == loc && HEXAGON_IS_IMMEXT(prev)) {
			break;
		}
		pkt -= sizeof(prev);
	}

	return pkt;
}

/* Only R_HEX_B22_PCREL can land outside the +/-8MB range of a call or jump */
static bool hexagon_needs_veneer(uint32_t type)
{
	return type == R_HEX_B22_PCREL;
}

int arch_elf_veneer_init(struct llext_loader *ldr, struct llext *ext)
{
	return llext_reserve_veneers(ldr, ext, hexagon_needs_veneer, sizeof(struct hexagon_veneer),
				     BIT(HEXAGON_INSN_SHIFT));
}
#endif /* CONFIG_LLEXT_VENEERS */

int arch_elf_relocate(struct llext_loader *ldr, struct llext *ext, elf_rela_t *rel,
		      const elf_shdr_t *shdr)
{
	const uint32_t type = ELF32_R_TYPE(rel->r_info);
	const uintptr_t loc = llext_get_reloc_instruction_location(ldr, ext, shdr->sh_info, rel);
	elf_sym_t sym;
	const char *sym_name;
	uintptr_t sym_addr;
	uint32_t val;
	int ret;

	if (type == R_HEX_NONE) {
		return 0;
	}

	ret = llext_read_symbol(ldr, ext, rel, &sym);
	if (ret != 0) {
		LOG_ERR("Could not read symbol from binary!");
		return ret;
	}

	sym_name = llext_symbol_name(ldr, ext, &sym);

	ret = llext_lookup_symbol(ldr, ext, &sym_addr, rel, &sym, sym_name, shdr);
	if (ret != 0) {
		LOG_ERR("Could not find symbol %s!", sym_name);
		return ret;
	}

	/* S + A, made PC-relative below where needed */
	val = (uint32_t)sym_addr + (uint32_t)rel->r_addend;

	switch (type) {
	case R_HEX_32:
	case R_HEX_GLOB_DAT:
	case R_HEX_JMP_SLOT:
		sys_put_le32(val, (uint8_t *)loc);
		break;
	case R_HEX_RELATIVE:
		/* B + A */
		sys_put_le32((uint32_t)llext_et_dyn_bias(ext) + (uint32_t)rel->r_addend,
			     (uint8_t *)loc);
		break;
	case R_HEX_16:
		sys_put_le16((uint16_t)val, (uint8_t *)loc);
		break;
	case R_HEX_8:
		*(uint8_t *)loc = (uint8_t)val;
		break;
	case R_HEX_32_PCREL:
		sys_put_le32(val - (uint32_t)loc, (uint8_t *)loc);
		break;
	case R_HEX_LO16:
		hexagon_patch(loc, HEXAGON_LO_MASK, val);
		break;
	case R_HEX_HI16:
		hexagon_patch(loc, HEXAGON_LO_MASK, val >> 16);
		break;

	case R_HEX_B22_PCREL:
	case R_HEX_B15_PCREL:
	case R_HEX_B13_PCREL:
	case R_HEX_B9_PCREL:
	case R_HEX_B7_PCREL: {
		const struct hexagon_branch_field *field = hexagon_branch_lookup(type);
		int32_t off = (int32_t)(val - (uint32_t)loc);

#ifdef CONFIG_LLEXT_VENEERS
		if (type == R_HEX_B22_PCREL && sym.st_shndx == SHN_UNDEF &&
		    !hexagon_fits(off >> HEXAGON_INSN_SHIFT, field->bits)) {
			uintptr_t sect = (uintptr_t)llext_loaded_sect_ptr(ldr, ext, shdr->sh_info);
			struct hexagon_veneer *veneer;
			uintptr_t pkt;
			size_t start;

			ret = hexagon_symbol_before(ldr, ext, shdr->sh_info, rel->r_offset, &start);
			if (ret != 0) {
				return ret;
			}
			pkt = hexagon_packet_start(loc, sect + start);

			/* A includes the offset of loc in its packet */
			val -= (uint32_t)(loc - pkt);
			veneer = hexagon_veneer_find_or_alloc(ext, val);

			if (veneer == NULL) {
				LOG_ERR("%s: no veneer left", sym_name);
				return -ENOEXEC;
			}
			LOG_DBG("%s: %#x -> veneer %p -> %#x", sym_name, (uint32_t)loc,
				(void *)veneer, val);
			off = (int32_t)((uint32_t)(uintptr_t)veneer - (uint32_t)pkt);
		}
#endif
		if (!IS_ALIGNED(off, BIT(HEXAGON_INSN_SHIFT)) ||
		    !hexagon_fits(off >> HEXAGON_INSN_SHIFT, field->bits)) {
			LOG_ERR("%s: relocation type %u out of range (offset %d)", sym_name, type,
				off);
			return -ENOEXEC;
		}
		hexagon_patch(loc, field->mask, (uint32_t)off >> HEXAGON_INSN_SHIFT);
		break;
	}

	case R_HEX_B22_PCREL_X:
	case R_HEX_B15_PCREL_X:
	case R_HEX_B13_PCREL_X:
	case R_HEX_B9_PCREL_X:
	case R_HEX_B7_PCREL_X:
		hexagon_patch(loc, hexagon_branch_lookup(type)->mask,
			      HEXAGON_EXT_LOW(val - (uint32_t)loc));
		break;

	case R_HEX_B32_PCREL_X:
		hexagon_patch(loc, HEXAGON_X26_MASK, (val - (uint32_t)loc) >> HEXAGON_EXT_SHIFT);
		break;
	case R_HEX_32_6_X:
		hexagon_patch(loc, HEXAGON_X26_MASK, val >> HEXAGON_EXT_SHIFT);
		break;

	case R_HEX_6_PCREL_X:
		val -= (uint32_t)loc;
		__fallthrough;
	case R_HEX_6_X:
	case R_HEX_8_X:
	case R_HEX_9_X:
	case R_HEX_10_X:
	case R_HEX_11_X:
	case R_HEX_12_X:
	case R_HEX_16_X: {
		uint32_t insn = sys_get_le32((const uint8_t *)loc);
		uint32_t mask = hexagon_ext_mask(type, insn);

		if (mask == 0U) {
			LOG_ERR("%s: relocation type %u: unrecognized instruction %#x", sym_name,
				type, insn);
			return -ENOEXEC;
		}
		hexagon_patch(loc, mask, HEXAGON_EXT_LOW(val));
		break;
	}

	default:
		LOG_ERR("%s: unsupported relocation type %u", sym_name, type);
		return -ENOTSUP;
	}

	return 0;
}
