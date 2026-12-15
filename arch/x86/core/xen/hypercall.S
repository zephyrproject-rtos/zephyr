/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TOKITA Hiroshi
 */

#include <xen/public/xen.h>
#include <xen/public/elfnote.h>
#define XEN_ERRNO(name, value) .equ XEN_##name, value
#include <xen/public/errno.h>

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

#define HYPERCALL(hypercall)			\
GTEXT(HYPERVISOR_##hypercall);			\
SECTION_FUNC(TEXT, HYPERVISOR_##hypercall)	\
	cmpb $0, z_xen_hypercall_ready(%rip);	\
	je 2f;					\
	movl $__HYPERVISOR_##hypercall, %eax;	\
	cmpb $0, z_xen_hypercall_vmmcall(%rip);	\
	jne 1f;					\
	vmcall;					\
	ret;					\
1:	vmmcall;				\
	ret;					\
2:	movq $-XEN_ENOSYS, %rax;		\
	ret

	/* Xen enters Zephyr's existing 32-bit protected-mode entry point. */
	.pushsection .note.Xen, "a", @note
	.balign 4
	.long 4, 4, XEN_ELFNOTE_PHYS32_ENTRY
	.asciz "Xen"
	.long __start32
	.popsection

HYPERCALL(console_io);
HYPERCALL(grant_table_op);
HYPERCALL(sched_op);
HYPERCALL(event_channel_op);
HYPERCALL(hvm_op);
HYPERCALL(memory_op);
HYPERCALL(dm_op);
HYPERCALL(xen_version);
HYPERCALL(vcpu_op);
HYPERCALL(xsm_op);

#ifdef CONFIG_XEN_DOM0
HYPERCALL(domctl);
HYPERCALL(sysctl);
#endif
