/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <esp_attr.h>
#include <esp_rom_gpio.h>
#include <soc/gpio_sig_map.h>
#include <soc/io_mux_reg.h>
#include <soc/soc.h>
#include <soc/soc_caps.h>
#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
#ifndef FILTER_EN
#include <soc/io_mux_struct.h>
#endif
#include <hal/dedic_gpio_cpu_ll.h>
#endif

#include <errno.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dt-bindings/gpio/espressif-esp32-gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define ZEPHYR_USER_NODE DT_PATH(zephyr_user)

#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
#if DT_NODE_HAS_PROP(ZEPHYR_USER_NODE, pwms) && defined(CONFIG_PWM)
#define USE_PWM_PULSE_GEN 1
#include <zephyr/drivers/pwm.h>
#else
#define USE_PWM_PULSE_GEN 0
#endif

#if USE_PWM_PULSE_GEN
/*
 * Derive pulse widths from pwm_get_cycles_per_sec() so the test does not
 * assume a fixed PWM timer clock across SoCs:
 * - glitch: period = 101 ticks (prime, sweeps sampling clock phase and maps
 *           1..50 ticks 1:1 through pwm_mc_esp32's integer duty percentage),
 *           pulse <= 10 ns (1 tick = 6.25 ns at 160 MHz, below the 1-cycle
 *           IO_MUX filter guarantee whether IO_MUX runs at XTAL or 80 MHz)
 * - valid:  pulse = pwm_clk_hz / 1 MHz (1.0 us), period = 10 * pulse (10 us)
 */
#define PWM_GLITCH_PERIOD_CYCLES 101U
#define PWM_GLITCH_MIN_CLK_HZ    80000000ULL
#define PWM_GLITCH_TARGET_HZ     100000000ULL
#define PWM_GLITCH_WINDOW_US     200U
#define PWM_VALID_TARGET_HZ      1000000ULL
#define PWM_VALID_PERIOD_MULT    10U
#define PWM_VALID_WINDOW_US      200U
#else
#if defined(CPU_GPIO_OUT0_IDX)
#define DEDIC_GPIO_OUT0_SIG CPU_GPIO_OUT0_IDX
#elif defined(PRO_ALONEGPIO_OUT0_IDX)
#define DEDIC_GPIO_OUT0_SIG PRO_ALONEGPIO_OUT0_IDX
#elif defined(CORE_GPIO_OUT_PAD_OUT0_IDX)
#define DEDIC_GPIO_OUT0_SIG CORE_GPIO_OUT_PAD_OUT0_IDX
#elif defined(CORE0_GPIO_OUT0_IDX)
#define DEDIC_GPIO_OUT0_SIG CORE0_GPIO_OUT0_IDX
#else
#error "Unsupported SoC: dedicated GPIO output signal index not found"
#endif

#define GLITCH_PULSE_COUNT 16U
#endif /* USE_PWM_PULSE_GEN */

#define VALID_PULSE_COUNT 4U
#endif /* SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER */

static const struct gpio_dt_spec filter_pin = GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, filter_gpios);
static const struct gpio_dt_spec aux_pin = GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, aux_gpios);
#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER && USE_PWM_PULSE_GEN
static const struct pwm_dt_spec pwm_pulse = PWM_DT_SPEC_GET(ZEPHYR_USER_NODE);
static const struct gpio_dt_spec loopback_pin = GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, loopback_gpios);
#else
#define loopback_pin aux_pin
#endif

#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
static bool is_pin_filter_enabled(uint32_t io_pin)
{
#ifdef FILTER_EN
	return REG_GET_BIT(IO_MUX_GPIO0_REG + (io_pin * 4U), FILTER_EN) != 0U;
#else
	return IO_MUX.gpio[io_pin].filter_en != 0U;
#endif
}

struct loopback_cb_ctx {
	struct gpio_callback cb;
	atomic_t edge_count;
	bool cb_registered;
};

static struct loopback_cb_ctx loopback_ctx;

#if USE_PWM_PULSE_GEN
static int pwm_measure_edges(uint32_t period_cycles, uint32_t pulse_cycles, uint32_t duration_us,
			     atomic_val_t *out_edges)
{
	int ret;

	/*
	 * Start PWM and wait one period before enabling the GPIO interrupt so
	 * the initial FORCE_LOW -> ACTIVE_HIGH transition is not counted.
	 */
	ret = pwm_set_cycles(pwm_pulse.dev, pwm_pulse.channel, period_cycles, pulse_cycles,
			     pwm_pulse.flags);
	if (ret != 0) {
		return ret;
	}

	k_busy_wait(15);

	atomic_set(&loopback_ctx.edge_count, 0);
	ret = gpio_pin_interrupt_configure(loopback_pin.port, loopback_pin.pin,
					   GPIO_INT_EDGE_RISING);
	if (ret != 0) {
		(void)pwm_set_cycles(pwm_pulse.dev, pwm_pulse.channel, period_cycles, 0U,
				     pwm_pulse.flags);
		return ret;
	}

	k_busy_wait(duration_us);

	ret = gpio_pin_interrupt_configure(loopback_pin.port, loopback_pin.pin, GPIO_INT_DISABLE);
	*out_edges = atomic_get(&loopback_ctx.edge_count);

	(void)pwm_set_cycles(pwm_pulse.dev, pwm_pulse.channel, period_cycles, 0U, pwm_pulse.flags);
	return ret;
}
#else
static void IRAM_ATTR __noinline emit_short_glitch_pulse(void)
{
	dedic_gpio_cpu_ll_write_all(1U);
	dedic_gpio_cpu_ll_write_all(0U);
}
#endif

static void loopback_cb_handler(const struct device *port, struct gpio_callback *cb,
				gpio_port_pins_t pins)
{
	struct loopback_cb_ctx *ctx = CONTAINER_OF(cb, struct loopback_cb_ctx, cb);

	ARG_UNUSED(pins);

	if (atomic_inc(&ctx->edge_count) >= 15) {
		(void)gpio_pin_interrupt_configure(port, loopback_pin.pin, GPIO_INT_DISABLE);
	}
}

static void gpio_glitch_filter_after(void *fixture)
{
	ARG_UNUSED(fixture);

#if USE_PWM_PULSE_GEN
	(void)pwm_set_cycles(pwm_pulse.dev, pwm_pulse.channel, PWM_GLITCH_PERIOD_CYCLES, 0U,
			     pwm_pulse.flags);
#endif
	if (loopback_ctx.cb_registered) {
		(void)gpio_pin_interrupt_configure(loopback_pin.port, loopback_pin.pin,
						   GPIO_INT_DISABLE);
		(void)gpio_remove_callback(loopback_pin.port, &loopback_ctx.cb);
		loopback_ctx.cb_registered = false;
		(void)gpio_pin_configure(loopback_pin.port, loopback_pin.pin, GPIO_DISCONNECTED);
	}
}
#else
static void gpio_glitch_filter_after(void *fixture)
{
	ARG_UNUSED(fixture);
}
#endif

static void *gpio_glitch_filter_setup(void)
{
	zassert_true(gpio_is_ready_dt(&filter_pin), "filter_pin controller not ready");
	zassert_true(gpio_is_ready_dt(&aux_pin), "aux_pin controller not ready");
#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER && USE_PWM_PULSE_GEN
	zassert_true(gpio_is_ready_dt(&loopback_pin), "loopback_pin controller not ready");
	zassert_true(pwm_is_ready_dt(&pwm_pulse), "PWM pulse generator not ready");
#endif

	return NULL;
}

ZTEST(esp32_gpio_glitch_filter, test_glitch_filter_invalid_args)
{
	int ret;

	ret = gpio_pin_configure(aux_pin.port, aux_pin.pin,
				 GPIO_OUTPUT | ESP32_GPIO_PIN_GLITCH_FILTER_EN);
#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
	zassert_equal(ret, -EINVAL, "Expected -EINVAL without GPIO_INPUT, got %d", ret);
#else
	zassert_equal(ret, -ENOTSUP, "Expected -ENOTSUP on unsupported SoC, got %d", ret);
#endif
}

ZTEST(esp32_gpio_glitch_filter, test_glitch_filter_enable_disable)
{
	int ret;

	ret = gpio_pin_configure(aux_pin.port, aux_pin.pin,
				 GPIO_INPUT | ESP32_GPIO_PIN_GLITCH_FILTER_EN);
#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
	zassert_equal(ret, 0, "Failed to enable glitch filter (%d)", ret);
	zassert_true(is_pin_filter_enabled(aux_pin.pin), "IO_MUX FILTER_EN bit not set");

	ret = gpio_pin_configure(aux_pin.port, aux_pin.pin, GPIO_INPUT);
	zassert_equal(ret, 0, "Failed to disable glitch filter (%d)", ret);
	zassert_false(is_pin_filter_enabled(aux_pin.pin), "IO_MUX FILTER_EN bit still set");

	ret = gpio_pin_configure(aux_pin.port, aux_pin.pin,
				 GPIO_OUTPUT | ESP32_GPIO_PIN_IN_EN |
					 ESP32_GPIO_PIN_GLITCH_FILTER_EN);
	zassert_equal(ret, 0, "Failed to enable glitch filter with PIN_IN_EN (%d)", ret);
	zassert_true(is_pin_filter_enabled(aux_pin.pin),
		     "IO_MUX FILTER_EN bit not set with PIN_IN_EN");

	ret = gpio_pin_configure(aux_pin.port, aux_pin.pin, GPIO_OUTPUT | ESP32_GPIO_PIN_IN_EN);
	zassert_equal(ret, 0, "Failed to disable glitch filter with PIN_IN_EN (%d)", ret);
	zassert_false(is_pin_filter_enabled(aux_pin.pin),
		      "IO_MUX FILTER_EN bit not cleared with PIN_IN_EN");
#else
	zassert_equal(ret, -ENOTSUP, "Expected -ENOTSUP on unsupported SoC, got %d", ret);
#endif
}

ZTEST(esp32_gpio_glitch_filter, test_glitch_filter_dt_and_reconfig)
{
	int ret;

	ret = gpio_pin_configure_dt(&filter_pin, GPIO_INPUT);
#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
	zassert_equal(ret, 0, "Failed to configure filter_pin from DT (%d)", ret);
	zassert_true(is_pin_filter_enabled(filter_pin.pin), "DT glitch filter flag not applied");

	/* Reconfigure the same pin with glitch filter still enabled */
	ret = gpio_pin_configure_dt(&filter_pin, GPIO_INPUT | GPIO_PULL_UP);
	zassert_equal(ret, 0, "Failed to reconfigure filter_pin (%d)", ret);
	zassert_true(is_pin_filter_enabled(filter_pin.pin),
		     "IO_MUX FILTER_EN cleared after reconfig");

	/* Enable glitch filter on a second pin concurrently */
	ret = gpio_pin_configure(aux_pin.port, aux_pin.pin,
				 GPIO_INPUT | ESP32_GPIO_PIN_GLITCH_FILTER_EN);
	zassert_equal(ret, 0, "Failed to enable glitch filter on aux_pin (%d)", ret);
	zassert_true(is_pin_filter_enabled(aux_pin.pin), "aux_pin FILTER_EN not set");

	/* Disable on filter_pin; aux_pin must remain filtered */
	ret = gpio_pin_configure(filter_pin.port, filter_pin.pin, GPIO_INPUT);
	zassert_equal(ret, 0, "Failed to disable filter_pin glitch filter (%d)", ret);
	zassert_false(is_pin_filter_enabled(filter_pin.pin), "filter_pin FILTER_EN not cleared");
	zassert_true(is_pin_filter_enabled(aux_pin.pin), "aux_pin FILTER_EN unexpectedly cleared");

	/* Switching aux_pin to output-only must disable its glitch filter */
	ret = gpio_pin_configure(aux_pin.port, aux_pin.pin, GPIO_OUTPUT_LOW);
	zassert_equal(ret, 0, "Failed to switch aux_pin to output (%d)", ret);
	zassert_false(is_pin_filter_enabled(aux_pin.pin),
		      "aux_pin FILTER_EN not cleared on output switch");
#else
	zassert_equal(ret, -ENOTSUP, "Expected -ENOTSUP on unsupported SoC, got %d", ret);
#endif
}

ZTEST(esp32_gpio_glitch_filter, test_glitch_filter_functional_loopback)
{
#if SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER
	int ret;
#if USE_PWM_PULSE_GEN
	uint64_t pwm_clk_hz = 0ULL;
	uint32_t glitch_pulse;
	uint32_t valid_pulse;
	uint32_t valid_period;
#else
	uint32_t i;
#endif
	atomic_val_t edges_off;
	atomic_val_t edges_on;
	atomic_val_t edges_valid;

#if USE_PWM_PULSE_GEN
	ret = pwm_get_cycles_per_sec(pwm_pulse.dev, pwm_pulse.channel, &pwm_clk_hz);
	zassert_equal(ret, 0, "Failed to query PWM clock (%d)", ret);
	zassert_true(pwm_clk_hz >= PWM_GLITCH_MIN_CLK_HZ,
		     "PWM clock too slow for glitch pulse (%llu Hz)",
		     (unsigned long long)pwm_clk_hz);
	glitch_pulse = MAX(1U, (uint32_t)(pwm_clk_hz / PWM_GLITCH_TARGET_HZ));
	valid_pulse = (uint32_t)(pwm_clk_hz / PWM_VALID_TARGET_HZ);
	valid_period = valid_pulse * PWM_VALID_PERIOD_MULT;

	/* Keep MCPWM output signal muxed on loopback_pin while enabling input */
	ret = gpio_pin_configure(loopback_pin.port, loopback_pin.pin,
				 GPIO_INPUT | ESP32_GPIO_PIN_OUT_EN);
	zassert_equal(ret, 0, "Failed to configure loopback_pin (%d)", ret);
	zassert_false(is_pin_filter_enabled(loopback_pin.pin),
		      "IO_MUX FILTER_EN unexpectedly set");
#else
	/* Enable both input and output on aux_pin, then route dedicated GPIO ch0 to its output */
	ret = gpio_pin_configure(loopback_pin.port, loopback_pin.pin, GPIO_INPUT | GPIO_OUTPUT_LOW);
	zassert_equal(ret, 0, "Failed to configure aux_pin (%d)", ret);
	zassert_false(is_pin_filter_enabled(loopback_pin.pin),
		      "IO_MUX FILTER_EN unexpectedly set");

	dedic_gpio_cpu_ll_enable_output(BIT(0));
	dedic_gpio_cpu_ll_write_all(0U);
	esp_rom_gpio_connect_out_signal(loopback_pin.pin, DEDIC_GPIO_OUT0_SIG, false, false);
#endif

	gpio_init_callback(&loopback_ctx.cb, loopback_cb_handler, BIT(loopback_pin.pin));
	ret = gpio_add_callback(loopback_pin.port, &loopback_ctx.cb);
	zassert_equal(ret, 0, "Failed to add callback (%d)", ret);
	loopback_ctx.cb_registered = true;

	/* Pass 1: Filter OFF + short glitch pulses must be detected */
#if USE_PWM_PULSE_GEN
	ret = pwm_measure_edges(PWM_GLITCH_PERIOD_CYCLES, glitch_pulse,
				PWM_GLITCH_WINDOW_US, &edges_off);
	zassert_equal(ret, 0, "Failed to measure PWM glitch pulses (%d)", ret);
#else
	atomic_set(&loopback_ctx.edge_count, 0);
	ret = gpio_pin_interrupt_configure(loopback_pin.port, loopback_pin.pin,
					   GPIO_INT_EDGE_RISING);
	zassert_equal(ret, 0, "Failed to enable rising-edge interrupt (%d)", ret);

	for (i = 0U; i < GLITCH_PULSE_COUNT; i++) {
		unsigned int key = irq_lock();

		emit_short_glitch_pulse();
		irq_unlock(key);
		k_busy_wait(2);
	}

	edges_off = atomic_get(&loopback_ctx.edge_count);
#endif
	zassert_true(edges_off > 0, "Filter OFF: expected edges from short pulses, got %ld",
		     (long)edges_off);

	/* Pass 2a: Filter ON + short pulses must be completely suppressed */
	ret = gpio_pin_interrupt_configure(loopback_pin.port, loopback_pin.pin, GPIO_INT_DISABLE);
	zassert_equal(ret, 0, "Failed to disable interrupt (%d)", ret);

	ret = gpio_pin_configure(loopback_pin.port, loopback_pin.pin,
				 GPIO_INPUT | ESP32_GPIO_PIN_OUT_EN |
					 ESP32_GPIO_PIN_GLITCH_FILTER_EN);
	zassert_equal(ret, 0, "Failed to enable glitch filter on loopback_pin (%d)", ret);
	zassert_true(is_pin_filter_enabled(loopback_pin.pin), "IO_MUX FILTER_EN bit not set");

#if USE_PWM_PULSE_GEN
	ret = pwm_measure_edges(PWM_GLITCH_PERIOD_CYCLES, glitch_pulse,
				PWM_GLITCH_WINDOW_US, &edges_on);
	zassert_equal(ret, 0, "Failed to measure PWM glitch pulses (%d)", ret);
#else
	atomic_set(&loopback_ctx.edge_count, 0);
	ret = gpio_pin_interrupt_configure(loopback_pin.port, loopback_pin.pin,
					   GPIO_INT_EDGE_RISING);
	zassert_equal(ret, 0, "Failed to re-enable rising-edge interrupt (%d)", ret);

	for (i = 0U; i < GLITCH_PULSE_COUNT; i++) {
		unsigned int key = irq_lock();

		emit_short_glitch_pulse();
		irq_unlock(key);
		k_busy_wait(2);
	}

	edges_on = atomic_get(&loopback_ctx.edge_count);
#endif
	TC_PRINT("Glitch pulses: filter OFF=%ld, filter ON=%ld\n",
		 (long)edges_off, (long)edges_on);
	zassert_equal(edges_on, 0, "Filter ON: expected no edges from glitches, got %ld",
		      (long)edges_on);

	/* Pass 2b: Filter ON + valid (>= 1 us) pulses must pass through */
#if USE_PWM_PULSE_GEN
	ret = pwm_measure_edges(valid_period, valid_pulse,
				PWM_VALID_WINDOW_US, &edges_valid);
	zassert_equal(ret, 0, "Failed to measure PWM valid pulses (%d)", ret);
#else
	atomic_set(&loopback_ctx.edge_count, 0);
	for (i = 0U; i < VALID_PULSE_COUNT; i++) {
		dedic_gpio_cpu_ll_write_all(1U);
		k_busy_wait(1);
		dedic_gpio_cpu_ll_write_all(0U);
		k_busy_wait(2);
	}

	edges_valid = atomic_get(&loopback_ctx.edge_count);
#endif
	TC_PRINT("Valid pulses: filter ON=%ld\n", (long)edges_valid);
	zassert_true(edges_valid >= (atomic_val_t)VALID_PULSE_COUNT,
		     "Filter ON: expected at least %u edges from valid pulses, got %ld",
		     VALID_PULSE_COUNT, (long)edges_valid);

	/* Cleanup */
	ret = gpio_pin_interrupt_configure(loopback_pin.port, loopback_pin.pin, GPIO_INT_DISABLE);
	zassert_equal(ret, 0, "Failed to disable interrupt (%d)", ret);
	ret = gpio_remove_callback(loopback_pin.port, &loopback_ctx.cb);
	zassert_equal(ret, 0, "Failed to remove callback (%d)", ret);
	loopback_ctx.cb_registered = false;
	ret = gpio_pin_configure(loopback_pin.port, loopback_pin.pin, GPIO_DISCONNECTED);
	zassert_equal(ret, 0, "Failed to disconnect loopback_pin (%d)", ret);
	zassert_false(is_pin_filter_enabled(loopback_pin.pin),
		      "IO_MUX FILTER_EN bit not cleared after cleanup");
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(esp32_gpio_glitch_filter, NULL, gpio_glitch_filter_setup, NULL,
	    gpio_glitch_filter_after, NULL);
