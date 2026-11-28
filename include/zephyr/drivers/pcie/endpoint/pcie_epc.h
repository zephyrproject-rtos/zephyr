/*
 * SPDX-FileCopyrightText: Copyright 2020 The Apache Software Foundation
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Ported and modified for Zephyr from Apache NuttX 13.1.0
 * (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/include/nuttx/pci/pci_epc.h
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_epc.c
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
 * @brief PCIe Endpoint Controller (EPC) framework API
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_PCIE_ENDPOINT_PCIE_EPC_H_
#define ZEPHYR_INCLUDE_DRIVERS_PCIE_ENDPOINT_PCIE_EPC_H_

#include <stdbool.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/bitarray.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epf.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pcie_epc_interface PCIe Endpoint Controller Interface
 * @ingroup io_interfaces
 * @version 0.1.0
 * @{
 */

/** @brief Type of interrupt an endpoint function raises to the host */
enum pcie_epc_irq_type {
	PCIE_EPC_IRQ_UNKNOWN, /**< Unknown interrupt type. */
	PCIE_EPC_IRQ_LEGACY,  /**< Legacy INTx interrupt. */
	PCIE_EPC_IRQ_MSI,     /**< Message Signaled Interrupt (MSI). */
	PCIE_EPC_IRQ_MSIX,    /**< Extended Message Signaled Interrupt (MSI-X). */
};

/**
 * @brief Features supported by an EPC device per function
 */
struct pcie_epc_features {
	/** Indicate if the EPC device can notify EPF driver on link up */
	unsigned int linkup_notifier: 1;
	/** Indicate cores that can notify about their availability for initialization */
	unsigned int core_init_notifier: 1;
	/** Indicate if the endpoint function has MSI capability */
	unsigned int msi_capable: 1;
	/** Indicate if the endpoint function has MSI-X capability */
	unsigned int msix_capable: 1;
	/** Bitmap to indicate reserved BAR unavailable to function driver */
	uint8_t bar_reserved;
	/** Bitmap to indicate fixed 64bit BARs */
	uint8_t bar_fixed_64bit;
	/** Array specifying the size supported by each BAR */
	uint64_t bar_fixed_size[PCIE_CONF_BAR_COUNT];
	/** Alignment size required for BAR buffer allocation */
	size_t align;
};

/**
 * @brief Set of function pointers for performing EPC operations
 *
 * Each operation receives the EPC device. The driver defines the table with
 * DEVICE_API(pcie_epc, ...) and passes it as the API of its device; the
 * driver state is reached through the device data, which starts with
 * struct pcie_epc_ctrl.
 */
__subsystem struct pcie_epc_driver_api {
	/** Ops to populate configuration space header */
	int (*write_header)(const struct device *dev, uint8_t funcno, struct pcie_epf_header *hdr);
	/** Ops to configure the BAR */
	int (*set_bar)(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar);
	/** Ops to reset the BAR */
	void (*clear_bar)(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar);
	/** Ops to map CPU address to PCI address */
	int (*map_addr)(const struct device *dev, uint8_t funcno, uintptr_t addr, uint64_t pci_addr,
			size_t size);
	/** Ops to unmap CPU address and PCI address */
	void (*unmap_addr)(const struct device *dev, uint8_t funcno, uintptr_t addr);
	/** @driver_ops_optional @copybrief pcie_epc_dma_xfer */
	int (*dma_xfer)(const struct device *dev, uintptr_t mapped_addr, uintptr_t local_addr,
			uint32_t size, bool fromdev);
	/** Set Multiple Message Capable. @p interrupts is the base-2 exponent
	 *  of the requested vector count rounded up to a power of two (0 to 5).
	 */
	int (*set_msi)(const struct device *dev, uint8_t funcno, uint8_t interrupts);
	/** Return Multiple Message Enable (0 to 5), the base-2 exponent of the
	 *  enabled vector count, or a negative error code.
	 */
	int (*get_msi)(const struct device *dev, uint8_t funcno);
	/** Set the MSI-X Table Size field. @p interrupts is the vector count
	 *  minus one (0 to 2047).
	 */
	int (*set_msix)(const struct device *dev, uint8_t funcno, uint16_t interrupts, int barno,
			uint32_t offset);
	/** Return the MSI-X Table Size field, the vector count minus one
	 *  (0 to 2047), or a negative error code.
	 */
	int (*get_msix)(const struct device *dev, uint8_t funcno);
	/** Ops to raise a legacy, MSI or MSI-X interrupt */
	int (*raise_irq)(const struct device *dev, uint8_t funcno, enum pcie_epc_irq_type type,
			 uint16_t interrupt_num);
	/** Ops to map physical address to MSI address and return MSI data */
	int (*map_msi_irq)(const struct device *dev, uint8_t funcno, uintptr_t phys_addr,
			   uint16_t interrupt_num, uint32_t entry_size, uint32_t *msi_data,
			   uint32_t *msi_addr_offset);
	/** Ops to start the PCI link */
	int (*start)(const struct device *dev);
	/** Ops to stop the PCI link */
	int (*stop)(const struct device *dev);
	/** Ops to get the features supported by the EPC */
	const struct pcie_epc_features *(*get_features)(const struct device *dev, uint8_t funcno);
};

/**
 * @brief Address space of the endpoint controller
 */
struct pcie_epc_mem {
	/** Virtual base address, or NULL for a window excluded from allocation */
	void *virt_base;
	/** Physical base address of the PCI address window */
	uintptr_t phys_base;
	/** The size of the PCI address window */
	size_t size;
	/** Size of each page */
	size_t page_size;

	/** Bitmap to manage the PCI address space, provided by the EPC
	 *  driver with a capacity of at least size / page_size bits
	 */
	sys_bitarray_t *bitmap;
	/** Number of bits representing the address region */
	size_t pages;
};

/**
 * @brief Static configuration of an EPC device
 *
 * The EPC driver places this structure at the beginning of the config of
 * its device and initializes it from the properties of pcie-epc.yaml in
 * its devicetree node.
 */
struct pcie_epc_config {
	/** Number of functions that can be configured in this EPC */
	uint8_t max_functions;
};

/**
 * @brief Represents the PCI EPC device
 *
 * The EPC driver places this structure at the beginning of the data of
 * its device, so the framework reaches it through the device pointer.
 */
struct pcie_epc_ctrl {
	/** The device this EPC belongs to */
	const struct device *dev;
	/** List of endpoint functions present in this EPC device */
	sys_dlist_t epf;
	/** Array of address spaces of the endpoint controller */
	struct pcie_epc_mem *mem;
	/** Number of address spaces supported by device */
	unsigned int num_windows;
	/** Heap for EPF BAR buffer allocation, may be NULL */
	struct k_heap *dmaheap;

	/** Mutex to protect against concurrent access of EP controller */
	struct k_mutex lock;
	/** Bitmap to manage physical function number */
	unsigned long funcno_map;
	/** Protects the EPF list and core initialization state against ISR context */
	struct k_spinlock epf_lock;
	/** Core initialization has completed and newly bound EPFs must be notified */
	bool core_initialized;
	/** Indicates if the PCI link has been started */
	bool started;
};

/**
 * @brief Helper to get the next unreserved BAR starting from @p barno
 *
 * Invoke to get the next unreserved BAR starting from @p barno that can be
 * used for an endpoint function.
 *
 * @param epc_features pcie_epc_features structure that holds the reserved bar bitmap
 * @param barno        The starting BAR number from which to search for an unreserved BAR
 *
 * @return BAR number on success, negative errno on failure
 */
int pcie_epc_get_next_free_bar(const struct pcie_epc_features *epc_features, int barno);

/**
 * @brief Get the first unreserved BAR
 *
 * Invoke to get the first unreserved BAR that can be used by the endpoint
 * function.
 *
 * @param f pcie_epc_features structure that holds the reserved bar bitmap
 *
 * @return BAR number on success, negative errno on failure
 */
#define pcie_epc_get_first_free_bar(f) pcie_epc_get_next_free_bar(f, 0)

/**
 * @brief Get the features supported by EPC
 *
 * Invoke to get the features provided by the EPC which may be specific to
 * an endpoint function.
 *
 * @param dev    The EPC device whose features are returned
 * @param funcno The features supported by the EPC device specific to the
 *               endpoint function with funcno will be returned
 *
 * @return EPC features on success, NULL on failure
 */
const struct pcie_epc_features *pcie_epc_get_features(const struct device *dev, uint8_t funcno);

/**
 * @brief Stop the PCI link
 *
 * Invoke to stop the PCI link. Successful return guarantees that inbound BAR
 * accesses have stopped.
 * A failed stop leaves the controller started and prevents EPF removal.
 *
 * @param dev The EPC device whose link has to be stopped
 *
 * @retval 0 Controller stopped
 * @retval -EINVAL Invalid device
 * @retval -ENOTSUP Stopping is not supported
 * @return Other negative errno from the controller
 */
int pcie_epc_stop(const struct device *dev);

/**
 * @brief Start the PCI link
 *
 * Invoke to start the PCI link once all endpoint functions have been added
 * with pcie_epc_add_epfdev(). The host can enumerate the functions from this point
 * on, so no function can be added until the link is stopped again.
 *
 * @param dev The EPC device whose link has to be started
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid device
 * @retval -EALREADY The controller is already started
 * @retval -ENOTSUP Starting is not supported
 */
int pcie_epc_start(const struct device *dev);

/**
 * @brief Interrupt the host system
 *
 * Invoke to raise a legacy, MSI or MSI-X interrupt.
 *
 * @param dev           The EPC device which has to interrupt the host
 * @param funcno        The physical endpoint function number in the EPC device
 * @param type          Specify the type of interrupt; legacy, MSI or MSI-X
 * @param interrupt_num Legacy INTx pin (0 for INTA through 3 for INTD) or
 *                      MSI or MSI-X vector number (1 through N).
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 * @retval -ENOTSUP Operation is unsupported
 */
int pcie_epc_raise_irq(const struct device *dev, uint8_t funcno, enum pcie_epc_irq_type type,
		       uint16_t interrupt_num);

/**
 * @brief Map physical address to MSI address and return MSI data
 *
 * Invoke to map a physical address to an MSI address and return MSI data.
 * The physical address should be an address in the outbound region. This is
 * required to implement doorbell functionality of NTB wherein EPC on either
 * side of the interface (primary and secondary) can directly write to the
 * physical address (in outbound region) of the other interface to ring the
 * doorbell.
 *
 * @param dev             The EPC device which has to interrupt the host
 * @param funcno          The physical endpoint function number in the EPC
 *                        device
 * @param phys_addr       The physical address of the outbound region
 * @param interrupt_num   The MSI or MSI-X interrupt number with range (1-N)
 * @param entry_size      Nonzero size of the outbound address region for each interrupt
 * @param[out] msi_data        The data that should be written to raise the MSI interrupt
 *                             with interrupt number @p interrupt_num. Must not be NULL.
 * @param[out] msi_addr_offset Offset of the MSI address from the aligned outbound
 *                             address to which it is mapped. Must not be NULL.
 *
 * @retval 0 Success
 * @retval -EINVAL NULL device or output pointer, invalid function number, zero interrupt
 *                 number or zero entry size
 * @retval -ENOTSUP Operation is unsupported
 */
int pcie_epc_map_msi_irq(const struct device *dev, uint8_t funcno, uintptr_t phys_addr,
			 uint16_t interrupt_num, uint32_t entry_size, uint32_t *msi_data,
			 uint32_t *msi_addr_offset);

/**
 * @brief Get the number of MSI interrupt numbers allocated
 *
 * Multiple Message Enable (bits 6-4 of the MSI Message Control register)
 *
 * Software writes to this field to indicate the number of allocated vectors,
 * which is equal to or less than the number of requested vectors. The number
 * of allocated vectors is a power of two. If a function requests four vectors
 * (indicated by a Multiple Message Capable encoding of 010b), system software
 * can allocate either four, two, or one vector by writing 010b, 001b, or 000b
 * to this field, respectively. When MSI Enable is set, a function will be
 * allocated at least one vector.
 *
 * Invoke to get the number of MSI interrupts allocated by the RC.
 *
 * @param dev    The EPC device from which MSI interrupts were requested
 * @param funcno The physical endpoint function number in the EPC device
 *
 * @return Number of interrupts on success, negative errno on failure
 */
int pcie_epc_get_msi(const struct device *dev, uint8_t funcno);

/**
 * @brief Set the number of MSI interrupt numbers required
 *
 * Multiple Message Capable (bits 3-1 of the MSI Message Control register)
 *
 * System software reads this field to determine the number of requested
 * vectors. The number of requested vectors must be a power of two. If a
 * function requires three vectors, it requests four by initializing this
 * field to 010b.
 *
 * Invoke to set the required number of MSI interrupts. The framework rounds
 * @p interrupts up to a power of two before encoding it in this field.
 *
 * @param dev        The EPC device on which MSI has to be configured
 * @param funcno     The physical endpoint function number in the EPC device
 * @param interrupts Number of MSI interrupts required by the EPF
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 * @retval -ENOTSUP Operation is unsupported
 */
int pcie_epc_set_msi(const struct device *dev, uint8_t funcno, uint8_t interrupts);

/**
 * @brief Get the number of MSI-X interrupt numbers allocated
 *
 * Table Size (bits 10-0 of the MSI-X Message Control register)
 *
 * System software reads this field to determine the MSI-X table size N,
 * which is encoded as N-1. For example, a value of 000 0000 0011b indicates
 * a table size of 4.
 *
 * Invoke to get the number of MSI-X interrupts allocated by the RC.
 *
 * @param dev    The EPC device from which MSI-X interrupts were requested
 * @param funcno The physical endpoint function number in the EPC device
 *
 * @return Number of interrupts on success, negative errno on failure
 */
int pcie_epc_get_msix(const struct device *dev, uint8_t funcno);

/**
 * @brief Set the number of MSI-X interrupt numbers required
 *
 * Table Size (bits 10-0 of the MSI-X Message Control register)
 *
 * System software reads this field to determine the MSI-X table size N,
 * which is encoded as N-1. For example, a value of 000 0000 0011b indicates
 * a table size of 4.
 *
 * Invoke to set the required number of MSI-X interrupts.
 *
 * @param dev        The EPC device on which MSI-X has to be configured
 * @param funcno     The physical endpoint function number in the EPC device
 * @param interrupts Number of MSI-X interrupts required by the EPF
 * @param barno      BAR where the MSI-X table resides (0 to PCIE_CONF_BAR_COUNT - 1)
 * @param offset     8-byte aligned offset pointing to the start of the MSI-X table
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 * @retval -ENOTSUP Operation is unsupported
 */
int pcie_epc_set_msix(const struct device *dev, uint8_t funcno, uint16_t interrupts, int barno,
		      uint32_t offset);

/**
 * @brief Unmap CPU address from PCI address
 *
 * Invoke to unmap the CPU address from PCI address.
 *
 * @param dev       The EPC device on which address is allocated
 * @param funcno    The physical endpoint function number in the EPC device
 * @param phys_addr Physical address of the local system
 */
void pcie_epc_unmap_addr(const struct device *dev, uint8_t funcno, uintptr_t phys_addr);

/**
 * @brief Map CPU address to PCI address
 *
 * The caller must ensure the local address range does not overlap an active mapping.
 *
 * @param dev       The EPC device on which address is allocated
 * @param funcno    The physical endpoint function number in the EPC device
 * @param phys_addr Physical address of the local system
 * @param pci_addr  PCI address to which the physical address should be mapped
 * @param size      The size of the allocation
 *
 * @retval 0 Success
 * @retval -EINVAL Null device, invalid function number, zero size, PCI address overflow,
 *                 or a local range that does not fit in a single outbound window
 * @retval -ENOMEM All outbound mapping slots are in use
 * @retval -ENOTSUP Operation is unsupported
 */
int pcie_epc_map_addr(const struct device *dev, uint8_t funcno, uintptr_t phys_addr,
		      uint64_t pci_addr, size_t size);

/**
 * @brief Reset the BAR
 *
 * Invoke to reset the BAR of the endpoint device.
 *
 * @param dev    The EPC device for which the BAR has to be cleared
 * @param funcno The physical endpoint function number in the EPC device
 * @param bar    The struct pcie_epf_bar that contains the BAR information
 */
void pcie_epc_clear_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar);

/**
 * @brief Configure the BAR in order for the host to assign PCI address space
 *
 * Invoke to configure the BAR of the endpoint device.
 * The BAR size must be a nonzero power of two.
 *
 * @param dev    The EPC device on which BAR has to be configured
 * @param funcno The physical endpoint function number in the EPC device
 * @param bar    The struct pcie_epf_bar that contains the BAR information
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 * @retval -ENOTSUP Operation is unsupported
 */
int pcie_epc_set_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar);

/**
 * @brief Write standard configuration header
 *
 * Invoke to write the configuration header to the endpoint controller. Every
 * endpoint controller will have a dedicated location to which the standard
 * configuration header would be written. The callback function should write
 * the header fields to this dedicated location.
 *
 * An EPC device whose configuration header is fixed in the hardware does not
 * implement the operation, and the call succeeds without writing anything.
 * The integration then makes the hardware match the header the endpoint
 * function expects.
 *
 * @param dev    The EPC device to which the configuration header should be
 *               written
 * @param funcno The physical endpoint function number in the EPC device
 * @param header Standard configuration header fields
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 */
int pcie_epc_write_header(const struct device *dev, uint8_t funcno, struct pcie_epf_header *header);

/**
 * @brief Bind PCI endpoint function to an endpoint controller
 *
 * A PCI endpoint device can have one or more functions. In the case of PCIe,
 * the specification allows up to 8 PCIe endpoint functions. Invoke
 * pcie_epc_add_epfdev() to add a PCI endpoint function to an endpoint
 * controller.
 *
 * The endpoint function is a caller provided object with its ops, header
 * and interrupt counts filled in. It is assigned the first free function
 * number of the EPC device and its bind operation is invoked. All functions
 * must be added before the link is started with pcie_epc_start().
 *
 * @param dev The EPC device to which the endpoint function should be added
 * @param epf The endpoint function to be added
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument or the EPF device has no bind operation
 * @retval -EBUSY The link of the EPC device is already started
 * @retval -ENOENT All function numbers of the EPC device are in use
 * @retval -errno Other negative errno returned by the bind operation
 */
int pcie_epc_add_epfdev(const struct device *dev, struct pcie_epf_device *epf);

/**
 * @brief Remove PCI endpoint function from endpoint controller
 *
 * Invoke to remove PCI endpoint function from the endpoint controller. The
 * unbind operation of the endpoint function is invoked. The link should be
 * stopped with pcie_epc_stop() beforehand. Removal is rejected while the
 * controller is started, even if the physical link is down.
 *
 * The caller must serialize add, remove, start and stop operations for the
 * controller. Call from thread context, outside EPF callbacks and workers
 * that unbind waits for. The EPF object must remain valid until this returns.
 * The unbind callback must stop all function work before releasing resources.
 *
 * @param dev The EPC device from which the endpoint function should be
 *            removed
 * @param epf The endpoint function to be removed
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid device or function binding
 * @retval -EBUSY The controller is started
 */
int pcie_epc_remove_epfdev(const struct device *dev, struct pcie_epf_device *epf);

/**
 * @brief Notify the EPF devices that the EPC device has established a
 *        connection with the Root Complex
 *
 * Invoke to notify the EPF devices that the EPC device has established a
 * connection with the Root Complex.
 * Invokes the link_up callback of every EPF device, in the context of the
 * caller with the EPF list spinlock held. Can be called from an ISR.
 *
 * @param dev The EPC device which has established a link with the host
 */
void pcie_epc_linkup(const struct device *dev);

/**
 * @brief Notify the EPF devices that the EPC device has dropped the
 *        connection with the Root Complex
 *
 * Invoke to notify the EPF devices that the EPC device has dropped the
 * connection with the Root Complex.
 * Invokes the link_down callback of every EPF device, in the same context
 * and under the same rules as pcie_epc_linkup(). Can be called from an ISR.
 *
 * @param dev The EPC device which has dropped the link with the host
 */
void pcie_epc_linkdown(const struct device *dev);

/**
 * @brief Notify the EPF devices that the EPC device's core initialization
 *        is completed
 *
 * Invoke to notify the EPF devices that the EPC device's core initialization
 * is completed.
 * Invokes the core_init callback of every EPF device, in the same context
 * and under the same rules as pcie_epc_linkup(). Can be called from an ISR.
 * Functions bound later receive the callback during pcie_epc_add_epfdev()
 * after a successful bind, until pcie_epc_deinit_notify() is called.
 *
 * @param dev The EPC device whose core initialization is completed
 */
void pcie_epc_init_notify(const struct device *dev);

/**
 * @brief Mark the EPC core as no longer initialized.
 *
 * Newly bound functions must wait for the next pcie_epc_init_notify().
 * Stopping the link alone does not invalidate core initialization.
 * Can be called from an ISR.
 *
 * @param dev The EPC device whose core was deinitialized
 */
void pcie_epc_deinit_notify(const struct device *dev);

/**
 * @brief Notify the EPF devices that the EPC device has received the BME
 *        event from the Root Complex
 *
 * Invoke to notify the EPF devices that the EPC device has received the Bus
 * Master Enable (BME) event from the Root Complex, in the same context and
 * under the same rules as pcie_epc_linkup(). Can be called from an ISR.
 *
 * @param dev The EPC device that received the BME event
 */
void pcie_epc_bme_notify(const struct device *dev);

/**
 * @brief Initialize the EPC control structure of an EPC device
 *
 * Invoke from the init function of the EPC driver to initialize the control
 * structure placed at the beginning of the device data.
 *
 * @param dev     The EPC device
 * @param dmaheap Heap used for EPF BAR buffer allocation, may be NULL
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 */
int pcie_epc_init(const struct device *dev, struct k_heap *dmaheap);

/**
 * @brief Initialize the address spaces of the endpoint controller
 *
 * Invoke to initialize the address spaces used by the endpoint functions to
 * allocate mapped PCI addresses. The EPC driver fills in the window and the
 * backing bitmap of each @p mem entry, and keeps the entries for as long as
 * the address spaces are used: the framework keeps a pointer to them.
 *
 * @param dev         The EPC device
 * @param mem         Array of address spaces, statically allocated by the
 *                    EPC driver
 * @param num_windows Number of address spaces the device supports
 *
 * @retval 0 Success
 * @retval -EINVAL Null device or window array, no windows, missing bitmap, zero page size,
 *                 no complete pages, insufficient bitmap capacity, or physical ranges of
 *                 complete pages that overlap or overflow
 */
int pcie_epc_mem_multi_init(const struct device *dev, struct pcie_epc_mem *mem,
			    unsigned int num_windows);

/**
 * @brief Cleanup the address spaces of the endpoint controller
 *
 * @param dev The EPC device whose address spaces are released
 */
void pcie_epc_mem_exit(const struct device *dev);

/**
 * @brief Allocate memory address from EPC addr space
 *
 * Invoke to allocate a memory address from the EPC address space. This is
 * usually done to map the remote RC address into the local system.
 *
 * @param dev  The EPC device on which memory has to be allocated
 * @param phys The physical address of the allocated space
 * @param size The size of the address space that has to be allocated
 *
 * @return The virtual address of the allocated space, NULL on failure
 */
void *pcie_epc_mem_alloc_addr(const struct device *dev, uintptr_t *phys, size_t size);

/**
 * @brief Free the allocated memory address
 *
 * Invoke to free the memory allocated using pcie_epc_mem_alloc_addr().
 *
 * @param dev       The EPC device on which memory was allocated
 * @param phys_addr The allocated physical address
 * @param size      The size of the allocated address space
 */
void pcie_epc_mem_free_addr(const struct device *dev, uintptr_t phys_addr, size_t size);

/**
 * @brief Allocate memory from the EPC DMA heap
 *
 * @param dev  The EPC device whose DMA heap is used
 * @param size The size of the allocation
 *
 * @return Pointer to the allocated memory, NULL on failure
 */
void *pcie_epc_dma_alloc(const struct device *dev, size_t size);

/**
 * @brief Allocate aligned memory from the EPC DMA heap
 *
 * @param dev       The EPC device whose DMA heap is used
 * @param alignment Alignment size
 * @param size      The size of the allocation
 *
 * @return Pointer to the allocated memory, NULL on failure
 */
void *pcie_epc_dma_memalign(const struct device *dev, size_t alignment, size_t size);

/**
 * @brief Free memory allocated from the EPC DMA heap
 *
 * @param dev The EPC device whose DMA heap is used
 * @param mem The memory to be freed
 */
void pcie_epc_dma_free(const struct device *dev, void *mem);

/**
 * @brief Transfer data between mapped host memory and local memory with DMA
 *
 * Invoke to copy data with the "System DMA" of the EPC device, a DMA
 * controller that does not understand PCI addresses and reaches the host
 * memory through an outbound window mapped with pcie_epc_map_addr(). Call
 * from thread context.
 *
 * @param dev         The EPC device whose DMA controller is used
 * @param mapped_addr Physical address in the outbound window, mapped on the
 *                    host memory
 * @param local_addr  Physical address of the local memory
 * @param size        Length of the transfer in bytes
 * @param fromdev     True to copy from the local memory to the host memory,
 *                    false to copy from the host memory to the local memory
 *
 * @retval 0 Success
 * @retval -EINVAL Invalid argument
 * @retval -ENOTSUP The EPC device has no DMA controller
 * @retval -errno Other negative errno returned by the EPC driver
 */
int pcie_epc_dma_xfer(const struct device *dev, uintptr_t mapped_addr, uintptr_t local_addr,
		      uint32_t size, bool fromdev);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_PCIE_ENDPOINT_PCIE_EPC_H_ */
