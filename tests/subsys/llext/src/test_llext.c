/*
 * Copyright (c) 2023 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/fs/fs.h>
#if defined(CONFIG_FILE_SYSTEM_LITTLEFS)
#include <zephyr/fs/littlefs.h>
#endif
#include <zephyr/llext/elf.h>
#include <zephyr/llext/llext.h>
#include <zephyr/llext/inspect.h>
#include <zephyr/llext/symbol.h>
#include <zephyr/llext/buf_loader.h>
#include <zephyr/llext/fs_loader.h>
#include <zephyr/llext/semihost_loader.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/libc-hooks.h>
#include "syscalls_ext.h"
#include "threads_kernel_objects_ext.h"


LOG_MODULE_REGISTER(test_llext);

#ifdef CONFIG_LLEXT_INC_IN_TEXT
#define LLEXT_SECT Z_GENERIC_SECTION(.text)
#else
#define LLEXT_SECT
#endif

#ifdef CONFIG_LLEXT_STORAGE_WRITABLE
#define LLEXT_CONST
#else
#define LLEXT_CONST const
#endif

#ifdef CONFIG_LLEXT_EXPORT_BUILTINS_BY_SLID
#define LLEXT_FIND_BUILTIN_SYM(symbol_name) llext_find_sym(NULL, symbol_name ## _SLID)

#ifdef CONFIG_64BIT
#define printk_SLID ((const char *)0x87B3105268827052ull)
#define z_impl_ext_syscall_fail_SLID ((const char *)0xD58BC0E7C64CD965ull)
#else
#define printk_SLID ((const char *)0x87B31052ull)
#define z_impl_ext_syscall_fail_SLID ((const char *)0xD58BC0E7ull)
#endif
#else
#define LLEXT_FIND_BUILTIN_SYM(symbol_name) llext_find_sym(NULL, # symbol_name)
#endif

struct llext_test {
	const char *name;

	LLEXT_CONST uint8_t *buf;
	size_t buf_len;

	bool kernel_only;

	/*
	 * Optional callbacks
	 */

	/* Called in kernel context before each test starts */
	void (*test_setup)(struct llext *ext, struct k_thread *llext_thread);

	/* Called in kernel context after each test completes */
	void (*test_cleanup)(struct llext *ext);
};


/* Extensions run in a user thread on this stack. 64-bit targets need
 * more room: pointers, saved registers and stack slots all double.
 */
#ifdef CONFIG_64BIT
#define LLEXT_STACK_SIZE 4096
#else
#define LLEXT_STACK_SIZE 1024
#endif

K_THREAD_STACK_DEFINE(llext_stack, LLEXT_STACK_SIZE);
struct k_thread llext_thread;


/* syscalls test */

int z_impl_ext_syscall_ok(int a)
{
	return a + 1;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_ext_syscall_ok(int a)
{
	return z_impl_ext_syscall_ok(a);
}
#include <zephyr/syscalls/ext_syscall_ok_mrsh.c>
#endif /* CONFIG_USERSPACE */


/* threads kernel objects test */

/* For these to be accessible from user space, they must be top-level globals
 * in the Zephyr image. Also, macros that add objects to special linker sections,
 * such as K_THREAD_STACK_DEFINE, do not work properly from extensions code.
 */
K_SEM_DEFINE(my_sem, 1, 1);
EXPORT_SYMBOL(my_sem);
struct k_thread my_thread;
EXPORT_SYMBOL(my_thread);
K_THREAD_STACK_DEFINE(my_thread_stack, MY_THREAD_STACK_SIZE);
EXPORT_SYMBOL(my_thread_stack);

#ifdef CONFIG_USERSPACE
/* Allow the test threads to access global objects.
 * Note: Permissions on objects used in the test by this thread are initialized
 * even in supervisor mode, so that user mode descendant threads can inherit
 * these permissions.
 */
static void threads_objects_test_setup(struct llext *ext, struct k_thread *llext_thread)
{
	k_object_access_grant(&my_sem, llext_thread);
	k_object_access_grant(&my_thread, llext_thread);
	k_object_access_grant(&my_thread_stack, llext_thread);
#if DT_HAS_CHOSEN(zephyr_console) && DT_NODE_HAS_STATUS_OKAY(DT_CHOSEN(zephyr_console)) &&         \
	!DT_NODE_HAS_COMPAT(DT_CHOSEN(zephyr_console), intel_adsp_mem_window)
	k_object_access_grant(DEVICE_DT_GET(DT_CHOSEN(zephyr_console)), llext_thread);
#endif
}
#else
/* No need to set up permissions for supervisor mode */
#define threads_objects_test_setup NULL
#endif /* CONFIG_USERSPACE */

void load_call_unload(const struct llext_test *test_case)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(test_case->buf, test_case->buf_len);
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;

	int res = llext_load(loader, test_case->name, &ext, &ldr_parm);

	zassert_ok(res, "load should succeed");

	void (*test_entry_fn)() = llext_find_sym(&ext->exp_tab, "test_entry");

	zassert_not_null(test_entry_fn, "test_entry should be an exported symbol");

#ifdef CONFIG_USERSPACE
	/*
	 * Due to the number of MPU regions on some parts with MPU (USERSPACE)
	 * enabled we need to always call into the extension from a new dedicated
	 * thread to avoid running out of MPU regions on some parts.
	 *
	 * This is part dependent behavior and certainly on MMU capable parts
	 * this should not be needed! This test however is here to be generic
	 * across as many parts as possible.
	 */
	struct k_mem_domain domain;

	k_mem_domain_init(&domain, 0, NULL);

#ifdef Z_LIBC_PARTITION_EXISTS
	k_mem_domain_add_partition(&domain, &z_libc_partition);
#endif

	res = llext_add_domain(ext, &domain);
	if (res == -ENOSPC) {
		TC_PRINT("Too many memory partitions for this particular hardware\n");
		k_mem_domain_deinit(&domain);
		llext_unload(&ext);
		ztest_test_skip();
		return;
	}
	zassert_ok(res, "adding partitions to domain should succeed");

	/* Should be runnable from newly created thread */
	k_thread_create(&llext_thread, llext_stack,
			K_THREAD_STACK_SIZEOF(llext_stack),
			(k_thread_entry_t) &llext_bootstrap,
			ext, test_entry_fn, NULL,
			1, 0, K_FOREVER);

	k_mem_domain_add_thread(&domain, &llext_thread);

	if (test_case->test_setup) {
		test_case->test_setup(ext, &llext_thread);
	}

	k_thread_start(&llext_thread);
	k_thread_join(&llext_thread, K_FOREVER);

	if (test_case->test_cleanup) {
		test_case->test_cleanup(ext);
	}

	/* Some extensions may wish to be tried from the context
	 * of a userspace thread along with the usual supervisor context
	 * tried above.
	 */
	if (!test_case->kernel_only) {
		k_thread_create(&llext_thread, llext_stack,
				K_THREAD_STACK_SIZEOF(llext_stack),
				(k_thread_entry_t) &llext_bootstrap,
				ext, test_entry_fn, NULL,
				1, K_USER, K_FOREVER);

		k_mem_domain_add_thread(&domain, &llext_thread);

		if (test_case->test_setup) {
			test_case->test_setup(ext, &llext_thread);
		}

		k_thread_start(&llext_thread);
		k_thread_join(&llext_thread, K_FOREVER);

		if (test_case->test_cleanup) {
			test_case->test_cleanup(ext);
		}
	}

	/* "domain" is on the stack: it must leave the arch domain list before
	 * this frame goes away.
	 */
	if (IS_ENABLED(CONFIG_ARCH_MEM_DOMAIN_SUPPORTS_DEINIT)) {
		zassert_ok(k_mem_domain_deinit(&domain), "domain deinit should succeed");
	}

#else /* CONFIG_USERSPACE */
	/* No userspace support: run the test only in supervisor mode, without
	 * creating a new thread.
	 */
	if (test_case->test_setup) {
		test_case->test_setup(ext, NULL);
	}

#ifdef CONFIG_LLEXT_TYPE_ELF_SHAREDLIB
	/* The ELF specification forbids shared libraries from defining init
	 * entries, so calling llext_bootstrap here would be redundant. Use
	 * this opportunity to test llext_call_fn, even though llext_bootstrap
	 * would have behaved similarly.
	 */
	zassert_ok(llext_call_fn(ext, "test_entry"),
		   "test_entry call should succeed");
#else /* !USERSPACE && !SHAREDLIB */
	llext_bootstrap(ext, test_entry_fn, NULL);
#endif

	if (test_case->test_cleanup) {
		test_case->test_cleanup(ext);
	}
#endif /* CONFIG_USERSPACE */

	llext_unload(&ext);
}

/*
 * Attempt to load, list, list symbols, call a fn, and unload each
 * extension in the test table. This exercises loading, calling into, and
 * unloading each extension which may itself exercise various APIs provided by
 * Zephyr.
 */
#define LLEXT_LOAD_UNLOAD(_name, extra_args...)			\
	ZTEST(llext, test_load_unload_##_name)			\
	{							\
		const struct llext_test test_case = {		\
			.name = STRINGIFY(_name),		\
			.buf = _name ## _ext,			\
			.buf_len = sizeof(_name ## _ext),	\
			extra_args                              \
		};						\
		load_call_unload(&test_case);			\
	}

/*
 * ELF file should be aligned to at least sizeof(elf_word) to avoid issues. A
 * larger value eases debugging, since it reduces the differences in addresses
 * between similar runs.
 */
#define ELF_ALIGN __aligned(4096)

static LLEXT_CONST uint8_t hello_world_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "hello_world.inc"
};
LLEXT_LOAD_UNLOAD(hello_world,
	.kernel_only = true
)

/* The ET_DYN image loader leaves the file buffer untouched, so it can be loaded twice. */
#if defined(CONFIG_LLEXT_TYPE_ELF_SHAREDLIB) && defined(CONFIG_ARCH_HAS_LLEXT_ET_DYN)
ZTEST(llext, test_sharedlib_load_twice)
{
	const struct llext_test test_case = {
		.name = "hello_world",
		.buf = hello_world_ext,
		.buf_len = sizeof(hello_world_ext),
		.kernel_only = true,
	};

	load_call_unload(&test_case);
	load_call_unload(&test_case);
}
#endif

ZTEST(llext, test_reject_malformed_elf)
{
	static uint8_t bad_magic[64];
	struct llext_buf_loader bad_loader = LLEXT_BUF_LOADER(bad_magic, sizeof(bad_magic));
	struct llext *ext = NULL;
	int res;

	memcpy(bad_magic, "NOPE", 4);
	res = llext_load(&bad_loader.loader, "bad-magic", &ext, NULL);
	zassert_equal(res, -ENOEXEC, "malformed ELF magic should fail, got %d", res);
	zassert_is_null(ext, "failed load must not publish an extension");

	/* Valid header for this target, but ET_EXEC (unsupported). */
	static elf_ehdr_t exec_elf;

	memcpy(&exec_elf, hello_world_ext, sizeof(exec_elf));
	exec_elf.e_type = ET_EXEC;

	struct llext_buf_loader exec_loader =
		LLEXT_BUF_LOADER((const uint8_t *)&exec_elf, sizeof(exec_elf));

	ext = NULL;
	res = llext_load(&exec_loader.loader, "et-exec", &ext, NULL);
	zassert_true(res < 0, "ET_EXEC should be rejected, got %d", res);
	zassert_is_null(ext, "rejected image must not stay loaded");

	if (IS_ENABLED(CONFIG_ARCH_HAS_LLEXT_ET_DYN)) {
		/* Only the ELF type selected by LLEXT_TYPE is accepted. */
		exec_elf.e_type = IS_ENABLED(CONFIG_LLEXT_TYPE_ELF_SHAREDLIB) ? ET_REL : ET_DYN;

		struct llext_buf_loader type_loader =
			LLEXT_BUF_LOADER((const uint8_t *)&exec_elf, sizeof(exec_elf));

		ext = NULL;
		res = llext_load(&type_loader.loader, "wrong-type", &ext, NULL);
		zassert_equal(res, -ENOEXEC, "unselected ELF type should fail, got %d", res);
		zassert_is_null(ext, "rejected image must not stay loaded");
	}
}

/* When compiled with CCAC, init_fini's sections are unfixably out of order */
#if !defined(CONFIG_LLEXT_TYPE_ELF_SHAREDLIB) && !defined(__CCAC__)
static LLEXT_CONST uint8_t init_fini_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "init_fini.inc"
};

static void init_fini_test_cleanup(struct llext *ext)
{
	/* Make sure fini_fn() was called during teardown.
	 * (see init_fini_ext.c for more details).
	 */
	const int *number = llext_find_sym(&ext->exp_tab, "number");
	const int expected = (((((1 << 4) | 2) << 4) | 3) << 4) | 4; /* 0x1234 */

	zassert_not_null(number, "number should be an exported symbol");
	zassert_equal(*number, expected, "got 0x%x instead of 0x%x during cleanup",
		      *number, expected);
}

LLEXT_LOAD_UNLOAD(init_fini,
	.test_cleanup = init_fini_test_cleanup
)
#endif

static LLEXT_CONST uint8_t logging_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "logging.inc"
};
LLEXT_LOAD_UNLOAD(logging)

static LLEXT_CONST uint8_t relative_jump_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "relative_jump.inc"
};
LLEXT_LOAD_UNLOAD(relative_jump)

static LLEXT_CONST uint8_t object_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "object.inc"
};
LLEXT_LOAD_UNLOAD(object)

static LLEXT_CONST uint8_t syscalls_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "syscalls.inc"
};
LLEXT_LOAD_UNLOAD(syscalls)

static LLEXT_CONST uint8_t threads_kernel_objects_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "threads_kernel_objects.inc"
};
LLEXT_LOAD_UNLOAD(threads_kernel_objects,
	.test_setup = threads_objects_test_setup,
)

static LLEXT_CONST uint8_t align_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "align.inc"
};
LLEXT_LOAD_UNLOAD(align)

#if defined(CONFIG_ARM64) && defined(CONFIG_THREAD_LOCAL_STORAGE) && \
	!defined(CONFIG_LLEXT_TYPE_ELF_SHAREDLIB)
/*
 * TLS local-exec relocation test (arm64). The extension (tls_ext.c) reads and
 * writes the thread-local errno through R_AARCH64_TLSLE_ADD_TPREL_* relocations.
 * An extension shares the loading thread's TLS block, so the errno it touches is
 * the one set here: setup seeds a sentinel, the extension increments it, and
 * cleanup checks the result. This exercises both the section handling (.tbss is
 * not mapped as a region) and the arch relocation arithmetic resolving to the
 * correct, shared thread-pointer-relative address.
 */
#define TLS_ERRNO_SENTINEL 0x1234

static void tls_test_setup(struct llext *ext, struct k_thread *llext_thread)
{
	ARG_UNUSED(ext);
	ARG_UNUSED(llext_thread);
	errno = TLS_ERRNO_SENTINEL;
}

static void tls_test_cleanup(struct llext *ext)
{
	ARG_UNUSED(ext);
	zassert_equal(errno, TLS_ERRNO_SENTINEL + 1,
		      "extension did not read-modify-write the loader's TLS errno "
		      "(got %d, want %d)", errno, TLS_ERRNO_SENTINEL + 1);
}

static LLEXT_CONST uint8_t tls_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "tls.inc"
};
LLEXT_LOAD_UNLOAD(tls,
	.kernel_only = true,
	.test_setup = tls_test_setup,
	.test_cleanup = tls_test_cleanup,
)

/*
 * The same extension after tprel_oob.py moved the addend of its
 * R_AARCH64_TLSLE_ADD_TPREL_HI12 relocation by 2**24, which puts TPREL(S+A)
 * outside the range AAELF64 defines for that relocation.
 */
static LLEXT_CONST uint8_t tls_oob_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "tls_oob.inc"
};

ZTEST(llext, test_tprel_out_of_range)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(tls_oob_ext, sizeof(tls_oob_ext));
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	int res;

	res = llext_load(loader, "tls_oob", &ext, &ldr_parm);
	zassert_equal(res, -ENOEXEC, "load should fail with -ENOEXEC, got %d", res);
	zassert_is_null(ext, "ext should be NULL after a failed load");
}

/*
 * Same extension, but tprel_oob.py rewrote the symbol value so the unsigned
 * sum wraps back below 2**24 and the addend alone still looks valid. The offset
 * is out of range regardless of what the arithmetic wraps to.
 */
static LLEXT_CONST uint8_t tls_wrap_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "tls_wrap.inc"
};

ZTEST(llext, test_tprel_wrapped_symbol)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(tls_wrap_ext, sizeof(tls_wrap_ext));
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	int res;

	res = llext_load(loader, "tls_wrap", &ext, &ldr_parm);
	zassert_equal(res, -ENOEXEC, "load should fail with -ENOEXEC, got %d", res);
	zassert_is_null(ext, "ext should be NULL after a failed load");
}

/*
 * And one where tprel_oob.py kept both operands inside the range they are
 * bounded to and put only their sum at 2**24, so nothing but the check on the
 * computed offset can reject it.
 */
static LLEXT_CONST uint8_t tls_sum_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "tls_sum.inc"
};

ZTEST(llext, test_tprel_sum_out_of_range)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(tls_sum_ext, sizeof(tls_sum_ext));
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	int res;

	res = llext_load(loader, "tls_sum", &ext, &ldr_parm);
	zassert_equal(res, -ENOEXEC, "load should fail with -ENOEXEC, got %d", res);
	zassert_is_null(ext, "ext should be NULL after a failed load");
}

/*
 * And one where the addend is negative but still inside the range, which is the
 * only way to reach the signed side of the same check: TPREL(S+A) is -1.
 */
static LLEXT_CONST uint8_t tls_neg_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "tls_neg.inc"
};

ZTEST(llext, test_tprel_negative_offset)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(tls_neg_ext, sizeof(tls_neg_ext));
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	int res;

	res = llext_load(loader, "tls_neg", &ext, &ldr_parm);
	zassert_equal(res, -ENOEXEC, "load should fail with -ENOEXEC, got %d", res);
	zassert_is_null(ext, "ext should be NULL after a failed load");
}
#endif

static LLEXT_CONST uint8_t inspect_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "inspect.inc"
};

#if defined(CONFIG_LLEXT_RODATA_NO_RELOC) && !defined(CONFIG_XTENSA)
static LLEXT_CONST uint8_t rodata_no_reloc_ext[] ELF_ALIGN = {
	#include "rodata_no_reloc.inc"
};
const void *rodata_no_reloc_ext_ptr = rodata_no_reloc_ext;
EXPORT_SYMBOL(rodata_no_reloc_ext_ptr);
const size_t rodata_no_reloc_ext_size = sizeof(rodata_no_reloc_ext);
EXPORT_SYMBOL(rodata_no_reloc_ext_size);
LLEXT_LOAD_UNLOAD(rodata_no_reloc)
#endif

void do_inspect_checks(struct llext_loader *ldr, struct llext *ext, enum llext_mem reg_idx,
		       const char *sect_name, const char *sym_name)
{
	const elf_shdr_t *sect_hdr = NULL, *reg_hdr = NULL;
	enum llext_mem sect_region = LLEXT_MEM_COUNT;
	uintptr_t reg_addr = 0, sym_addr = 0;
	size_t reg_size = 0, sect_offset = 0;
	int sect_shndx, res;

	res = llext_get_region_info(ldr, ext, reg_idx,
				    &reg_hdr, (const void **)&reg_addr, &reg_size);
	zassert_ok(res, "get_region_info() should succeed");
	sect_shndx = llext_section_shndx(ldr, ext, sect_name);
	zassert_true(sect_shndx > 0, "section %s should be found", sect_name);
	res = llext_get_section_info(ldr, ext, sect_shndx,
				     &sect_hdr, &sect_region, &sect_offset);
	zassert_ok(res, "get_section_info() should succeed");
	sym_addr = (uintptr_t)llext_find_sym(&ext->exp_tab, sym_name);
	zassert_true(sym_addr, "symbol %s must be exported", sym_name);

	zassert_equal(reg_idx, sect_region, "region mismatch (expected %d, got %d)",
		      reg_idx, sect_region);
	zassert_true(sect_hdr->sh_offset >= reg_hdr->sh_offset &&
		     (sect_hdr->sh_offset + sect_hdr->sh_size <=
		      reg_hdr->sh_offset + reg_hdr->sh_size),
		     "section %s overflows its region %d", sect_name, reg_idx);
	zassert_true(sect_offset < reg_size, "section offset outside region");
	zassert_true(sym_addr >= reg_addr && sym_addr < reg_addr + reg_size,
		     "symbol %s mapped outside region %d", sym_name, reg_idx);
	zassert_true(sym_addr >= reg_addr + sect_offset &&
		     sym_addr < reg_addr + sect_offset + sect_hdr->sh_size,
		     "symbol %s mapped outside section %s", sym_name, sect_name);
}

ZTEST(llext, test_inspect)
{
	int res;

	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(inspect_ext, sizeof(inspect_ext));
	struct llext_loader *ldr = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	size_t max_alloc_bytes;

	ldr_parm.keep_section_info = true;
	res = llext_load(ldr, "inspect", &ext, &ldr_parm);
	zassert_ok(res, "load should succeed");

	/* MWDT puts variables that are supposed to go into .bss into .data */
#ifdef __CCAC__
	do_inspect_checks(ldr, ext, LLEXT_MEM_DATA, ".data", "number_in_bss");
#else
	do_inspect_checks(ldr, ext, LLEXT_MEM_BSS, ".bss", "number_in_bss");
#endif

	/* When the -Hccm flag is passed to MWDT, it puts read-only data into
	 * a special data-type section called .rodata_in_data
	 */
	res = llext_section_shndx(ldr, ext, ".rodata_in_data");
	if (res > 0) {
		do_inspect_checks(ldr, ext, LLEXT_MEM_DATA, ".rodata_in_data", "number_in_rodata");
		do_inspect_checks(ldr, ext, LLEXT_MEM_DATA, ".my_rodata", "number_in_my_rodata");
	} else {
		do_inspect_checks(ldr, ext, LLEXT_MEM_RODATA, ".rodata", "number_in_rodata");
		do_inspect_checks(ldr, ext, LLEXT_MEM_RODATA, ".my_rodata", "number_in_my_rodata");
	}

	do_inspect_checks(ldr, ext, LLEXT_MEM_DATA, ".data", "number_in_data");
	do_inspect_checks(ldr, ext, LLEXT_MEM_TEXT, ".text", "function_in_text");

	max_alloc_bytes = ext->alloc_size;
	llext_free_inspection_data(ldr, ext);
	zassert_true(ext->alloc_size < max_alloc_bytes, "inspection data should be freed");

	llext_unload(&ext);
}

#ifndef CONFIG_LLEXT_TYPE_ELF_OBJECT
static LLEXT_CONST uint8_t multi_file_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "multi_file.inc"
};
LLEXT_LOAD_UNLOAD(multi_file)

#if !defined(CONFIG_LLEXT_TYPE_ELF_SHAREDLIB) && defined(CONFIG_RISCV) && \
	defined(CONFIG_RISCV_ISA_EXT_C)
static LLEXT_CONST uint8_t riscv_edge_case_cb_type_ext[] ELF_ALIGN = {
	#include "riscv_edge_case_cb_type.inc"
};
LLEXT_LOAD_UNLOAD(riscv_edge_case_cb_type)
#endif /* CONFIG_RISCV && CONFIG_RISCV_ISA_EXT_C */

#if !defined(CONFIG_LLEXT_TYPE_ELF_SHAREDLIB) && defined(CONFIG_RISCV)
static LLEXT_CONST uint8_t riscv_edge_case_non_paired_hi20_lo12_ext[] ELF_ALIGN = {
	#include "riscv_edge_case_non_paired_hi20_lo12.inc"
};
LLEXT_LOAD_UNLOAD(riscv_edge_case_non_paired_hi20_lo12)
#endif /* CONFIG_RISCV */

#endif /* !CONFIG_LLEXT_TYPE_ELF_OBJECT */

#ifdef CONFIG_LLEXT_VENEERS
static LLEXT_CONST uint8_t veneer_ext[] ELF_ALIGN = {
	#include "veneer.inc"
};
LLEXT_LOAD_UNLOAD(veneer)
#endif /* CONFIG_LLEXT_VENEERS */

#ifndef CONFIG_USERSPACE
static LLEXT_CONST uint8_t export_dependent_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "export_dependent.inc"
};

static LLEXT_CONST uint8_t export_dependency_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "export_dependency.inc"
};

ZTEST(llext, test_inter_ext)
{
	const void *dependency_buf = export_dependency_ext;
	const void *dependent_buf = export_dependent_ext;
	struct llext_buf_loader buf_loader_dependency =
		LLEXT_BUF_LOADER(dependency_buf, sizeof(export_dependency_ext));
	struct llext_buf_loader buf_loader_dependent =
		LLEXT_BUF_LOADER(dependent_buf, sizeof(export_dependent_ext));
	struct llext_loader *loader_dependency = &buf_loader_dependency.loader;
	struct llext_loader *loader_dependent = &buf_loader_dependent.loader;
	const struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext_dependency = NULL, *ext_dependent = NULL;
	int ret = llext_load(loader_dependency, "inter_ext_dep", &ext_dependency, &ldr_parm);

	zassert_ok(ret, "dependency load should succeed");

	ret = llext_load(loader_dependent, "export_dependent", &ext_dependent, &ldr_parm);

	zassert_ok(ret, "dependent load should succeed");

	int (*test_entry_fn)() = llext_find_sym(&ext_dependent->exp_tab, "test_entry");

	zassert_not_null(test_entry_fn, "test_entry should be an exported symbol");

	/* The dependent holds a reference that keeps the dependency loaded */
	zassert_equal(llext_unload(&ext_dependency), 1, "dependent should hold a reference");
	test_entry_fn();

	zassert_equal(llext_unload(&ext_dependent), 0, "dependent should be unloaded");
	zassert_is_null(llext_by_name("inter_ext_dep"), "dependency should be unloaded");
}

#define DEP_PROVIDER_COUNT 9
BUILD_ASSERT(DEP_PROVIDER_COUNT > LLEXT_MAX_DEPENDENCIES);

static LLEXT_CONST uint8_t dep_provider_0_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_0.inc"
};
static LLEXT_CONST uint8_t dep_provider_1_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_1.inc"
};
static LLEXT_CONST uint8_t dep_provider_2_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_2.inc"
};
static LLEXT_CONST uint8_t dep_provider_3_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_3.inc"
};
static LLEXT_CONST uint8_t dep_provider_4_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_4.inc"
};
static LLEXT_CONST uint8_t dep_provider_5_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_5.inc"
};
static LLEXT_CONST uint8_t dep_provider_6_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_6.inc"
};
static LLEXT_CONST uint8_t dep_provider_7_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_7.inc"
};
static LLEXT_CONST uint8_t dep_provider_8_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_provider_8.inc"
};
static LLEXT_CONST uint8_t dep_consumer_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "dep_consumer.inc"
};

/*
 * A consumer that needs more providers than LLEXT_MAX_DEPENDENCIES must fail
 * to load, and must leave no reference on the providers it did resolve.
 */
ZTEST(llext, test_dependency_limit)
{
	static const struct {
		const uint8_t *buf;
		size_t len;
	} provider_bufs[DEP_PROVIDER_COUNT] = {
		{dep_provider_0_ext, sizeof(dep_provider_0_ext)},
		{dep_provider_1_ext, sizeof(dep_provider_1_ext)},
		{dep_provider_2_ext, sizeof(dep_provider_2_ext)},
		{dep_provider_3_ext, sizeof(dep_provider_3_ext)},
		{dep_provider_4_ext, sizeof(dep_provider_4_ext)},
		{dep_provider_5_ext, sizeof(dep_provider_5_ext)},
		{dep_provider_6_ext, sizeof(dep_provider_6_ext)},
		{dep_provider_7_ext, sizeof(dep_provider_7_ext)},
		{dep_provider_8_ext, sizeof(dep_provider_8_ext)},
	};
	const struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *providers[DEP_PROVIDER_COUNT] = {NULL};
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(dep_consumer_ext, sizeof(dep_consumer_ext));
	struct llext *consumer = NULL;
	char name[16];
	size_t loaded;
	int ret;

	for (loaded = 0; loaded < DEP_PROVIDER_COUNT; loaded++) {
		struct llext_buf_loader pldr =
			LLEXT_BUF_LOADER(provider_bufs[loaded].buf, provider_bufs[loaded].len);

		snprintk(name, sizeof(name), "dep_provider_%zu", loaded);
		ret = llext_load(&pldr.loader, name, &providers[loaded], &ldr_parm);
		if (ret != 0) {
			break;
		}
	}

	if (loaded == DEP_PROVIDER_COUNT) {
		ret = llext_load(&buf_loader.loader, "dep_consumer", &consumer, &ldr_parm);
	}

	for (size_t i = 0; i < loaded; i++) {
		unsigned int use_count = providers[i]->use_count;

		while (llext_unload(&providers[i]) > 0) {
		}
		zassert_equal(use_count, 1, "provider %zu use count %u", i, use_count);
	}

	/* Page-granular regions may not fit nine providers in the heap */
	zassert_true(loaded == DEP_PROVIDER_COUNT || ret == -ENOMEM,
		     "provider load failed: %d", ret);
	zassume_equal(loaded, DEP_PROVIDER_COUNT, "out of llext heap");
	zassert_equal(ret, -ENOSPC, "consumer load should fail with -ENOSPC, got %d", ret);
	zassert_is_null(consumer);
	zassert_is_null(llext_by_name("dep_consumer"));
}
#endif

#if defined(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE) && defined(CONFIG_XTENSA) &&                        \
	!defined(CONFIG_ARCH_HAS_WORD_GRANULAR_ACCESS_INSTR_MEM) &&                                \
	defined(CONFIG_LLEXT_STORAGE_WRITABLE)
static LLEXT_CONST uint8_t pre_located_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "pre_located.inc"
};

ZTEST(llext, test_pre_located)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(pre_located_ext, sizeof(pre_located_ext));
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	const void *test_entry_fn;
	int res;

	/* load the extension trying to respect the addresses in the ELF */
	ldr_parm.pre_located = true;
	res = llext_load(loader, "pre_located", &ext, &ldr_parm);
	zassert_ok(res, "load should succeed");

	/* check the function address is the expected one */
	test_entry_fn = llext_find_sym(&ext->exp_tab, "test_entry");
	zassert_equal(test_entry_fn, (void *)0xbada110c, "test_entry should be at 0xbada110c");

	llext_unload(&ext);
}
#endif

#if defined(CONFIG_LLEXT_TYPE_ELF_RELOCATABLE) && defined(CONFIG_XTENSA)
static LLEXT_CONST uint8_t reloc_offset_oob_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "reloc_offset_oob.inc"
};

ZTEST(llext, test_reloc_offset_oob)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(reloc_offset_oob_ext, sizeof(reloc_offset_oob_ext));
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	int res;

	res = llext_load(loader, "reloc_offset_oob", &ext, &ldr_parm);
	zassert_equal(res, -ENOEXEC, "load should fail with -ENOEXEC, got %d", res);
	zassert_is_null(ext, "ext should be NULL after a failed load");
}
#endif

#define LOAD_COUNT (1024)

static LLEXT_CONST uint8_t failed_load_ext[] LLEXT_SECT ELF_ALIGN = {
#include "hello_world.inc"
};

ZTEST(llext, test_failed_load_does_not_leak_memory)
{
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	int res;

	for (int i = 0; i < LOAD_COUNT; i++) {
		struct llext_buf_loader buf_loader =
			LLEXT_BUF_LOADER(failed_load_ext, sizeof(failed_load_ext) / 2);

		res = llext_load(&buf_loader.loader, "truncated", &ext, &ldr_parm);
		zassert_true(res < 0, "truncated load %d should fail", i);
		zassert_not_equal(res, -ENOMEM, "truncated load %d ran out of memory", i);
		zassert_is_null(ext, "ext should be NULL after a failed load");
	}

	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(failed_load_ext, sizeof(failed_load_ext));

	res = llext_load(&buf_loader.loader, "hello_world", &ext, &ldr_parm);
	zassert_ok(res, "load after the failed loads should succeed, got %d", res);
	llext_unload(&ext);
}

#if defined(CONFIG_LLEXT_STORAGE_WRITABLE)
static LLEXT_CONST uint8_t find_section_ext[] LLEXT_SECT ELF_ALIGN = {
	#include "find_section.inc"
};

ZTEST(llext, test_find_section)
{
	/* This test exploits the fact that in the STORAGE_WRITABLE cases, the
	 * symbol addresses calculated by llext are inside the .data region,
	 * whether it is used in place in the ELF buffer or copied, so the two
	 * methods can be easily compared.
	 */

	int res;
	ssize_t section_ofs;

	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(find_section_ext, sizeof(find_section_ext));
	struct llext_loader *loader = &buf_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;
	elf_shdr_t shdr;

	res = llext_load(loader, "find_section", &ext, &ldr_parm);
	zassert_ok(res, "load should succeed");

	section_ofs = llext_find_section(loader, ".data");
	zassert_true(section_ofs > 0, "find_section returned %zd", section_ofs);

	res = llext_get_section_header(loader, ext, ".data", &shdr);
	zassert_ok(res, "get_section_header() should succeed");
	zassert_equal(shdr.sh_offset, section_ofs,
		     "different section offset %llu from get_section_header",
		     (uint64_t)shdr.sh_offset);

	uintptr_t symbol_ptr = (uintptr_t)llext_find_sym(&ext->exp_tab, "number");
	uintptr_t section_ptr = (uintptr_t)ext->mem[LLEXT_MEM_DATA] + section_ofs -
				loader->sects[LLEXT_MEM_DATA].sh_offset;

	/*
	 * FIXME on RISC-V, at least for GCC, the symbols aren't always at the beginning
	 * of the section when CONFIG_LLEXT_TYPE_ELF_OBJECT is used, breaking this assertion.
	 * Currently, CONFIG_LLEXT_TYPE_ELF_OBJECT is not supported on RISC-V.
	 */

	zassert_equal(symbol_ptr, section_ptr,
		      "symbol at %p != .data section at %p (%zd bytes in the ELF)",
		      (void *)symbol_ptr, (void *)section_ptr, section_ofs);

	llext_unload(&ext);
}

#ifndef CONFIG_ARCH_HAS_WORD_GRANULAR_ACCESS_INSTR_MEM
/* For Harvard architectures, the detached section must be placed in instruction memory. */
#ifdef CONFIG_HARVARD
static LLEXT_CONST uint8_t test_detached_ext[] Z_GENERIC_SECTION(.text) ELF_ALIGN = {
#else
static LLEXT_CONST uint8_t test_detached_ext[] LLEXT_SECT ELF_ALIGN = {
#endif
	#include "detached_fn.inc"
};

static struct llext_loader *detached_loader;
static struct llext *detached_llext;
static elf_shdr_t detached_shdr;

static bool test_section_detached(const elf_shdr_t *shdr)
{
	if (!detached_shdr.sh_addr) {
		int res = llext_get_section_header(detached_loader, detached_llext,
						   ".detach", &detached_shdr);

		zassert_ok(res, "get_section_header should succeed");
	}

	return shdr->sh_name == detached_shdr.sh_name;
}

ZTEST(llext, test_detached)
{
	struct llext_buf_loader buf_loader =
		LLEXT_BUF_LOADER(test_detached_ext, sizeof(test_detached_ext));
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	enum llext_mem sect_region = LLEXT_MEM_COUNT;
	size_t sect_offset = 0;
	int sect_shndx;
	int res;

	ldr_parm.section_detached = test_section_detached;
	ldr_parm.keep_section_info = true;
	detached_loader = &buf_loader.loader;

	res = llext_load(detached_loader, "test_detached", &detached_llext, &ldr_parm);
	zassert_ok(res, "load should succeed");

	/*
	 * Verify that the detached section is outside of the .text region.
	 * This only works with the shared ELF type, because with other types
	 * section addresses aren't "real," e.g. they can be 0.
	 */
	elf_shdr_t *text_region = detached_loader->sects + LLEXT_MEM_TEXT;

	zassert_true(text_region->sh_offset >= detached_shdr.sh_offset + detached_shdr.sh_size ||
		     detached_shdr.sh_offset >= text_region->sh_offset + text_region->sh_size);

	void (*test_entry_fn)() = llext_find_sym(&detached_llext->exp_tab, "test_entry");

	zassert_not_null(test_entry_fn, "test_entry should be an exported symbol");
	test_entry_fn();

	test_entry_fn = llext_find_sym(&detached_llext->exp_tab, "detached_entry");

	zassert_not_null(test_entry_fn, "detached_entry should be an exported symbol");
	zassert_between_inclusive((uintptr_t)test_entry_fn,
				  (uintptr_t)test_detached_ext + detached_shdr.sh_offset,
				  (uintptr_t)test_detached_ext + detached_shdr.sh_offset +
					  detached_shdr.sh_size - 1,
				  "detached_entry is not in the ELF buffer");
	test_entry_fn();

	sect_shndx = llext_section_shndx(detached_loader, detached_llext, ".detach");
	zassert_true(sect_shndx > 0, "section .detach should be found");
	res = llext_get_section_info(detached_loader, detached_llext, sect_shndx,
				     NULL, &sect_region, &sect_offset);
	zassert_ok(res, "get_section_info() should succeed");
	zassert_equal(sect_region, LLEXT_MEM_TEXT, "detached section should report .text");
	zassert_equal(sect_offset, (size_t)-1, "detached section should have no region offset");

	llext_free_inspection_data(detached_loader, detached_llext);
	llext_unload(&detached_llext);
}
#endif /* !CONFIG_ARCH_HAS_WORD_GRANULAR_ACCESS_INSTR_MEM */
#endif /* CONFIG_LLEXT_STORAGE_WRITABLE */

#if defined(CONFIG_FILE_SYSTEM)
#define LLEXT_FILE "hello_world.llext"

FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(storage);
static struct fs_mount_t mp = {
	.type = FS_LITTLEFS,
	.fs_data = &storage,
	.storage_dev = (void *)PARTITION_ID(storage_partition),
	.mnt_point = "/lfs",
};

ZTEST(llext, test_fs_loader)
{
	int res;
	char path[UINT8_MAX];
	struct fs_file_t fd;

	/* File system should be mounted before the testcase. If not mount it now. */
	if (!(mp.flags & FS_MOUNT_FLAG_AUTOMOUNT)) {
		zassert_ok(fs_mount(&mp), "Filesystem should be mounted");
	}

	snprintf(path, sizeof(path), "%s/%s", mp.mnt_point, LLEXT_FILE);
	fs_file_t_init(&fd);

	zassert_ok(fs_open(&fd, path, FS_O_CREATE | FS_O_TRUNC | FS_O_WRITE),
		   "Failed opening file");

	zassert_equal(fs_write(&fd, hello_world_ext, ARRAY_SIZE(hello_world_ext)),
		      ARRAY_SIZE(hello_world_ext),
		      "Full content of the buffer holding ext should be written");

	zassert_ok(fs_close(&fd), "Failed closing file");

	struct llext_fs_loader fs_loader = LLEXT_FS_LOADER(path);
	struct llext_loader *loader = &fs_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;

	res = llext_load(loader, "hello_world", &ext, &ldr_parm);
	zassert_ok(res, "load should succeed");

	void (*test_entry_fn)() = llext_find_sym(&ext->exp_tab, "test_entry");

	zassert_not_null(test_entry_fn, "test_entry should be an exported symbol");

	llext_unload(&ext);
	fs_unmount(&mp);
}
#endif

#if defined(CONFIG_LLEXT_SEMIHOST_LOADER)
ZTEST(llext, test_semihost_loader)
{
	int res;
	struct llext_semihost_loader sh_loader = LLEXT_SEMIHOST_LOADER("llext/hello_world.llext");
	struct llext_loader *loader = &sh_loader.loader;
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext = NULL;

	res = llext_load(loader, "hello_world", &ext, &ldr_parm);
	zassert_ok(res, "load should succeed");

	void (*test_entry_fn)() = llext_find_sym(&ext->exp_tab, "test_entry");

	zassert_not_null(test_entry_fn, "test_entry should be an exported symbol");

	llext_bootstrap(ext, test_entry_fn, NULL);

	llext_unload(&ext);
}
#endif /* defined(CONFIG_LLEXT_SEMIHOST_LOADER) */

/*
 * Ensure that EXPORT_SYMBOL does indeed provide a symbol and a valid address
 * to it.
 */
ZTEST(llext, test_printk_exported)
{
	const void * const printk_fn = LLEXT_FIND_BUILTIN_SYM(printk);

	zassert_equal(printk_fn, printk, "printk should be an exported symbol");
}

/*
 * The syscalls test above verifies that custom syscalls defined by extensions
 * are properly exported. Since `ext_syscalls.h` declares ext_syscall_fail, we
 * know it is picked up by the syscall build machinery, but the implementation
 * for it is missing. Make sure the exported symbol for it is NULL.
 */
ZTEST(llext, test_ext_syscall_fail)
{
	const void * const esf_fn = LLEXT_FIND_BUILTIN_SYM(z_impl_ext_syscall_fail);

	zassert_is_null(esf_fn, "est_fn should be NULL");
}

#ifdef CONFIG_LLEXT_HEAP_DYNAMIC
#ifdef CONFIG_HARVARD
#define TEST_LLEXT_INSTR_HEAP_DYNAMIC_SIZE KB(16)
static uint8_t llext_instr_heap_data[TEST_LLEXT_INSTR_HEAP_DYNAMIC_SIZE] Z_GENERIC_SECTION(.rodata);
#define TEST_LLEXT_DATA_HEAP_DYNAMIC_SIZE KB(48)
static uint8_t llext_data_heap_data[TEST_LLEXT_DATA_HEAP_DYNAMIC_SIZE];
#else
#define TEST_LLEXT_HEAP_DYNAMIC_SIZE KB(64)
static uint8_t llext_heap_data[TEST_LLEXT_HEAP_DYNAMIC_SIZE];
#endif
#endif

static void *ztest_suite_setup(void)
{
#ifdef CONFIG_LLEXT_HEAP_DYNAMIC
#ifdef CONFIG_HARVARD
	zassert_ok(llext_heap_init_harvard(llext_instr_heap_data, sizeof(llext_instr_heap_data),
					   llext_data_heap_data, sizeof(llext_data_heap_data)));
	LOG_INF("Allocated LLEXT dynamic instruction heap of size %uKB\n",
		(unsigned int)(sizeof(llext_instr_heap_data) / KB(1)));
	LOG_INF("Allocated LLEXT dynamic data heap of size %uKB\n",
		(unsigned int)(sizeof(llext_data_heap_data) / KB(1)));
#else
	/* Test runtime allocation of the LLEXT loader heap */
	zassert_ok(llext_heap_init(llext_heap_data, sizeof(llext_heap_data)));
	LOG_INF("Allocated LLEXT dynamic heap of size %uKB\n",
			(unsigned int)(sizeof(llext_heap_data)/KB(1)));
#endif
#endif
	return NULL;
}

static void ztest_suite_teardown(void *data)
{
	ARG_UNUSED(data);

#ifdef CONFIG_LLEXT_HEAP_DYNAMIC
	zassert_ok(llext_heap_uninit());
#endif
}

ZTEST_SUITE(llext, NULL, ztest_suite_setup, NULL, NULL, ztest_suite_teardown);
