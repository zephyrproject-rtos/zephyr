/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "intc_mchp_eic_g1_priv.h"

#define EIC_NODE DT_NODELABEL(eic)

static const uint8_t porta[] = DT_PROP(EIC_NODE, porta_eic_lines);
static const uint8_t portb[] = DT_PROP(EIC_NODE, portb_eic_lines);
static const uint8_t portc[] = DT_PROP(EIC_NODE, portc_eic_lines);
static const uint8_t portd[] = DT_PROP(EIC_NODE, portd_eic_lines);

/*
 * EXTINT line of each pad of the PIC32CM5112GC00100 ATDF, -1 where there is none.
 * Each pair is one table byte: the even pin, then the odd pin.
 */
#define PORTA_LINES                                                                                \
	(0, 1), (2, 3), (4, 5), (6, 7), (8, 9), (10, 11), (12, 13), (14, 15), (0, 1), (2, 3),      \
		(4, -1)
#define PORTB_LINES (0, 1), (2, 3), (4, 5), (6, 8), (9, 10), (11, 12), (2, 14), (15, 0), (1, 2)
#define PORTC_LINES                                                                                \
	(0, 1), (2, 3), (4, 5), (6, -1), (-1, 9), (10, 11), (12, 13), (14, 15), (0, 1), (2, 3)
#define PORTD_LINES                                                                                \
	(-1, 1), (-1, -1), (2, 3), (-1, 4), (5, 6), (8, 9), (10, 11), (12, 13), (14, 15), (0, 1),  \
		(2, -1)

#define EVEN_LINE(even, odd) (even)
#define ODD_LINE(even, odd)  (odd)
#define BOTH_LINES(pair)     EVEN_LINE pair, ODD_LINE pair

#define LINE_MATCHES(line, mask, byte) ((line) < 0 || (int)FIELD_GET(mask, byte) == (line))

#define CHECK_BYTE(idx, pair, prop)                                                                \
	BUILD_ASSERT(LINE_MATCHES(EVEN_LINE pair, EIC_MCHP_G1_LINE_EVEN,                           \
				  DT_PROP_BY_IDX(EIC_NODE, prop, idx)) &&                          \
			     LINE_MATCHES(ODD_LINE pair, EIC_MCHP_G1_LINE_ODD,                     \
					  DT_PROP_BY_IDX(EIC_NODE, prop, idx)),                    \
		     "byte " #idx " of " #prop " does not match the ATDF")

#define CHECK_PORT(prop, ...) FOR_EACH_IDX_FIXED_ARG(CHECK_BYTE, (;), prop, __VA_ARGS__)

CHECK_PORT(porta_eic_lines, PORTA_LINES);
CHECK_PORT(portb_eic_lines, PORTB_LINES);
CHECK_PORT(portc_eic_lines, PORTC_LINES);
CHECK_PORT(portd_eic_lines, PORTD_LINES);

static const int8_t porta_lines[] = {FOR_EACH(BOTH_LINES, (,), PORTA_LINES)};
static const int8_t portb_lines[] = {FOR_EACH(BOTH_LINES, (,), PORTB_LINES)};
static const int8_t portc_lines[] = {FOR_EACH(BOTH_LINES, (,), PORTC_LINES)};
static const int8_t portd_lines[] = {FOR_EACH(BOTH_LINES, (,), PORTD_LINES)};

static void check_port(char port, const uint8_t *table, const int8_t *lines, size_t num_pins)
{
	for (size_t pin = 0; pin < num_pins; pin++) {
		if (lines[pin] < 0) {
			continue;
		}
		zassert_equal(eic_mchp_g1_line_from_pin((int)pin, table), (uint8_t)lines[pin],
			      "P%c%02zu", port, pin);
	}
}

static void check_out_of_range(char port, const uint8_t *table)
{
	zassert_equal(eic_mchp_g1_line_from_pin(-1, table), INTC_LINE_FREE, "P%c-1", port);
	for (int pin = 32; pin <= UINT8_MAX; pin++) {
		zassert_equal(eic_mchp_g1_line_from_pin(pin, table), INTC_LINE_FREE, "P%c%d", port,
			      pin);
	}
}

ZTEST(intc_mchp_eic_g1, test_porta)
{
	check_port('A', porta, porta_lines, ARRAY_SIZE(porta_lines));
}

ZTEST(intc_mchp_eic_g1, test_portb)
{
	check_port('B', portb, portb_lines, ARRAY_SIZE(portb_lines));
}

ZTEST(intc_mchp_eic_g1, test_portc)
{
	check_port('C', portc, portc_lines, ARRAY_SIZE(portc_lines));
}

ZTEST(intc_mchp_eic_g1, test_portd)
{
	check_port('D', portd, portd_lines, ARRAY_SIZE(portd_lines));
}

ZTEST(intc_mchp_eic_g1, test_pin_out_of_range)
{
	check_out_of_range('A', porta);
	check_out_of_range('B', portb);
	check_out_of_range('C', portc);
	check_out_of_range('D', portd);
}

ZTEST_SUITE(intc_mchp_eic_g1, NULL, NULL, NULL, NULL, NULL);
