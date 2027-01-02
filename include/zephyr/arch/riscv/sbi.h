/*
 * Copyright (c) 2026 Alexios Lyrakis <alexios.lyrakis@gmail.com>
 * Copyright (c) 2026 BeagleBoard.org Foundation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief RISC-V Supervisor Binary Interface (SBI) definitions.
 *
 * Defines SBI extension IDs, function IDs, and error codes used by
 * S-mode code to request services via the @c ecall instruction. The SBI
 * provider can be firmware, a hypervisor, or Zephyr's minimal runtime.
 *
 * References: RISC-V SBI Specification v2.0
 * (https://github.com/riscv-non-isa/riscv-sbi-doc)
 */

#ifndef ZEPHYR_INCLUDE_ARCH_RISCV_SBI_H_
#define ZEPHYR_INCLUDE_ARCH_RISCV_SBI_H_

#ifndef _ASMLANGUAGE
#include <errno.h>
#include <stdint.h>
#include <zephyr/sys/util_macro.h>
#endif /* _ASMLANGUAGE */

/* Legacy SBI extension IDs (EIDs) */
#define SBI_EXT_0_1_CONSOLE_PUTCHAR 0x01 /**< Console putchar */

/* SBI extension IDs (EIDs) */
#define SBI_EXT_BASE 0x10       /**< Base */
#define SBI_EXT_TIME 0x54494D45 /**< Timer */
#define SBI_EXT_IPI  0x735049   /**< Inter-processor interrupt */
#define SBI_EXT_HSM  0x48534D   /**< Hart state management */
#define SBI_EXT_SRST 0x53525354 /**< System reset */
#define SBI_EXT_DBCN 0x4442434E /**< Debug console */

/* Function IDs for the Base extension */
#define SBI_EXT_BASE_GET_SPEC_VERSION 0
#define SBI_EXT_BASE_GET_IMP_ID       1
#define SBI_EXT_BASE_GET_IMP_VERSION  2
#define SBI_EXT_BASE_PROBE_EXT        3
#define SBI_EXT_BASE_GET_MVENDORID    4
#define SBI_EXT_BASE_GET_MARCHID      5
#define SBI_EXT_BASE_GET_MIMPID       6

/* Function IDs for the Timer extension */
#define SBI_EXT_TIME_SET_TIMER 0 /**< Set the next timer deadline */

/* Function IDs for the IPI extension */
#define SBI_EXT_IPI_SEND_IPI 0 /**< Send an IPI to a set of harts */

/* Function IDs for the Hart State Management extension */
#define SBI_EXT_HSM_HART_START 0 /**< Start a stopped hart */
#define SBI_EXT_HSM_HART_STOP  1 /**< Stop the calling hart */

/*
 * The boot hart receives an 8-byte aligned DTB address in a1.
 * Pass an unaligned value as the hart_start opaque argument to
 * distinguish secondary harts from the boot hart.
 */
#define Z_RISCV_SBI_HSM_OPAQUE_SECONDARY 1

/* Function IDs for the System Reset extension */
#define SBI_EXT_SRST_RESET 0 /**< Reset or power off the system */

/* Function IDs for the Debug Console extension */
#define SBI_EXT_DBCN_CONSOLE_WRITE_BYTE 2 /**< Write one byte */

/** @brief SBI_EXT_SRST reset type: clean shutdown (power off) */
#define SBI_SRST_RESET_TYPE_SHUTDOWN    0
/** @brief SBI_EXT_SRST reset type: cold reboot */
#define SBI_SRST_RESET_TYPE_COLD_REBOOT 1
/** @brief SBI_EXT_SRST reset type: warm reboot */
#define SBI_SRST_RESET_TYPE_WARM_REBOOT 2

/** @brief SBI_EXT_SRST reset reason: no specific reason */
#define SBI_SRST_RESET_REASON_NONE 0

/** @brief SBI return code: call completed successfully */
#define SBI_SUCCESS               0
/** @brief SBI return code: the call failed for an unspecified reason */
#define SBI_ERR_FAILED            -1
/** @brief SBI return code: requested extension/function is not available */
#define SBI_ERR_NOT_SUPPORTED     -2
/** @brief SBI return code: one or more arguments were invalid */
#define SBI_ERR_INVALID_PARAM     -3
/** @brief SBI return code: the caller is not permitted to perform the operation */
#define SBI_ERR_DENIED            -4
/** @brief SBI return code: an address argument was invalid or inaccessible */
#define SBI_ERR_INVALID_ADDRESS   -5
/** @brief SBI return code: the resource is already available */
#define SBI_ERR_ALREADY_AVAILABLE -6
/** @brief SBI return code: the target has already been started */
#define SBI_ERR_ALREADY_STARTED   -7
/** @brief SBI return code: the target has already been stopped */
#define SBI_ERR_ALREADY_STOPPED   -8
/** @brief SBI return code: no shared memory region has been set up */
#define SBI_ERR_NO_SHMEM          -9
/** @brief SBI return code: the operation is not valid in the current state */
#define SBI_ERR_INVALID_STATE     -10
/** @brief SBI return code: the supplied range is malformed or out of bounds */
#define SBI_ERR_BAD_RANGE         -11
/** @brief SBI return code: the operation did not complete in time */
#define SBI_ERR_TIMEOUT           -12
/** @brief SBI return code: an I/O error occurred during the operation */
#define SBI_ERR_IO                -13
/** @brief SBI return code: denied because the resource is locked */
#define SBI_ERR_DENIED_LOCKED     -14

#ifndef _ASMLANGUAGE
/**
 * @brief Translate an SBI return code into a negative errno value.
 *
 * @param err Value taken from the @c error field of an SBI call's return
 *            struct (i.e. register a0).
 * @return 0 on SBI_SUCCESS, otherwise a negative errno. Unknown codes are
 *         reported as -EOPNOTSUPP, since an unrecognised code most likely
 *         comes from an SBI version newer than this header.
 */
static inline int sbi_err_to_errno(unsigned long err)
{
	switch ((long)err) {
	case SBI_SUCCESS:
		return 0;
	case SBI_ERR_FAILED:
		return -EIO;
	case SBI_ERR_INVALID_PARAM:
	case SBI_ERR_INVALID_STATE:
		return -EINVAL;
	case SBI_ERR_DENIED:
	case SBI_ERR_DENIED_LOCKED:
		return -EPERM;
	case SBI_ERR_INVALID_ADDRESS:
		return -EFAULT;
	case SBI_ERR_ALREADY_AVAILABLE:
	case SBI_ERR_ALREADY_STARTED:
	case SBI_ERR_ALREADY_STOPPED:
		return -EALREADY;
	case SBI_ERR_NO_SHMEM:
		return -ENOMEM;
	case SBI_ERR_BAD_RANGE:
		return -ERANGE;
	case SBI_ERR_TIMEOUT:
		return -ETIMEDOUT;
	case SBI_ERR_IO:
		return -EIO;
	case SBI_ERR_NOT_SUPPORTED:
	default:
		return -ENOTSUP;
	}
}

struct sbiret {
	long error;
	union {
		long value;
		unsigned long uvalue;
	};
};

static inline struct sbiret sbi_ecall(unsigned long arg0, unsigned long arg1, unsigned long arg2,
				      unsigned long arg3, unsigned long arg4, unsigned long arg5,
				      unsigned long fid, unsigned long ext)
{
	struct sbiret ret;

	register unsigned long a0 __asm__("a0") = (arg0);
	register unsigned long a1 __asm__("a1") = (arg1);
	register unsigned long a2 __asm__("a2") = (arg2);
	register unsigned long a3 __asm__("a3") = (arg3);
	register unsigned long a4 __asm__("a4") = (arg4);
	register unsigned long a5 __asm__("a5") = (arg5);
	register unsigned long a6 __asm__("a6") = (fid);
	register unsigned long a7 __asm__("a7") = (ext);

	__asm__ volatile("ecall"
			 : "+r"(a0), "+r"(a1)
			 : "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a6), "r"(a7)
			 : "memory");

	ret.error = a0;
	ret.value = a1;

	return ret;
}

/** Return the SBI specification version in the value field. */
static inline struct sbiret sbi_get_spec_version(void)
{
	return sbi_ecall(0, 0, 0, 0, 0, 0, SBI_EXT_BASE_GET_SPEC_VERSION, SBI_EXT_BASE);
}

/** Return the SBI provider's implementation ID. */
static inline struct sbiret sbi_get_impl_id(void)
{
	return sbi_ecall(0, 0, 0, 0, 0, 0, SBI_EXT_BASE_GET_IMP_ID, SBI_EXT_BASE);
}

/** Return the SBI provider's implementation-specific version. */
static inline struct sbiret sbi_get_impl_version(void)
{
	return sbi_ecall(0, 0, 0, 0, 0, 0, SBI_EXT_BASE_GET_IMP_VERSION, SBI_EXT_BASE);
}

/** On success, a nonzero value indicates that the extension is available. */
static inline struct sbiret sbi_probe_extension(unsigned long eid)
{
	return sbi_ecall(eid, 0, 0, 0, 0, 0, SBI_EXT_BASE_PROBE_EXT, SBI_EXT_BASE);
}

/** Return the machine vendor ID visible to the supervisor. */
static inline struct sbiret sbi_get_mvendorid(void)
{
	return sbi_ecall(0, 0, 0, 0, 0, 0, SBI_EXT_BASE_GET_MVENDORID, SBI_EXT_BASE);
}

/** Return the machine architecture ID visible to the supervisor. */
static inline struct sbiret sbi_get_marchid(void)
{
	return sbi_ecall(0, 0, 0, 0, 0, 0, SBI_EXT_BASE_GET_MARCHID, SBI_EXT_BASE);
}

/** Return the machine implementation ID visible to the supervisor. */
static inline struct sbiret sbi_get_mimpid(void)
{
	return sbi_ecall(0, 0, 0, 0, 0, 0, SBI_EXT_BASE_GET_MIMPID, SBI_EXT_BASE);
}

/** Program the absolute 64-bit timer deadline, split across a0/a1 on RV32. */
static inline struct sbiret sbi_set_timer(uint64_t deadline)
{
	unsigned long hi = IS_ENABLED(CONFIG_64BIT) ? 0UL : (unsigned long)(deadline >> 32);

	return sbi_ecall((unsigned long)deadline, hi, 0, 0, 0, 0, SBI_EXT_TIME_SET_TIMER,
			 SBI_EXT_TIME);
}

/** Request a system reset or shutdown. */
static inline struct sbiret sbi_system_reset(uint32_t type, uint32_t reason)
{
	return sbi_ecall(type, reason, 0, 0, 0, 0, SBI_EXT_SRST_RESET, SBI_EXT_SRST);
}

/** Send a supervisor software interrupt to the selected harts. */
static inline struct sbiret sbi_send_ipi(unsigned long hart_mask, unsigned long hart_mask_base)
{
	return sbi_ecall(hart_mask, hart_mask_base, 0, 0, 0, 0, SBI_EXT_IPI_SEND_IPI, SBI_EXT_IPI);
}

/** Start a hart at a physical address, passing opaque in a1 on entry. */
static inline struct sbiret sbi_hart_start(unsigned long hartid, unsigned long start_addr,
					   unsigned long opaque)
{
	return sbi_ecall(hartid, start_addr, opaque, 0, 0, 0, SBI_EXT_HSM_HART_START, SBI_EXT_HSM);
}

/** Stop the calling hart. A successful call does not return. */
static inline struct sbiret sbi_hart_stop(void)
{
	return sbi_ecall(0, 0, 0, 0, 0, 0, SBI_EXT_HSM_HART_STOP, SBI_EXT_HSM);
}

/** Write one byte to the SBI debug console. */
static inline struct sbiret sbi_debug_console_write_byte(unsigned char ch)
{
	return sbi_ecall(ch, 0, 0, 0, 0, 0, SBI_EXT_DBCN_CONSOLE_WRITE_BYTE, SBI_EXT_DBCN);
}

/** Legacy console putchar returns zero on success or a negative error in a0. */
static inline long sbi_legacy_console_putchar(unsigned char ch)
{
	return sbi_ecall(ch, 0, 0, 0, 0, 0, 0, SBI_EXT_0_1_CONSOLE_PUTCHAR).error;
}
#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_RISCV_SBI_H_ */
