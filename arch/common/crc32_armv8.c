/*
 * Copyright (c) 2026 Nokia
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * CRC32 and CRC32C with the Armv8 CRC32 instructions (FEAT_CRC32), for the
 * AArch64 and AArch32 execution states.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/toolchain.h>

/*
 * The instructions are emitted with inline assembly so that the build does not
 * need a -march/-mcpu value that includes the CRC extension. The
 * ".arch_extension crc" directive enables them in the assembler only.
 */
#if defined(CONFIG_ARM64)
typedef uint64_t crc_word_t;
#define CRC_BYTE_INSN(insn) ".arch_extension crc\n\t" insn "b %w0, %w0, %w1"
#define CRC_WORD_INSN(insn) ".arch_extension crc\n\t" insn "x %w0, %w0, %x1"
#else
typedef uint32_t crc_word_t;
#define CRC_BYTE_INSN(insn) ".arch_extension crc\n\t" insn "b %0, %0, %1"
#define CRC_WORD_INSN(insn) ".arch_extension crc\n\t" insn "w %0, %0, %1"
#endif

static ALWAYS_INLINE uint32_t crc_byte(uint32_t crc, uint32_t byte, bool castagnoli)
{
	if (castagnoli) {
		__asm__(CRC_BYTE_INSN("crc32c") : "+r"(crc) : "r"(byte));
	} else {
		__asm__(CRC_BYTE_INSN("crc32") : "+r"(crc) : "r"(byte));
	}

	return crc;
}

static ALWAYS_INLINE uint32_t crc_word(uint32_t crc, crc_word_t word, bool castagnoli)
{
	if (castagnoli) {
		__asm__(CRC_WORD_INSN("crc32c") : "+r"(crc) : "r"(word));
	} else {
		__asm__(CRC_WORD_INSN("crc32") : "+r"(crc) : "r"(word));
	}

	return crc;
}

/* Inlined with a constant castagnoli argument, so the loops have no extra branch. */
static ALWAYS_INLINE uint32_t crc_buf(uint32_t crc, const uint8_t *data, size_t len,
				      bool castagnoli)
{
	/*
	 * Process bytes until the pointer is word-aligned, so that the word
	 * loads are also valid on memory without unaligned access support.
	 */
	while ((len > 0U) && (((uintptr_t)data % sizeof(crc_word_t)) != 0U)) {
		crc = crc_byte(crc, *data, castagnoli);
		data++;
		len--;
	}

	while (len >= sizeof(crc_word_t)) {
		crc_word_t word;

		memcpy(&word, __builtin_assume_aligned(data, sizeof(word)), sizeof(word));
		crc = crc_word(crc, word, castagnoli);
		data += sizeof(word);
		len -= sizeof(word);
	}

	while (len > 0U) {
		crc = crc_byte(crc, *data, castagnoli);
		data++;
		len--;
	}

	return crc;
}

uint32_t arch_crc32_ieee(uint32_t crc, const uint8_t *data, size_t len)
{
	return crc_buf(crc, data, len, false);
}

uint32_t arch_crc32_c(uint32_t crc, const uint8_t *data, size_t len)
{
	return crc_buf(crc, data, len, true);
}
