/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Control of the Baochip bao1x BIO cores from the vex core
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MISC_BAO1X_BIO_BAO1X_BIO_H_
#define ZEPHYR_INCLUDE_DRIVERS_MISC_BAO1X_BIO_BAO1X_BIO_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Number of BIO cores */
#define BAO1X_BIO_NUM_CORES 4U

/** Size of the RAM of one BIO core, in bytes */
#define BAO1X_BIO_RAM_SIZE 4096U

/** Number of FIFOs, which the BIO cores and the vex core share */
#define BAO1X_BIO_NUM_FIFOS 4U

/** Number of words that a FIFO holds */
#define BAO1X_BIO_FIFO_DEPTH 8U

/** The events that the vex core and the BIO cores set and clear */
#define BAO1X_BIO_EVENTS_MASK 0x00ffffffU

/** Number of events that follow the level of a FIFO: two for each FIFO */
#define BAO1X_BIO_NUM_FIFO_EVENTS 8U

/** The event that follows the level of a FIFO: events 2n and 2n + 1 follow FIFO n */
#define BAO1X_BIO_FIFO_EVENT(n) (1U << (24U + (n)))

/** The event is set while the FIFO holds fewer words than the level */
#define BAO1X_BIO_FIFO_EVENT_LT 0x1U
/** The event is set while the FIFO holds as many words as the level */
#define BAO1X_BIO_FIFO_EVENT_EQ 0x2U
/** The event is set while the FIFO holds more words than the level */
#define BAO1X_BIO_FIFO_EVENT_GT 0x4U

/** Number of pins of the BIO, which the four cores share */
#define BAO1X_BIO_NUM_PINS 32U

/** Number of interrupts that the BIO raises with the vex core */
#define BAO1X_BIO_NUM_IRQS 4U

/** Number of windows of host memory that the BIO cores can be given access to */
#define BAO1X_BIO_NUM_DMA_WINDOWS 4U

/** Size that the base and the size of a window are multiples of, in bytes */
#define BAO1X_BIO_DMA_PAGE_SIZE 4096U

/**
 * @brief Load an image into the RAM of a BIO core
 *
 * Stops the core, copies the image to the start of its RAM, where the core starts
 * executing, and clears the rest of the RAM.
 *
 * @param dev BIO device
 * @param core Core, from 0
 * @param image Image
 * @param len Size of the image in bytes
 *
 * @retval 0 Success
 * @retval -EINVAL No such core, or the image does not fit in the RAM of a core
 */
int bao1x_bio_load(const struct device *dev, uint8_t core, const void *image, size_t len);

/**
 * @brief Start BIO cores from the start of their RAM
 *
 * Cores started by one call have their clock dividers in step. Starting a core
 * also empties the FIFO of the number of the core.
 *
 * @param dev BIO device
 * @param cores Bit mask of the cores, bit 0 being core 0
 *
 * @retval 0 Success
 * @retval -EINVAL The mask is empty or names a core that does not exist
 */
int bao1x_bio_start(const struct device *dev, uint8_t cores);

/**
 * @brief Stop BIO cores
 *
 * @param dev BIO device
 * @param cores Bit mask of the cores, bit 0 being core 0
 *
 * @retval 0 Success
 * @retval -EINVAL The mask is empty or names a core that does not exist
 */
int bao1x_bio_stop(const struct device *dev, uint8_t cores);

/**
 * @brief Read from the RAM of a BIO core
 *
 * The vex core reaches the RAM of a BIO core only while that core is stopped.
 *
 * @param dev BIO device
 * @param core Core, from 0
 * @param offset Offset into the RAM of the core, in bytes
 * @param buf Where to store the bytes
 * @param len Number of bytes to read
 *
 * @retval 0 Success
 * @retval -EINVAL No such core, or the range is not within the RAM of a core
 * @retval -EBUSY The core runs
 */
int bao1x_bio_read(const struct device *dev, uint8_t core, size_t offset, void *buf, size_t len);

/**
 * @brief Put a word into a FIFO
 *
 * Any BIO core, and the vex core itself, can take the word out again.
 *
 * @param dev BIO device
 * @param fifo FIFO, from 0
 * @param val The word
 *
 * @retval 0 Success
 * @retval -EINVAL No such FIFO
 * @retval -EAGAIN The FIFO is full
 */
int bao1x_bio_fifo_put(const struct device *dev, uint8_t fifo, uint32_t val);

/**
 * @brief Take a word from a FIFO
 *
 * @param dev BIO device
 * @param fifo FIFO, from 0
 * @param val Where to store the word
 *
 * @retval 0 Success
 * @retval -EINVAL No such FIFO
 * @retval -EAGAIN The FIFO is empty
 */
int bao1x_bio_fifo_get(const struct device *dev, uint8_t fifo, uint32_t *val);

/**
 * @brief Set events
 *
 * The BIO has one set of 32 events for its four cores and the vex core. A BIO core
 * stops at a read of its register x30 until one of the events that it watches is set.
 *
 * @param dev BIO device
 * @param events Events to set, within @ref BAO1X_BIO_EVENTS_MASK
 *
 * @retval 0 Success
 * @retval -EINVAL Events outside of @ref BAO1X_BIO_EVENTS_MASK
 */
int bao1x_bio_event_set(const struct device *dev, uint32_t events);

/**
 * @brief Clear events
 *
 * @param dev BIO device
 * @param events Events to clear, within @ref BAO1X_BIO_EVENTS_MASK
 *
 * @retval 0 Success
 * @retval -EINVAL Events outside of @ref BAO1X_BIO_EVENTS_MASK
 */
int bao1x_bio_event_clear(const struct device *dev, uint32_t events);

/**
 * @brief Get the events that are set
 *
 * @param dev BIO device
 *
 * @return The events, those of the FIFO levels in the bits of
 *         @ref BAO1X_BIO_FIFO_EVENT
 */
uint32_t bao1x_bio_event_get(const struct device *dev);

/**
 * @brief Make an event follow the level of a FIFO
 *
 * @param dev BIO device
 * @param event Event, from 0: events 2n and 2n + 1 follow FIFO n
 * @param when Any of @ref BAO1X_BIO_FIFO_EVENT_LT, @ref BAO1X_BIO_FIFO_EVENT_EQ and
 *             @ref BAO1X_BIO_FIFO_EVENT_GT, or zero for an event that is never set
 * @param level Number of words to compare the level of the FIFO with
 *
 * @retval 0 Success
 * @retval -EINVAL No such event, an unknown bit in @p when, or a level above
 *                 @ref BAO1X_BIO_FIFO_DEPTH
 */
int bao1x_bio_fifo_event_set(const struct device *dev, uint8_t event, uint8_t when,
			     uint8_t level);

/**
 * @brief Handler of an interrupt of the BIO
 *
 * Runs in interrupt context. The interrupt stays raised while one of its events is
 * set, so the handler must take them down: clear an event that a BIO core or the vex
 * core has set, or change the level of the FIFO that a FIFO event follows.
 *
 * @param dev BIO device
 * @param irq Interrupt, from 0
 * @param events The events of the interrupt that are set
 * @param user_data The pointer given to bao1x_bio_irq_set()
 */
typedef void (*bao1x_bio_irq_handler_t)(const struct device *dev, uint8_t irq, uint32_t events,
					void *user_data);

/**
 * @brief Choose the events that raise an interrupt of the BIO, and its handler
 *
 * The BIO has four interrupts with the vex core. Each is raised while any of the
 * events that it has been given is set.
 *
 * @param dev BIO device
 * @param irq Interrupt, from 0
 * @param events The events that raise the interrupt, zero to turn it off
 * @param handler Handler of the interrupt, or NULL with no events
 * @param user_data Pointer to pass to the handler
 *
 * @retval 0 Success
 * @retval -EINVAL No such interrupt, or events without a handler
 */
int bao1x_bio_irq_set(const struct device *dev, uint8_t irq, uint32_t events,
		      bao1x_bio_irq_handler_t handler, void *user_data);

/**
 * @brief Set the frequency of the quantum of a BIO core
 *
 * A BIO core that writes to its register x20 stops until its next quantum. A fractional
 * divider of the clock of the BIO makes the quanta, so the frequency that the core gets
 * is the nearest one that the divider has. The divider starts over, and the core no longer
 * takes its quanta from a pin.
 *
 * @param dev BIO device
 * @param core Core, from 0
 * @param freq_hz Frequency to ask for, in Hz
 * @param actual_hz Where to store the frequency that the divider makes, or NULL
 *
 * @retval 0 Success
 * @retval -EINVAL No such core, or a frequency of zero
 * @retval -ERANGE The divider cannot make a frequency near this one
 */
int bao1x_bio_quantum_set(const struct device *dev, uint8_t core, uint32_t freq_hz,
			  uint32_t *actual_hz);

/**
 * @brief Take the quanta of a BIO core from a pin
 *
 * A BIO core that writes to its register x20 then stops until the next rising edge of the
 * pin, which a BIO core or the pad drives. bao1x_bio_quantum_set() returns the core to its
 * divider.
 *
 * @param dev BIO device
 * @param core Core, from 0
 * @param pin Pin of the BIO, from 0
 *
 * @retval 0 Success
 * @retval -EINVAL No such core or pin
 */
int bao1x_bio_quantum_pin_set(const struct device *dev, uint8_t core, uint8_t pin);

/**
 * @brief Open or close a window of host memory for the BIO cores
 *
 * A BIO core reaches the memory and the peripherals of the SoC at their physical
 * addresses, from 0x40000000, but only within the windows that the vex core has
 * opened. All windows are closed at first. The BIO redirects an access outside of the
 * windows to the gutter, see bao1x_bio_dma_gutter_set(). The four cores share the windows.
 *
 * No BIO core may access host memory while the windows change.
 *
 * @param dev BIO device
 * @param window Window, from 0
 * @param base Physical address of the start of the window
 * @param size Size of the window in bytes, zero to close it
 *
 * @retval 0 Success
 * @retval -EINVAL No such window, or a base or size that is not a multiple of
 *                 @ref BAO1X_BIO_DMA_PAGE_SIZE, or a window that ends above 4 GiB
 */
int bao1x_bio_dma_window_set(const struct device *dev, uint8_t window, uintptr_t base,
			     size_t size);

/**
 * @brief Set where accesses of the BIO cores outside of the windows go
 *
 * @param dev BIO device
 * @param mem Physical address for accesses to memory, from 0x60000000
 * @param peri Physical address for accesses to peripherals, from 0x40000000
 *
 * @retval 0 Success
 */
int bao1x_bio_dma_gutter_set(const struct device *dev, uintptr_t mem, uintptr_t peri);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MISC_BAO1X_BIO_BAO1X_BIO_H_ */
