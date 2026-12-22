/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Jumps in the first, second and third word of their packet, to a target out of branch range. The
 * relocation addend holds the offset of the jump in the packet on top of the addend written in the
 * source, which can be negative, and the veneer must not add the former to its target.
 */

#include <zephyr/llext/symbol.h>
#include <zephyr/ztest_assert.h>

/* All tail call a function that returns x + 1 */
int jump_second(int x);
int jump_third(int x);
int jump_after_data(int x);
int jump_second_below(int x);
int jump_third_below(int x);
int jump_first_below(int x);
int jump_after_data_above(int x);
int jump_after_insn_data(int x);

#define FUNC(name, body)                                                                           \
	".p2align 4\n"                                                                             \
	".global " #name "\n"                                                                      \
	".type " #name ", @function\n" #name ":\n" body ".size " #name ", . - " #name "\n"

/* clang-format off */
__asm__(".text\n"
	/* veneer_far_target, with one more entry point on either side of veneer_far_mid */
	FUNC(jump_second,
	     "{ r1 = add(r0,#1)\n"
	     "  jump veneer_far_target }\n")
	FUNC(jump_third,
	     "{ r1 = add(r0,#1)\n"
	     "  r2 = add(r0,#2)\n"
	     "  jump veneer_far_target }\n")
	/* A negative source addend leaves the relocation addend below the packet offset */
	FUNC(jump_first_below,
	     "{ jump veneer_far_mid-8 }\n")
	FUNC(jump_second_below,
	     "{ r1 = add(r0,#1)\n"
	     "  jump veneer_far_mid-8 }\n")
	FUNC(jump_third_below,
	     "{ r1 = add(r0,#1)\n"
	     "  r2 = add(r0,#2)\n"
	     "  jump veneer_far_mid-8 }\n")
	".p2align 4\n"
	/* Data whose parse bits read as the middle of a packet */
	".word 0x00004000\n"
	".global jump_after_data\n"
	".type jump_after_data, @function\n"
	"jump_after_data:\n"
	"{ jump veneer_far_target }\n"
	".size jump_after_data, . - jump_after_data\n"
	/* The same, with a positive addend that reaches back over the data word */
	".p2align 4\n"
	".word 0x00004000\n"
	".global jump_after_data_above\n"
	".type jump_after_data_above, @function\n"
	"jump_after_data_above:\n"
	"{ jump veneer_far_mid+8 }\n"
	".size jump_after_data_above, . - jump_after_data_above\n"
	/*
	 * Data that reads as an ordinary instruction in the middle of a packet. Only the symbol,
	 * which has to be global to survive stripping, shows where the packet starts.
	 */
	".p2align 4\n"
	".word 0x12344000\n"
	".global jump_after_insn_data\n"
	".type jump_after_insn_data, @function\n"
	"jump_after_insn_data:\n"
	"{ jump veneer_far_target }\n"
	".size jump_after_insn_data, . - jump_after_insn_data\n");
/* clang-format on */

void test_entry(void)
{
	zassert_equal(jump_second(1), 2);
	zassert_equal(jump_third(2), 3);
	zassert_equal(jump_after_data(3), 4);
	zassert_equal(jump_first_below(4), 5);
	zassert_equal(jump_second_below(5), 6);
	zassert_equal(jump_third_below(6), 7);
	zassert_equal(jump_after_data_above(7), 8);
	zassert_equal(jump_after_insn_data(8), 9);
}
EXPORT_SYMBOL(test_entry);
