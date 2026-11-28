/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 EPAM Systems
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <xen/public/xen.h>

#include <zephyr/xen/hypercall.h>
#include <zephyr/xen/dom0/sysctl.h>
#include <zephyr/xen/generic.h>

#include <errno.h>

static int do_sysctl(xen_sysctl_t *sysctl)
{
	sysctl->interface_version = CONFIG_XEN_SYSCTL_INTERFACE_VERSION;
	return HYPERVISOR_sysctl(sysctl);
}

int xen_sysctl_physinfo(struct xen_sysctl_physinfo *info)
{
	int ret;
	xen_sysctl_t sysctl = {
		.cmd = XEN_SYSCTL_physinfo,
	};

	if (!info) {
		return -EINVAL;
	}

	ret = do_sysctl(&sysctl);
	if (ret < 0) {
		return ret;
	}
	*info = sysctl.u.physinfo;

	return ret;
}

int xen_sysctl_tbuf_op(struct xen_sysctl_tbuf_op *tbuf_op)
{
	int ret;
	xen_sysctl_t sysctl = {
		.cmd = XEN_SYSCTL_tbuf_op,
	};

	if (!tbuf_op) {
		return -EINVAL;
	}

	sysctl.u.tbuf_op = *tbuf_op;

	ret = do_sysctl(&sysctl);
	if (ret < 0) {
		return ret;
	}
	*tbuf_op = sysctl.u.tbuf_op;

	return ret;
}

int xen_sysctl_getdomaininfo(struct xen_domctl_getdomaininfo *domaininfo,
			     uint16_t first, uint16_t num)
{
	int ret;
	xen_sysctl_t sysctl = {
		.cmd = XEN_SYSCTL_getdomaininfolist,
		.u.getdomaininfolist.first_domain = first,
		.u.getdomaininfolist.max_domains  = num,
	};

	if (!domaininfo || !num) {
		return -EINVAL;
	}
	set_xen_guest_handle(sysctl.u.getdomaininfolist.buffer, domaininfo);

	ret = do_sysctl(&sysctl);
	if (ret < 0) {
		return ret;
	}

	return sysctl.u.getdomaininfolist.num_domains;
}

int xen_sysctl_cpu_hotplug(uint32_t cpu, bool enable)
{
	int ret;
	xen_sysctl_t sysctl = {
		.cmd = XEN_SYSCTL_cpu_hotplug,
		.u.cpu_hotplug.cpu = cpu,
		.u.cpu_hotplug.op = enable ? XEN_SYSCTL_CPU_HOTPLUG_ONLINE
					   : XEN_SYSCTL_CPU_HOTPLUG_OFFLINE,
	};

	ret = do_sysctl(&sysctl);
	return ret;
}
