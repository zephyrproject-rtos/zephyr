/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TOKITA Hiroshi
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cpuid.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <xen/public/arch-x86/cpuid.h>

#include <zephyr/init.h>

/* CPUID leaf 0 vendor string "HygonGenuine" */
#define HYGON_SIGNATURE_EBX 0x6f677948U
#define HYGON_SIGNATURE_ECX 0x656e6975U
#define HYGON_SIGNATURE_EDX 0x6e65476eU

/* Read by the hypercall stubs in hypercall.S */
bool z_xen_hypercall_ready;
bool z_xen_hypercall_vmmcall;

/* AMD and Hygon CPUs use VMMCALL, all others VMCALL. */
static bool cpu_uses_vmmcall(void)
{
	uint32_t eax, ebx, ecx, edx;

	__cpuid(0U, eax, ebx, ecx, edx);

	return (ebx == signature_AMD_ebx && ecx == signature_AMD_ecx &&
		edx == signature_AMD_edx) ||
	       (ebx == HYGON_SIGNATURE_EBX && ecx == HYGON_SIGNATURE_ECX &&
		edx == HYGON_SIGNATURE_EDX);
}

static int xen_hypercall_init(void)
{
	uint32_t eax, ebx, ecx, edx;

	for (uint32_t base = XEN_CPUID_FIRST_LEAF; base < XEN_CPUID_FIRST_LEAF + 0x10000U;
	     base += 0x100U) {
		__cpuid(base, eax, ebx, ecx, edx);

		if (ebx == XEN_CPUID_SIGNATURE_EBX && ecx == XEN_CPUID_SIGNATURE_ECX &&
		    edx == XEN_CPUID_SIGNATURE_EDX) {
			z_xen_hypercall_vmmcall = cpu_uses_vmmcall();
			z_xen_hypercall_ready = true;
			return 0;
		}
	}

	return -ENODEV;
}

SYS_INIT(xen_hypercall_init, EARLY, 0);
