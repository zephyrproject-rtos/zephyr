/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The FIFOs, the quantum, the pins and the events of the bao1x BIO cores, as a BIO core
 *        uses them
 *
 * A BIO core has its I/O in the registers x16 to x31. The compiler does not know these
 * registers, as the ABI of a BIO core is ilp32e, so the instructions that use them are
 * spelled out here.
 */

#ifndef ZEPHYR_SOC_BAOCHIP_BAO1X_BAO1X_BIO_CORE_H_
#define ZEPHYR_SOC_BAOCHIP_BAO1X_BAO1X_BIO_CORE_H_

#include <stdint.h>

#include <zephyr/toolchain.h>

/** Number of FIFOs, which the four BIO cores and the vex core share */
#define BAO1X_BIO_CORE_NUM_FIFOS 4U

/**
 * @brief Take a word from a FIFO
 *
 * The core stops until the FIFO has a word.
 *
 * @param fifo FIFO, from 0 to 3
 *
 * @return The word
 */
static ALWAYS_INLINE uint32_t bao1x_bio_core_fifo_get(uint8_t fifo)
{
	register uint32_t a0 __asm__("a0");

	/* mv a0, x16 and so on to x19 */
	switch (fifo) {
	case 0:
		__asm__ volatile(".4byte 0x00080513" : "=r" (a0));
		break;
	case 1:
		__asm__ volatile(".4byte 0x00088513" : "=r" (a0));
		break;
	case 2:
		__asm__ volatile(".4byte 0x00090513" : "=r" (a0));
		break;
	default:
		__asm__ volatile(".4byte 0x00098513" : "=r" (a0));
		break;
	}

	return a0;
}

/**
 * @brief Put a word into a FIFO
 *
 * The core stops until the FIFO has room.
 *
 * @param fifo FIFO, from 0 to 3
 * @param val The word
 */
static ALWAYS_INLINE void bao1x_bio_core_fifo_put(uint8_t fifo, uint32_t val)
{
	register uint32_t a0 __asm__("a0") = val;

	/* mv x16, a0 and so on to x19 */
	switch (fifo) {
	case 0:
		__asm__ volatile(".4byte 0x00050813" : : "r" (a0));
		break;
	case 1:
		__asm__ volatile(".4byte 0x00050893" : : "r" (a0));
		break;
	case 2:
		__asm__ volatile(".4byte 0x00050913" : : "r" (a0));
		break;
	default:
		__asm__ volatile(".4byte 0x00050993" : : "r" (a0));
		break;
	}
}

/**
 * @brief Wait for the next quantum
 *
 * The core stops until the divider of its quantum ticks, or until the next rising edge of
 * a pin, as the vex core has set.
 */
static ALWAYS_INLINE void bao1x_bio_core_quantum_wait(void)
{
	/* mv x20, zero */
	__asm__ volatile(".4byte 0x00000a13");
}

/**
 * @brief Choose the pins that the other pin functions change
 *
 * Each core has its own mask, which is zero at first.
 *
 * @param pins The pins, one bit each
 */
static ALWAYS_INLINE void bao1x_bio_core_pin_mask(uint32_t pins)
{
	register uint32_t a0 __asm__("a0") = pins;

	/* mv x26, a0 */
	__asm__ volatile(".4byte 0x00050d13" : : "r" (a0));
}

/**
 * @brief Drive the pins of the mask to levels
 *
 * @param levels The levels, one bit for each pin
 */
static ALWAYS_INLINE void bao1x_bio_core_pin_write(uint32_t levels)
{
	register uint32_t a0 __asm__("a0") = levels;

	/* mv x21, a0 */
	__asm__ volatile(".4byte 0x00050a93" : : "r" (a0));
}

/**
 * @brief Read the levels of all pins
 *
 * @return The levels, one bit for each pin
 */
static ALWAYS_INLINE uint32_t bao1x_bio_core_pin_read(void)
{
	register uint32_t a0 __asm__("a0");

	/* mv a0, x21 */
	__asm__ volatile(".4byte 0x000a8513" : "=r" (a0));

	return a0;
}

/**
 * @brief Drive pins of the mask high
 *
 * @param pins The pins, one bit each
 */
static ALWAYS_INLINE void bao1x_bio_core_pin_set(uint32_t pins)
{
	register uint32_t a0 __asm__("a0") = pins;

	/* mv x22, a0 */
	__asm__ volatile(".4byte 0x00050b13" : : "r" (a0));
}

/**
 * @brief Drive pins of the mask low
 *
 * @param pins The pins, one bit each
 */
static ALWAYS_INLINE void bao1x_bio_core_pin_clear(uint32_t pins)
{
	/* x23 clears the pins whose bits are zero */
	register uint32_t a0 __asm__("a0") = ~pins;

	/* mv x23, a0 */
	__asm__ volatile(".4byte 0x00050b93" : : "r" (a0));
}

/**
 * @brief Make pins of the mask outputs
 *
 * @param pins The pins, one bit each
 */
static ALWAYS_INLINE void bao1x_bio_core_pin_output(uint32_t pins)
{
	register uint32_t a0 __asm__("a0") = pins;

	/* mv x24, a0 */
	__asm__ volatile(".4byte 0x00050c13" : : "r" (a0));
}

/**
 * @brief Make pins of the mask inputs
 *
 * @param pins The pins, one bit each
 */
static ALWAYS_INLINE void bao1x_bio_core_pin_input(uint32_t pins)
{
	register uint32_t a0 __asm__("a0") = pins;

	/* mv x25, a0 */
	__asm__ volatile(".4byte 0x00050c93" : : "r" (a0));
}

/**
 * @brief Choose the events that bao1x_bio_core_event_wait() waits for
 *
 * @param mask The events
 */
static ALWAYS_INLINE void bao1x_bio_core_event_mask(uint32_t mask)
{
	register uint32_t a0 __asm__("a0") = mask;

	/* mv x27, a0 */
	__asm__ volatile(".4byte 0x00050d93" : : "r" (a0));
}

/**
 * @brief Set events
 *
 * @param events The events, of the lower 24
 */
static ALWAYS_INLINE void bao1x_bio_core_event_set(uint32_t events)
{
	register uint32_t a0 __asm__("a0") = events;

	/* mv x28, a0 */
	__asm__ volatile(".4byte 0x00050e13" : : "r" (a0));
}

/**
 * @brief Clear events
 *
 * @param events The events, of the lower 24
 */
static ALWAYS_INLINE void bao1x_bio_core_event_clear(uint32_t events)
{
	register uint32_t a0 __asm__("a0") = events;

	/* mv x29, a0 */
	__asm__ volatile(".4byte 0x00050e93" : : "r" (a0));
}

/**
 * @brief Wait for an event
 *
 * The core stops until one of the events of bao1x_bio_core_event_mask() is set.
 *
 * @return All events that are set, also those outside of the mask
 */
static ALWAYS_INLINE uint32_t bao1x_bio_core_event_wait(void)
{
	register uint32_t a0 __asm__("a0");

	/* mv a0, x30 */
	__asm__ volatile(".4byte 0x000f0513" : "=r" (a0));

	return a0;
}

#endif /* ZEPHYR_SOC_BAOCHIP_BAO1X_BAO1X_BIO_CORE_H_ */
