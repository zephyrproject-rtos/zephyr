/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_DRIVERS_UART_VIRTIO_CONSOLE_ISR_H_
#define TESTS_DRIVERS_UART_VIRTIO_CONSOLE_ISR_H_

#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/virtio/virtqueue.h>

void virtio_pci_isr(const struct device *dev);
void __real_virtio_isr(const struct device *dev, uint8_t status, struct virtq *vqs, uint16_t count);
void __wrap_virtio_isr(const struct device *dev, uint8_t status, struct virtq *vqs, uint16_t count);

#endif /* TESTS_DRIVERS_UART_VIRTIO_CONSOLE_ISR_H_ */
