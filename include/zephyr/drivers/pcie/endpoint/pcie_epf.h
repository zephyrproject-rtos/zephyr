/*
 * SPDX-License-Identifier: Apache-2.0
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
 * SPDX-FileCopyrightText: Copyright The Apache NuttX Contributors
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors

 * Ported from NuttX 13.1.0 (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/include/nuttx/pci/pci_epf.h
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

/** No BAR, like NO_BAR of Linux */
#define PCIE_EPF_NO_BAR (-1)

/**
 * @brief Type of a doorbell, like enum pci_epf_doorbell_type of Linux
 */
enum pcie_epf_doorbell_type {
	/** Doorbell backed by an MSI controller of the endpoint; no EPC provides it yet */
	PCIE_EPF_DOORBELL_MSI = 0,
	/** Doorbell provided by the EPC device itself, see PCIE_EPC_AUX_DOORBELL_MMIO */
	PCIE_EPF_DOORBELL_EMBEDDED,
};

/**
 * @brief Represents a doorbell message, like struct pci_epf_doorbell_msg of Linux
 *
 * The host rings the doorbell by writing @ref data to the doorbell target.
 * When @ref bar is PCIE_EPF_NO_BAR, the target is @ref address on the bus of
 * the endpoint and the EPF driver exposes it by mapping one of its BARs onto
 * it. Otherwise the EPC device already exposes the target at @ref offset of
 * @ref bar.
 */
struct pcie_epf_doorbell_msg {
	/** Address of the doorbell target on the bus of the endpoint */
	uint64_t address;
	/** Value the host writes to ring the doorbell */
	uint32_t data;
	/** Doorbell type */
	enum pcie_epf_doorbell_type type;
	/** BAR where the doorbell target is already exposed, or PCIE_EPF_NO_BAR */
	int bar;
	/** Offset of the doorbell target in @ref bar, valid if it is not PCIE_EPF_NO_BAR */
	size_t offset;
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
	/** Doorbell messages, see pcie_epf_alloc_doorbell() */
	struct pcie_epf_doorbell_msg *db_msg;
	/** Number of doorbells */
	uint16_t num_db;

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
	/** Ops to perform when a EPC device has been bound to EPF device */
	int (*bind)(struct pcie_epf_device *epf);
	/** Ops to perform when a binding has been lost between a EPC device and EPF device */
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
	/** Callback for a doorbell rung by the host, see pcie_epc_doorbell_notify().
	 *  It takes the place of the interrupt handler a Linux EPF driver requests
	 *  for the virq of a doorbell message.
	 */
	void (*doorbell)(struct pcie_epf_device *epf, uint8_t index);
	/** Callback for a host access waiting on a software-serviced BAR; retrieve the access
	 *  with pcie_epc_bar_access_get() in a thread, see pcie_epc_bar_access_notify()
	 */
	void (*bar_access)(struct pcie_epf_device *epf);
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
 * The memory is allocated from the DMA heap of the EPC device the EPF
 * device is bound to.
 *
 * @param epf   The EPF device to whom allocate the memory
 * @param barno The BAR number corresponding to the allocated register space
 * @param size  The size of the memory that has to be allocated
 * @param align Alignment size for the allocation region
 *
 * @return Address of the allocated space, NULL on failure
 */
void *pcie_epf_alloc_space(struct pcie_epf_device *epf, int barno, size_t size, size_t align);

/**
 * @brief Free the allocated PCI EPF register space
 *
 * @param epf   The EPF device from whom to free the memory
 * @param barno The BAR number corresponding to the register space
 * @param addr  The virtual address of the PCI EPF register space
 */
void pcie_epf_free_space(struct pcie_epf_device *epf, int barno, void *addr);

/**
 * @brief Align an address for the inbound mapping of a BAR
 *
 * Like pci_epf_align_inbound_addr() of Linux. Most EPC devices require the
 * BAR start address to be aligned to the BAR size. Use it to map a BAR onto a
 * doorbell target, see struct pcie_epf_doorbell_msg.
 *
 * @param epf  The EPF device
 * @param bar  The BAR, with its size set
 * @param addr The address to map
 * @param base Returns the address to map the BAR to
 * @param off  Returns the offset of @p addr in the BAR
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 */
int pcie_epf_align_inbound_addr(struct pcie_epf_device *epf, int bar, uint64_t addr,
				uintptr_t *base, size_t *off);

/**
 * @brief Allocate doorbells for an EPF device
 *
 * Like pci_epf_alloc_doorbell() of Linux. On success @p epf->db_msg holds
 * @p num_db doorbell messages and the doorbell callback of the EPF device
 * receives the doorbells, with the index of the message. The EPF driver tells
 * the host where to write, see struct pcie_epf_doorbell_msg.
 *
 * The doorbells come from a PCIE_EPC_AUX_DOORBELL_MMIO resource of the EPC
 * device. Such a doorbell has a single interrupt: all messages share its
 * target and data, and the callback receives index 0. A doorbell can
 * coalesce: after one, the function must look at everything the host may
 * have written.
 *
 * @param epf    The EPF device, bound to an EPC device
 * @param num_db Number of doorbells
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument, or misaligned doorbell target
 * @retval -EBUSY Doorbells are already allocated
 * @retval -ENOTSUP The EPC device cannot report its auxiliary resources
 * @retval -ENODEV The EPC device has no doorbell for the function
 * @retval -ENOMEM Out of memory
 */
int pcie_epf_alloc_doorbell(struct pcie_epf_device *epf, uint16_t num_db);

/**
 * @brief Free the doorbells of an EPF device
 *
 * Like pci_epf_free_doorbell() of Linux. The doorbell callback no longer
 * receives the doorbells once this returns.
 *
 * @param epf The EPF device
 */
void pcie_epf_free_doorbell(struct pcie_epf_device *epf);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_PCIE_ENDPOINT_PCIE_EPF_H_ */
