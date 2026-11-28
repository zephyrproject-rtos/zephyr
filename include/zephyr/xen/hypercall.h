/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2025 EPAM Systems
 */

#ifndef ZEPHYR_INCLUDE_XEN_HYPERCALL_H_
#define ZEPHYR_INCLUDE_XEN_HYPERCALL_H_

#include <zephyr/xen/dmop.h>

/* defined in hypercall.S by HYPERCALL(hypercall) */
int HYPERVISOR_console_io(int op, int cnt, char *str);
int HYPERVISOR_sched_op(int op, void *param);
int HYPERVISOR_event_channel_op(int op, void *param);
int HYPERVISOR_hvm_op(int op, void *param);
int HYPERVISOR_memory_op(int op, void *param);
int HYPERVISOR_grant_table_op(int op, void *uop, unsigned int count);
int HYPERVISOR_dm_op(domid_t domid, unsigned int nr_bufs, struct xen_dm_op_buf *bufs);
int HYPERVISOR_xen_version(int op, void *param);
int HYPERVISOR_vcpu_op(int op, unsigned int vcpuid, void *param);
int HYPERVISOR_xsm_op(void *param);

#ifdef CONFIG_XEN_DOM0
int HYPERVISOR_domctl(void *param);
int HYPERVISOR_sysctl(void *param);
#endif

#endif /* ZEPHYR_INCLUDE_XEN_HYPERCALL_H_ */
