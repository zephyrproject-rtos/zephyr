/*
 * Copyright (c) 2010, 2013-2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Low-level debug output
 *
 * Low-level debugging output. Platform installs a character output routine at
 * init time. If no routine is installed, a nop routine is called.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/printk-hooks.h>
#include <stdarg.h>
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/cbprintf.h>
#include <zephyr/llext/symbol.h>

/* Option present only when CONFIG_USERSPACE enabled. */
#ifndef CONFIG_PRINTK_BUFFER_SIZE
#define CONFIG_PRINTK_BUFFER_SIZE 0
#endif

#ifdef CONFIG_PRINTK

#if defined(CONFIG_PRINTK_SYNC)
static struct k_spinlock lock;
#endif

/**
 * @brief Default character output routine that does nothing
 * @param c Character to swallow
 *
 * Note this is defined as a weak symbol, allowing architecture code
 * to override it where possible to enable very early logging.
 *
 * @return 0
 */
/* LCOV_EXCL_START */
__attribute__((weak)) int arch_printk_char_out(int c)
{
	ARG_UNUSED(c);

	/* do nothing */
	return 0;
}
/* LCOV_EXCL_STOP */

static printk_hook_fn_t _char_out = arch_printk_char_out;

void __printk_hook_install(printk_hook_fn_t fn)
{
	_char_out = fn;
}

printk_hook_fn_t __printk_get_hook(void)
{
	return _char_out;
}

#if defined(CONFIG_PRINTK_SYNC)
/*
 * Latched by printk_panic(). Plain bool, not an atomic: one way only, and
 * a reader that misses the update just takes the lock as before.
 */
static bool panic_mode;
#endif

void printk_panic(void)
{
#if defined(CONFIG_PRINTK_SYNC)
	panic_mode = true;
#endif
}

struct buf_out_context {
#ifdef CONFIG_PICOLIBC
	FILE file;
#endif
	unsigned int buf_count;
	char buf[CONFIG_PRINTK_BUFFER_SIZE];
};

static void buf_flush(struct buf_out_context *ctx)
{
	k_str_out(ctx->buf, ctx->buf_count);
	ctx->buf_count = 0U;
}

static int buf_char_out(int c, void *ctx_p)
{
	struct buf_out_context *ctx = ctx_p;

	ctx->buf[ctx->buf_count] = c;
	++ctx->buf_count;
	if (ctx->buf_count == CONFIG_PRINTK_BUFFER_SIZE) {
		buf_flush(ctx);
	}

	return c;
}

static int char_out(int c, void *ctx_p)
{
	ARG_UNUSED(ctx_p);
	return _char_out(c);
}

#ifdef CONFIG_PICOLIBC
/*
 * Output functions of the type that a FILE takes. The character is passed
 * on as a non-negative value: char may be signed, and a negative result
 * makes the C library give up on the rest of the output.
 */
static int buf_file_out(char c, FILE *file)
{
	struct buf_out_context *ctx = CONTAINER_OF(file, struct buf_out_context, file);

	return buf_char_out((int)(unsigned char)c, ctx);
}

static int file_out(char c, FILE *file)
{
	ARG_UNUSED(file);

	return char_out((int)(unsigned char)c, NULL);
}
#endif

/*
 * Format straight to the platform's character output hook, through a
 * private unbuffered stream. Never stdout, never the logging subsystem,
 * so no shared buffer and no lock of our own.
 */
static void vprintk_core(const char *fmt, va_list ap)
{
#ifdef CONFIG_PICOLIBC
	FILE console = FDEV_SETUP_STREAM(file_out, NULL, NULL, _FDEV_SETUP_WRITE);
	(void) vfprintf(&console, fmt, ap);
#else
	cbvprintf(char_out, NULL, fmt, ap);
#endif
}

/*
 * Format from user mode. The character output hook lives in kernel memory
 * and cannot be reached from a user thread, so buffer here and hand the
 * result to the kernel through k_str_out().
 */
static void vprintk_user(const char *fmt, va_list ap)
{
	struct buf_out_context ctx = {
#ifdef CONFIG_PICOLIBC
		.file = FDEV_SETUP_STREAM(buf_file_out, NULL, NULL, _FDEV_SETUP_WRITE),
#else
		0
#endif
	};

#ifdef CONFIG_PICOLIBC
	(void) vfprintf(&ctx.file, fmt, ap);
#else
	cbvprintf(buf_char_out, &ctx, fmt, ap);
#endif
	if (ctx.buf_count) {
		buf_flush(&ctx);
	}
}

void vprintk_unlocked(const char *fmt, va_list ap)
{
	if (k_is_user_context()) {
		vprintk_user(fmt, ap);
		return;
	}

	vprintk_core(fmt, ap);
}
EXPORT_SYMBOL(vprintk_unlocked);

void printk_unlocked(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);

	vprintk_unlocked(fmt, ap);

	va_end(ap);
}
EXPORT_SYMBOL(printk_unlocked);

void vprintk(const char *fmt, va_list ap)
{
	if (IS_ENABLED(CONFIG_LOG_PRINTK)) {
		z_log_vprintk(fmt, ap);
		return;
	}

	if (k_is_user_context()) {
		vprintk_user(fmt, ap);
	} else {
		compiler_barrier();
#ifdef CONFIG_PRINTK_SYNC
		if (!panic_mode) {
			k_spinlock_key_t key = k_spin_lock(&lock);

			vprintk_core(fmt, ap);
			k_spin_unlock(&lock, key);
		} else {
			vprintk_core(fmt, ap);
		}
#else
		vprintk_core(fmt, ap);
#endif
	}
}
EXPORT_SYMBOL(vprintk);

static void str_out_chars(const char *c, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		_char_out(c[i]);
	}
}

void z_impl_k_str_out(char *c, size_t n)
{
#ifdef CONFIG_PRINTK_SYNC
	if (!panic_mode) {
		k_spinlock_key_t key = k_spin_lock(&lock);

		str_out_chars(c, n);
		k_spin_unlock(&lock, key);
	} else {
		str_out_chars(c, n);
	}
#else
	str_out_chars(c, n);
#endif
}

#ifdef CONFIG_USERSPACE
static inline void z_vrfy_k_str_out(char *c, size_t n)
{
	K_OOPS(K_SYSCALL_MEMORY_READ(c, n));
	z_impl_k_str_out((char *)c, n);
}
#include <zephyr/syscalls/k_str_out_mrsh.c>
#endif /* CONFIG_USERSPACE */

/**
 * @brief Output a string
 *
 * Output a string on output installed by platform at init time. Some
 * printf-like formatting is available.
 *
 * Available formatting:
 * - %x/%X:  outputs a number in hexadecimal format
 * - %s:     outputs a null-terminated string
 * - %p:     pointer, same as %x with a 0x prefix
 * - %u:     outputs a number in unsigned decimal format
 * - %d/%i:  outputs a number in signed decimal format
 *
 * Field width (with or without leading zeroes) is supported.
 * Length attributes h, hh, l, ll and z are supported. However, integral
 * values with %lld and %lli are only printed if they fit in a long
 * otherwise 'ERR' is printed. Full 64-bit values may be printed with %llx.
 *
 * @param fmt formatted string to output
 */

#ifndef CONFIG_LOG_PRINTK_STATIC
void printk(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);

	vprintk(fmt, ap);

	va_end(ap);
}
EXPORT_SYMBOL(printk);
#endif

#endif /* defined(CONFIG_PRINTK) */

#ifndef CONFIG_PICOLIBC

struct str_context {
	char *str;
	int max;
	int count;
};

static int str_out(int c, void *context)
{
	struct str_context *ctx = context;
	if ((ctx->str == NULL) || (ctx->count >= ctx->max)) {
		++ctx->count;
		return c;
	}

	if (ctx->count == (ctx->max - 1)) {
		ctx->str[ctx->count] = '\0';
	} else {
		ctx->str[ctx->count] = c;
	}
	++ctx->count;

	return c;
}

int snprintk(char *str, size_t size, const char *fmt, ...)
{
	va_list ap;
	int ret;

	va_start(ap, fmt);
	ret = vsnprintk(str, size, fmt, ap);
	va_end(ap);

	return ret;
}

int vsnprintk(char *str, size_t size, const char *fmt, va_list ap)
{
	struct str_context ctx = { str, size, 0 };

	cbvprintf(str_out, &ctx, fmt, ap);

	if (ctx.count < ctx.max) {
		str[ctx.count] = '\0';
	}

	return ctx.count;
}

#endif
