/*
 * SPDX-FileCopyrightText: Copyright 2020 The Apache Software Foundation
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Ported and modified for Zephyr from Apache NuttX 13.1.0
 * (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/include/nuttx/pci/pci_epf.h
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_epf.c
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * Apache NuttX
 * Copyright 2020 The Apache Software Foundation
 *
 * This product includes software developed at
 * The Apache Software Foundation (http://www.apache.org/).
 */

/**
 * @file
 * @brief PCI Endpoint Function (EPF) framework API
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_PCIE_ENDPOINT_PCIE_EPF_H_
#define ZEPHYR_INCLUDE_DRIVERS_PCIE_ENDPOINT_PCIE_EPF_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/drivers/pcie/pcie.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pcie_epf_interface PCI Endpoint Function Interface
 * @ingroup io_interfaces
 * @version 0.1.0
 * @{
 */

/**
 * @brief Represents standard configuration header
 */
struct pcie_epf_header {
	/** Identifies device manufacturer */
	uint16_t vendorid;
	/** Identifies a particular device */
	uint16_t deviceid;
	/** Specifies a device-specific revision identifier */
	uint8_t revid;
	/** Identifies a specific register-level programming interface */
	uint8_t progif_code;
	/** Identifies more specifically the function of the device */
	uint8_t subclass_code;
	/** Broadly classifies the type of function the device performs */
	uint8_t baseclass_code;
	/** Specifies the system cacheline size in units of DWORDs */
	uint8_t cache_line_size;
	/** Interrupt pin the device (or device function) uses */
	uint8_t interrupt_pin;
	/** Vendor of the add-in card or subsystem */
	uint16_t subsys_vendor_id;
	/** Id specific to vendor */
	uint16_t subsys_id;
};

/**
 * @brief Represents the BAR of EPF device
 */
struct pcie_epf_bar {
	/** Physical address that should be mapped to the BAR */
	uintptr_t phys_addr;
	/** Virtual address corresponding to the phys_addr */
	void *addr;
	/** The size of the address space present in BAR */
	size_t size;
	/** BAR number */
	int barno;
	/** Flags that are set for the BAR */
	int flags;
};

struct pcie_epf_ops;
struct pcie_epc_event_ops;

/**
 * @brief Represents the PCI EPF device
 */
struct pcie_epf_device {
	/** Represents standard configuration header */
	struct pcie_epf_header *header;
	/** Represents the BAR of EPF device */
	struct pcie_epf_bar bar[PCIE_CONF_BAR_COUNT];
	/** Number of MSI interrupts required by this function */
	uint8_t msi_interrupts;
	/** Number of MSI-X interrupts required by this function */
	uint16_t msix_interrupts;
	/** Unique (physical) function number within this endpoint device */
	uint8_t funcno;

	/** The EPC device to which this EPF device is bound */
	const struct device *epc;
	/** Node in the list of EPF devices bound to a pcie_epc_ctrl */
	sys_dnode_t epc_node;

	/** Indicates if bind notification to function driver has been invoked */
	bool is_bound;
	/** Callbacks for capturing the EPC events */
	const struct pcie_epc_event_ops *event_ops;
	/** Set of function pointers for performing EPF operations */
	const struct pcie_epf_ops *ops;
};

/**
 * @brief Set of function pointers for performing EPF operations
 */
struct pcie_epf_ops {
	/** Notify the function driver that the EPF device has been bound to an EPC device. */
	int (*bind)(struct pcie_epf_device *epf);
	/** Notify the function driver that the binding between the EPF device
	 *  and the EPC device has been lost.
	 */
	void (*unbind)(struct pcie_epf_device *epf);
};

/**
 * @brief Callbacks for capturing the EPC events
 *
 * The EPC device raises the events in the context it detects them in, which
 * can be an ISR. The callbacks run in that context with the EPF list
 * spinlock of the EPC device held: they must not block or call EPC APIs, and
 * defer the processing to a thread. The function driver guards its own state
 * against the callbacks.
 */
struct pcie_epc_event_ops {
	/** Callback for the EPC initialization complete event */
	void (*core_init)(struct pcie_epf_device *epf);
	/** Callback for the EPC link up event */
	void (*link_up)(struct pcie_epf_device *epf);
	/** Callback for the EPC link down event */
	void (*link_down)(struct pcie_epf_device *epf);
	/** Callback for the EPC BME (Bus Master Enable) event */
	void (*bme)(struct pcie_epf_device *epf);
};

/**
 * @brief Represents the MSIX table entry structure
 */
struct pcie_epf_msix_tbl {
	/** Writes to this address will trigger MSIX interrupt in host */
	uint64_t msg_addr;
	/** Data that should be written to msg_addr to trigger MSIX interrupt */
	uint32_t msg_data;
	/** Identifies if the function is prohibited from sending a message
	 *  using this MSIX table entry
	 */
	uint32_t vector_ctrl;
};

/**
 * @brief Allocate memory for the PCI EPF register space
 *
 * Invoke to allocate memory for the PCI EPF register space.
 * The memory is allocated from the DMA heap of the EPC device the EPF
 * device is bound to.
 *
 * The size is rounded up to a power of two no smaller than @p align, and the
 * memory is aligned to that rounded size, as a BAR requires. The allocation
 * fails if the physical address of the memory is not aligned to that size.
 *
 * @param epf   The EPF device for which to allocate the memory
 * @param barno The BAR number corresponding to the allocated register space
 * @param size  The size of the memory that has to be allocated
 * @param align Alignment size for the allocation region
 *
 * @return Address of the allocated space, NULL on failure
 */
void *pcie_epfdev_alloc_space(struct pcie_epf_device *epf, int barno, size_t size, size_t align);

/**
 * @brief Free the allocated PCI EPF register space
 *
 * Invoke to free the allocated PCI EPF register space.
 *
 * @param epf   The EPF device for which to free the memory
 * @param barno The BAR number corresponding to the register space
 * @param addr  The virtual address of the PCI EPF register space
 */
void pcie_epfdev_free_space(struct pcie_epf_device *epf, int barno, void *addr);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_PCIE_ENDPOINT_PCIE_EPF_H_ */
