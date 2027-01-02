/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

.option arch, +v

/* void vector_regs_load(const uint8_t *buf, size_t vl, size_t vtype, size_t vcsr) */
GTEXT(vector_regs_load)
SECTION_FUNC(TEXT, vector_regs_load)
	csrr t0, vlenb
	slli t0, t0, 3
	vl8re8.v v0, (a0)
	add a0, a0, t0
	vl8re8.v v8, (a0)
	add a0, a0, t0
	vl8re8.v v16, (a0)
	add a0, a0, t0
	vl8re8.v v24, (a0)
	vsetvl zero, a1, a2
	csrw vcsr, a3
	ret

/* void vector_regs_store(uint8_t *buf) */
GTEXT(vector_regs_store)
SECTION_FUNC(TEXT, vector_regs_store)
	csrr t0, vlenb
	slli t0, t0, 3
	vs8r.v v0, (a0)
	add a0, a0, t0
	vs8r.v v8, (a0)
	add a0, a0, t0
	vs8r.v v16, (a0)
	add a0, a0, t0
	vs8r.v v24, (a0)
	ret

/* uint32_t vector_fp_add(uint32_t a, uint32_t b), adds raw single-precision values */
GTEXT(vector_fp_add)
SECTION_FUNC(TEXT, vector_fp_add)
	vsetivli zero, 1, e32, m1, ta, ma
	vmv.s.x v1, a0
	vmv.s.x v2, a1
	vfadd.vv v3, v1, v2
	vmv.x.s a0, v3
	ret
