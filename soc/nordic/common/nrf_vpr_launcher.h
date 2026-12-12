/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_NORDIC_COMMON_NRF_VPR_LAUNCHER_H_
#define ZEPHYR_SOC_NORDIC_COMMON_NRF_VPR_LAUNCHER_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/iterable_sections.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Description of a VPR image that is stored in the ROM of another core.
 *
 * Instances are placed in a read-only iterable section (see @ref STRUCT_SECTION_ITERABLE) and are
 * typically generated at build time (soc/nordic/common/vpr/bin2c.py) from the VPR application
 * binary and compiled into the image that launches the VPR. They can be enumerated with
 * @c STRUCT_SECTION_FOREACH(nrf_vpr_launcher_image, img).
 */
struct nrf_vpr_launcher_image {
	/** Address the VPR starts executing from. This is where @ref code must be copied to. */
	uintptr_t start_addr;
	/** Size of the code array stored in ROM in bytes (compressed size if compressed). */
	size_t size;
	/** Pointer to the code array stored in ROM. */
	const uint8_t *code;
	/** Flags, see NRF_VPR_LAUNCHER_IMAGE_FLAG_*. */
	uint32_t flags;
};

/** The code is compressed with LZ4 (block format). */
#define NRF_VPR_LAUNCHER_IMAGE_FLAG_LZ4 (1U << 0)

/**
 * @brief Define a VPR image description in the ROM section of VPR images.
 *
 * @param _name       Name of the defined structure.
 * @param _start_addr VPR starting address.
 * @param _code       Code array, accessible in the scope of this macro.
 * @param _size       Size of the code array in bytes.
 * @param _flags      Flags, see NRF_VPR_LAUNCHER_IMAGE_FLAG_*.
 */
#define NRF_VPR_LAUNCHER_IMAGE_DEFINE(_name, _start_addr, _code, _size, _flags)                    \
	static const STRUCT_SECTION_ITERABLE(nrf_vpr_launcher_image, _name) = {                    \
		.start_addr = (_start_addr),                                                       \
		.size = (_size),                                                                   \
		.code = (_code),                                                                   \
		.flags = (_flags),                                                                 \
	}

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SOC_NORDIC_COMMON_NRF_VPR_LAUNCHER_H_ */
