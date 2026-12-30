/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor internal emulated MMIO interface
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_MMIO_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_MMIO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vcpu;

/* Emulate an access to a register block. Several vCPUs can call this concurrently. */
typedef void (*zvisor_mmio_access_t)(void *dev_data, uint32_t vcpu_id, uint64_t offset,
				     size_t width, bool write, uint64_t *value);

/* Static MMIO region entry, sorted by base GPA at build time */
struct zvisor_mmio_region {
	uint64_t base;
	size_t size;
	void *dev_data;
	zvisor_mmio_access_t access;
};

struct zvisor_mmio_access {
	uint64_t gpa;
	size_t width;				/* in bytes */
	bool write;
	uint64_t value;
};

/* Emulate an access of the guest; false when no virtual device is at the address */
bool zvisor_mmio_dispatch(struct zvisor_vcpu *vcpu, struct zvisor_mmio_access *access);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_MMIO_H_ */
