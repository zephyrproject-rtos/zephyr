/*
 * Copyright (c) 2015 Intel corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Public interface for configuring interrupts
 */
#ifndef ZEPHYR_INCLUDE_IRQ_H_
#define ZEPHYR_INCLUDE_IRQ_H_

/* Pull in the arch-specific implementations */
#include <zephyr/arch/cpu.h>

#ifndef _ASMLANGUAGE
#include <limits.h>
#include <stdbool.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup isr_apis Interrupt Service Routine APIs
 * @ingroup kernel_apis
 * @{
 */

/**
 * @brief Initialize an interrupt handler.
 *
 * This routine initializes an interrupt handler for an IRQ. The IRQ must be
 * subsequently enabled before the interrupt handler begins servicing
 * interrupts.
 *
 * @warning
 * Although this routine is invoked at run-time, all of its arguments must be
 * computable by the compiler at build time.
 *
 * @param irq_p IRQ line number.
 * @param priority_p Interrupt priority.
 * @param isr_p Address of interrupt service routine.
 * @param isr_param_p Parameter passed to interrupt service routine.
 * @param flags_p Architecture-specific IRQ configuration flags..
 */
#define IRQ_CONNECT(irq_p, priority_p, isr_p, isr_param_p, flags_p) \
	ARCH_IRQ_CONNECT(irq_p, priority_p, isr_p, isr_param_p, flags_p)

/**
 * Configure a dynamic interrupt.
 *
 * Use this instead of IRQ_CONNECT() if arguments cannot be known at build time.
 *
 * @param irq IRQ line number
 * @param priority Interrupt priority
 * @param routine Interrupt service routine
 * @param parameter ISR parameter
 * @param flags Arch-specific IRQ configuration flags
 *
 * @return The vector assigned to this interrupt
 */
static inline int
irq_connect_dynamic(unsigned int irq, unsigned int priority,
		    void (*routine)(const void *parameter),
		    const void *parameter, uint32_t flags)
{
	return arch_irq_connect_dynamic(irq, priority, routine, parameter,
					flags);
}

/**
 * Disconnect a dynamic interrupt.
 *
 * Use this in conjunction with shared interrupts to remove a routine/parameter
 * pair from the list of clients using the same interrupt line. If the interrupt
 * is not being shared then the associated _sw_isr_table entry will be replaced
 * by (NULL, z_irq_spurious) (default entry).
 *
 * @param irq IRQ line number
 * @param priority Interrupt priority
 * @param routine Interrupt service routine
 * @param parameter ISR parameter
 * @param flags Arch-specific IRQ configuration flags
 *
 * @return 0 in case of success, negative value otherwise
 */
static inline int
irq_disconnect_dynamic(unsigned int irq, unsigned int priority,
		       void (*routine)(const void *parameter),
		       const void *parameter, uint32_t flags)
{
	return arch_irq_disconnect_dynamic(irq, priority, routine,
					   parameter, flags);
}

/*
 * Direct interrupts are optional; only architectures selecting
 * CONFIG_ARCH_HAS_DIRECT_INTERRUPTS define the ARCH_*_DIRECT_* hooks used
 * below. Without these fallbacks the undefined function-like macros survive
 * preprocessing and misparse as K&R function definitions, which reports a
 * missing return type rather than the missing feature.
 *
 * Only the two API entry points are stubbed: the HEADER/FOOTER/PM hooks are
 * reachable solely from inside a direct ISR body, so the assertion on
 * ARCH_ISR_DIRECT_DECLARE() already covers them, and RX defines the
 * HEADER/FOOTER hooks for its internal ISR accounting without supporting
 * direct interrupts, so stubbing those would collide.
 *
 * The guard cannot test the hooks themselves: the arch-level irq.h headers
 * include this file before defining them. Doxygen is kept out so that the
 * documented stubs in arch_interface.h remain the only visible definitions.
 */
#if !defined(CONFIG_ARCH_HAS_DIRECT_INTERRUPTS) && !defined(__DOXYGEN__)

#define Z_ISR_DIRECT_UNSUPPORTED \
	BUILD_ASSERT(0, "direct interrupts are not supported by this architecture")

#define ARCH_IRQ_DIRECT_CONNECT(irq_p, priority_p, isr_p, flags_p) \
	Z_ISR_DIRECT_UNSUPPORTED
#define ARCH_ISR_DIRECT_DECLARE(name) \
	Z_ISR_DIRECT_UNSUPPORTED; \
	int name(void)

#endif /* !CONFIG_ARCH_HAS_DIRECT_INTERRUPTS && !__DOXYGEN__ */

/**
 * @brief Initialize a 'direct' interrupt handler.
 *
 * This routine initializes an interrupt handler for an IRQ. The IRQ must be
 * subsequently enabled via irq_enable() before the interrupt handler begins
 * servicing interrupts.
 *
 * These ISRs are designed for performance-critical interrupt handling and do
 * not go through common interrupt handling code. They must be implemented in
 * such a way that it is safe to put them directly in the vector table.  For
 * ISRs written in C, The ISR_DIRECT_DECLARE() macro will do this
 * automatically. For ISRs written in assembly it is entirely up to the
 * developer to ensure that the right steps are taken.
 *
 * This type of interrupt currently has a few limitations compared to normal
 * Zephyr interrupts:
 * - No parameters are passed to the ISR.
 * - No stack switch is done, the ISR will run on the interrupted context's
 *   stack, unless the architecture automatically does the stack switch in HW.
 * - Interrupt locking state is unchanged from how the HW sets it when the ISR
 *   runs. On arches that enter ISRs with interrupts locked, they will remain
 *   locked.
 * - Scheduling decisions are now optional, controlled by the return value of
 *   ISRs implemented with the ISR_DIRECT_DECLARE() macro
 * - The call into the OS to exit power management idle state is now optional.
 *   Normal interrupts always do this before the ISR is run, but when it runs
 *   is now controlled by the placement of a ISR_DIRECT_PM() macro, or omitted
 *   entirely.
 *
 * @warning
 * Although this routine is invoked at run-time, all of its arguments must be
 * computable by the compiler at build time.
 *
 * @note
 * All IRQs configured with the IRQ_ZERO_LATENCY flag must be declared as
 * direct.
 *
 * @param irq_p IRQ line number.
 * @param priority_p Interrupt priority.
 * @param isr_p Address of interrupt service routine.
 * @param flags_p Architecture-specific IRQ configuration flags.
 */
#define IRQ_DIRECT_CONNECT(irq_p, priority_p, isr_p, flags_p) \
	ARCH_IRQ_DIRECT_CONNECT(irq_p, priority_p, isr_p, flags_p)

/**
 * @brief Common tasks before executing the body of an ISR
 *
 * This macro must be at the beginning of all direct interrupts and performs
 * minimal architecture-specific tasks before the ISR itself can run. It takes
 * no arguments and has no return value.
 */
#define ISR_DIRECT_HEADER() ARCH_ISR_DIRECT_HEADER()

/**
 * @brief Common tasks before exiting the body of an ISR
 *
 * This macro must be at the end of all direct interrupts and performs
 * minimal architecture-specific tasks like EOI. It has no return value.
 *
 * In a normal interrupt, a check is done at end of interrupt to invoke
 * z_swap() logic if the current thread is preemptible and there is another
 * thread ready to run in the kernel's ready queue cache. This is now optional
 * and controlled by the check_reschedule argument. If unsure, set to nonzero.
 * On systems that do stack switching and nested interrupt tracking in software,
 * z_swap() should only be called if this was a non-nested interrupt.
 *
 * @param check_reschedule If nonzero, additionally invoke scheduling logic
 */
#define ISR_DIRECT_FOOTER(check_reschedule) \
	ARCH_ISR_DIRECT_FOOTER(check_reschedule)

/**
 * @brief Perform power management idle exit logic
 *
 * This macro may optionally be invoked somewhere in between IRQ_DIRECT_HEADER()
 * and IRQ_DIRECT_FOOTER() invocations. It performs tasks necessary to
 * exit power management idle state. It takes no parameters and returns no
 * arguments. It may be omitted, but be careful!
 *
 * @warning
 * This macro must not be used at all with IRQs configured with the
 * IRQ_ZERO_LATENCY flag.
 */
#define ISR_DIRECT_PM() ARCH_ISR_DIRECT_PM()

/**
 * @brief Helper macro to declare a direct interrupt service routine.
 *
 * This will declare the function in a proper way and automatically include
 * the ISR_DIRECT_FOOTER() and ISR_DIRECT_HEADER() macros. The function should
 * return nonzero status if a scheduling decision should potentially be made.
 * See ISR_DIRECT_FOOTER() for more details on the scheduling decision.
 *
 * For architectures that support 'regular' and 'fast' interrupt types, where
 * these interrupt types require different assembly language handling of
 * registers by the ISR, this will always generate code for the 'fast'
 * interrupt type.
 *
 * @warning
 * Any ISRs that serve IRQs configured with the IRQ_ZERO_LATENCY flag must
 * always return 0 in this macro.
 *
 * Example usage:
 *
 *     ISR_DIRECT_DECLARE(my_isr)
 *     {
 *             bool done = do_stuff();
 *             ISR_DIRECT_PM(); // done after do_stuff() due to latency concerns
 *             if (!done) {
 *                 return 0; // don't bother checking if we have to z_swap()
 *             }
 *
 *             k_sem_give(some_sem);
 *             return 1;
 *      }
 *
 * @param name symbol name of the ISR
 */
#define ISR_DIRECT_DECLARE(name) ARCH_ISR_DIRECT_DECLARE(name)

/**
 * @brief Lock interrupts.
 * @def irq_lock()
 *
 * This routine masks interrupts on the local CPU. It returns an unsigned
 * integer "lock-out key", which is an architecture-dependent indicator of
 * whether interrupts were locked prior to the call. The lock-out key must be
 * passed to irq_unlock() to restore the previous interrupt state.
 *
 * @note
 * This routine must also serve as a memory barrier to ensure the uniprocessor
 * implementation of spinlocks is correct.
 *
 * @note
 * When @kconfig{CONFIG_SMP} is enabled, this routine acquires a single
 * system-wide lock after masking local interrupts. Nested calls do not
 * reacquire the lock. This serializes irq_lock() critical sections across
 * CPUs, even when they protect unrelated resources. Other CPUs trying to
 * acquire the lock spin with interrupts masked until it is released.
 *
 * For mutual exclusion, prefer k_spin_lock() with a dedicated struct
 * k_spinlock. When @kconfig{CONFIG_SMP} is disabled, k_spin_lock()
 * reduces to masking interrupts on the local CPU. For critical sections
 * that may be long or block, prefer a higher-level synchronization
 * primitive.
 *
 * The underlying architecture primitive arch_irq_lock() masks interrupts
 * on the local CPU but provides no mutual exclusion across CPUs. It is
 * not a drop-in replacement for irq_lock() on SMP systems.
 *
 * Calls to irq_lock() can be nested. The caller must save each key and
 * pass the keys to irq_unlock() in the reverse order they were acquired.
 *
 * This routine can only be invoked from supervisor mode. Some architectures
 * (for example, ARM) will fail silently if invoked from user mode instead
 * of generating an exception.
 *
 * This routine can be called by ISRs and threads.
 *
 * @warning
 * As long as all recursive calls to irq_lock() have not been balanced with
 * corresponding irq_unlock() calls, the caller "holds the interrupt lock".
 * "Holding the interrupt lock" when a context switch occurs is illegal.
 *
 * @warning
 * The lock-out key should never be used to manually re-enable interrupts
 * or to inspect or manipulate the contents of the CPU's interrupt bits.
 *
 * @return An architecture-dependent lock-out key representing the
 *         "interrupt disable state" prior to the call.
 */
#ifdef CONFIG_SMP
unsigned int z_smp_global_lock(void);
#define irq_lock() z_smp_global_lock()
#else
#define irq_lock() arch_irq_lock()
#endif

/**
 * @brief Unlock interrupts.
 * @def irq_unlock()
 *
 * This routine restores the interrupt state saved by irq_lock(). The caller
 * must call irq_unlock() once for each call to irq_lock(), supplying the
 * keys in the reverse order they were acquired.
 *
 * @note
 * This routine must also serve as a memory barrier to ensure the uniprocessor
 * implementation of spinlocks is correct.
 *
 * @note
 * When @kconfig{CONFIG_SMP} is enabled, the outermost call to irq_unlock()
 * releases the global lock before restoring the local CPU's interrupt
 * state from @p key.
 *
 * Use k_spin_unlock() to release a lock acquired with k_spin_lock().
 * The underlying architecture primitive arch_irq_unlock() restores only
 * the local CPU's interrupt state saved by arch_irq_lock().
 *
 * This routine can only be invoked from supervisor mode. Some architectures
 * (for example, ARM) will fail silently if invoked from user mode instead
 * of generating an exception.
 *
 * @note Can be called by ISRs.
 *
 * @param key Lock-out key generated by irq_lock().
 */
#ifdef CONFIG_SMP
void z_smp_global_unlock(unsigned int key);
#define irq_unlock(key) z_smp_global_unlock(key)
#else
#define irq_unlock(key) arch_irq_unlock(key)
#endif

/**
 * @brief Enable an IRQ.
 *
 * This routine enables interrupts from source @a irq.
 *
 * @param irq IRQ line.
 */
#define irq_enable(irq) arch_irq_enable(irq)

/**
 * @brief Disable an IRQ.
 *
 * This routine disables interrupts from source @a irq.
 *
 * @param irq IRQ line.
 */
#define irq_disable(irq) arch_irq_disable(irq)

/**
 * @brief Get IRQ enable state.
 *
 * This routine indicates if interrupts from source @a irq are enabled.
 *
 * @param irq IRQ line.
 *
 * @return interrupt enable state, true or false
 */
#define irq_is_enabled(irq) arch_irq_is_enabled(irq)

/*
 * Namespaced equivalents of the interrupt APIs above. New code should
 * prefer these. The unprefixed names remain fully supported and must stay
 * function-like macros: vendor HAL headers declare functions with those
 * names, and a macro coexists with such a declaration where a function
 * definition would conflict.
 */

/**
 * @brief Lock interrupts; namespaced equivalent of irq_lock().
 *
 * See irq_lock() for details, including @kconfig{CONFIG_SMP} behavior.
 *
 * @return An architecture-dependent lock-out key to pass to k_irq_unlock().
 */
static ALWAYS_INLINE unsigned int k_irq_lock(void)
{
	return irq_lock();
}

/**
 * @brief Unlock interrupts; namespaced equivalent of irq_unlock().
 *
 * See irq_unlock() for details, including @kconfig{CONFIG_SMP} behavior.
 *
 * @param key Lock-out key returned by k_irq_lock().
 */
static ALWAYS_INLINE void k_irq_unlock(unsigned int key)
{
	irq_unlock(key);
}

/**
 * @brief Enable an IRQ; namespaced equivalent of irq_enable().
 *
 * @param irq IRQ line.
 */
static ALWAYS_INLINE void k_irq_enable(unsigned int irq)
{
	irq_enable(irq);
}

/**
 * @brief Disable an IRQ; namespaced equivalent of irq_disable().
 *
 * @param irq IRQ line.
 */
static ALWAYS_INLINE void k_irq_disable(unsigned int irq)
{
	irq_disable(irq);
}

/**
 * @brief Get IRQ enable state; namespaced equivalent of irq_is_enabled().
 *
 * @param irq IRQ line.
 *
 * @return interrupt enable state, true or false
 */
static ALWAYS_INLINE int k_irq_is_enabled(unsigned int irq)
{
	return irq_is_enabled(irq);
}

/**
 * @brief Configure a dynamic interrupt; namespaced equivalent of
 *        irq_connect_dynamic().
 *
 * @param irq IRQ line number
 * @param priority Interrupt priority
 * @param routine Interrupt service routine
 * @param parameter ISR parameter
 * @param flags Arch-specific IRQ configuration flags
 *
 * @return The vector assigned to this interrupt
 */
static ALWAYS_INLINE int k_irq_connect_dynamic(unsigned int irq, unsigned int priority,
					       void (*routine)(const void *parameter),
					       const void *parameter, uint32_t flags)
{
	return irq_connect_dynamic(irq, priority, routine, parameter, flags);
}

/**
 * @brief Disconnect a dynamic interrupt; namespaced equivalent of
 *        irq_disconnect_dynamic().
 *
 * @param irq IRQ line number
 * @param priority Interrupt priority
 * @param routine Interrupt service routine
 * @param parameter ISR parameter
 * @param flags Arch-specific IRQ configuration flags
 *
 * @return 0 in case of success, negative value otherwise
 */
static ALWAYS_INLINE int k_irq_disconnect_dynamic(unsigned int irq, unsigned int priority,
						  void (*routine)(const void *parameter),
						  const void *parameter, uint32_t flags)
{
	return irq_disconnect_dynamic(irq, priority, routine, parameter, flags);
}

#if defined(CONFIG_ARCH_HAS_IRQ_PENDING_OPS) || defined(__DOXYGEN__)
/**
 * @brief Clear the pending state of an IRQ.
 *
 * Discard a latched, not yet serviced interrupt from source @a irq. Only the
 * controller's latched state is affected: a level-triggered line still
 * asserted by the peripheral pends again immediately.
 *
 * @kconfig_dep{CONFIG_ARCH_HAS_IRQ_PENDING_OPS}
 *
 * @param irq IRQ line.
 */
static ALWAYS_INLINE void k_irq_clear_pending(unsigned int irq)
{
	arch_irq_clear_pending(irq);
}

/**
 * @brief Set the pending state of an IRQ.
 *
 * Latch source @a irq in the interrupt controller as if the hardware had
 * raised it. The peripheral behind @a irq knows nothing about a
 * software-raised interrupt.
 *
 * @kconfig_dep{CONFIG_ARCH_HAS_IRQ_PENDING_OPS}
 *
 * @param irq IRQ line.
 */
static ALWAYS_INLINE void k_irq_set_pending(unsigned int irq)
{
	arch_irq_set_pending(irq);
}

/**
 * @brief Get IRQ pending state.
 *
 * Report whether an interrupt from source @a irq is latched in the interrupt
 * controller and has not been serviced yet. The result is a momentary
 * snapshot.
 *
 * @kconfig_dep{CONFIG_ARCH_HAS_IRQ_PENDING_OPS}
 *
 * @param irq IRQ line.
 *
 * @return interrupt pending state, true or false
 */
static ALWAYS_INLINE bool k_irq_is_pending(unsigned int irq)
{
	return arch_irq_is_pending(irq);
}
#endif /* CONFIG_ARCH_HAS_IRQ_PENDING_OPS */

#if defined(CONFIG_ARCH_HAS_IRQ_GET_ACTIVE) || defined(__DOXYGEN__)
/**
 * @brief Value returned by k_irq_get_active() outside interrupt context.
 */
#define K_IRQ_ACTIVE_NONE UINT_MAX

/**
 * @brief Get the IRQ currently being serviced on this CPU.
 *
 * Report the interrupt line whose handler is executing on the current CPU,
 * the innermost one when interrupts nest. Only hardware interrupts
 * dispatched through the architecture interrupt path are reported;
 * irq_offload() handlers and CPU exceptions are not.
 *
 * @kconfig_dep{CONFIG_ARCH_HAS_IRQ_GET_ACTIVE}
 *
 * @return the active IRQ line, or @ref K_IRQ_ACTIVE_NONE if no interrupt is
 *         being serviced
 */
static ALWAYS_INLINE unsigned int k_irq_get_active(void)
{
	return arch_irq_get_active();
}
#endif /* CONFIG_ARCH_HAS_IRQ_GET_ACTIVE */

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ASMLANGUAGE */
#endif /* ZEPHYR_INCLUDE_IRQ_H_ */
