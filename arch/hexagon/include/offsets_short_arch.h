/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_OFFSETS_SHORT_ARCH_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_OFFSETS_SHORT_ARCH_H_

#include <zephyr/offsets.h>

/* Offsets into _callee_saved_t, each rN names the pair rN+1:N */
#define _callee_saved_offset_to_r16 ___callee_saved_t_r16_OFFSET
#define _callee_saved_offset_to_r18 ___callee_saved_t_r18_OFFSET
#define _callee_saved_offset_to_r20 ___callee_saved_t_r20_OFFSET
#define _callee_saved_offset_to_r22 ___callee_saved_t_r22_OFFSET
#define _callee_saved_offset_to_r24 ___callee_saved_t_r24_OFFSET
#define _callee_saved_offset_to_r26 ___callee_saved_t_r26_OFFSET
#define _callee_saved_offset_to_r30 ___callee_saved_t_r30_fp_OFFSET
#define _callee_saved_offset_to_sp  ___callee_saved_t_r29_sp_OFFSET
#define _callee_saved_offset_to_ugp ___callee_saved_t_ugp_OFFSET
#define _callee_saved_offset_to_gosp ___callee_saved_t_gosp_OFFSET

#define _thread_offset_to_swap_return_value                                                        \
	(___thread_t_arch_OFFSET + ___thread_arch_t_swap_return_value_OFFSET)
#define _thread_offset_to_arch_flags \
	(___thread_t_arch_OFFSET + ___thread_arch_t_flags_OFFSET)
#ifdef CONFIG_HW_STACK_PROTECTION
#define _thread_offset_to_framelimit \
	(___thread_t_arch_OFFSET + ___thread_arch_t_framelimit_OFFSET)
#endif

#ifdef CONFIG_HEXAGON_HVX
#define _hvx_context_offset_to_v     __struct__hvx_context_v_OFFSET
#define _hvx_context_offset_to_q     __struct__hvx_context_q_OFFSET
#ifdef HEXAGON_HVX_QFEXT
#define _hvx_context_offset_to_qfext __struct__hvx_context_qfext_OFFSET
#define _hvx_context_offset_to_v31   __struct__hvx_context_v31_OFFSET
#endif
#endif

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_OFFSETS_SHORT_ARCH_H_ */
