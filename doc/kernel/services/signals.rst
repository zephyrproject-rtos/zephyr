.. _kernel_signals:

Signals
#######

A :dfn:`signal` is an asynchronous notification sent to a thread. The thread receiving it may
block it, ignore it, let the kernel take the default action for it, or catch it with a handler
that runs in the receiving thread, in that thread's own mode, between two instructions of its
regular code.

.. contents::
    :local:
    :depth: 2

Concepts
********

Signals are numbered from 1 to :kconfig:option:`CONFIG_SIGNAL_SET_SIZE`. Numbers 1 to 31 are the
standard signals, named ``K_SIG_HUP`` to ``K_SIG_SYS`` after their POSIX counterparts.
Numbers from :c:macro:`K_SIG_RTMIN` up are the :c:macro:`K_SIG_NUM_RT` realtime signals; they
have no predefined meaning and are queued with a value. The signal set size is the maximum of
the configured value and every ``CONFIG_SIGNAL_SET_SIZE_MIN_*`` option that a subsystem
declares, so each user of signals states how many it needs and the kernel sizes its sets once.

A signal has a life in three stages:

Generation
   :c:func:`k_sig_queue` queues a signal, with a :c:union:`k_sig_val`, to a target thread. It
   may be called from an interrupt. The kernel keeps the queued signals in one queue of
   :kconfig:option:`CONFIG_SIGNAL_QUEUE_SIZE` entries, shared by every thread, and
   :c:func:`k_sig_queue` fails with ``-EAGAIN`` when it is full. A signal that its target has
   unblocked and ignores is discarded as it is generated, so a flood of ignored signals holds
   no entries. Repeats of a signal are queued, each with its own value, not merged.
   :c:func:`k_sig_alarm` arms one system-wide alarm that queues ``K_SIG_ALRM`` to the calling
   thread when it expires.

Pending
   A signal stays pending between its generation and its delivery. It pends while its target
   has it blocked, and while the target runs. :c:func:`k_sig_pending` reports the signals
   pending for the calling thread. A thread that waits for a signal with
   :c:func:`k_sig_timedwait` takes it from the queue directly, without delivery; a signal
   waited for this way should be blocked, so that it cannot be delivered first.

Delivery
   A pending signal that its target has unblocked is delivered when the target thread next
   returns from a system call, or from a kernel call in a build without user mode. The signal's
   action decides what happens then: the thread ignores it, the kernel takes the default action
   for it, or the thread runs its handler. The kernel does not deliver a signal to a thread
   that does not make system calls, or while an interrupt is being serviced.

Signal Sets and the Signal Mask
===============================

A :c:struct:`k_sig_set` holds one bit per signal. The set functions :c:func:`k_sig_emptyset`,
:c:func:`k_sig_fillset`, :c:func:`k_sig_addset`, :c:func:`k_sig_delset`,
:c:func:`k_sig_ismember` and :c:func:`k_sig_setisempty` operate on it.

Every thread has a :dfn:`signal mask`: the set of signals it blocks. A blocked signal is not
delivered, it pends until unblocked. :c:func:`k_sig_mask` adds signals to the mask
(:c:macro:`K_SIG_BLOCK`), removes them (:c:macro:`K_SIG_UNBLOCK`), or replaces the mask
(:c:macro:`K_SIG_SETMASK`), and stores the previous mask in ``oset``. A kernel thread starts
with every signal blocked, so that a worker started on another thread's behalf never becomes a
delivery target. A user thread created from a system call inherits the mask of the thread
creating it; one created by kernel code starts with an empty mask. A user thread cannot block
``K_SIG_KILL`` or ``K_SIG_STOP``, and no thread can ignore or catch them.

Actions
=======

A :c:struct:`k_sig_action` describes what delivery of a signal does for a thread.
:c:func:`k_sig_action` installs or examines the action for one signal of the calling thread.
The ``handler`` member is one of:

* :c:macro:`K_SIG_DFL`, the default action. For most signals the default is to terminate the
  thread, by aborting it. ``K_SIG_CHLD`` and ``K_SIG_URG`` are ignored by default, as are the
  job-control signals ``K_SIG_CONT``, ``K_SIG_STOP``, ``K_SIG_TSTP``, ``K_SIG_TTIN`` and
  ``K_SIG_TTOU``, which the kernel does not act on.
* :c:macro:`K_SIG_IGN`: the signal is discarded.
* A :c:type:`k_sig_handler_t` function, called in the receiving thread with the signal
  number, a :c:struct:`k_sig_info` describing the signal and a :c:struct:`k_sig_ucontext`
  holding the signal mask the interrupted code resumes with. The handler may change that mask.

The ``mask`` member is added to the thread's signal mask while the handler runs, and the signal
being handled is added too unless ``flags`` has :c:macro:`K_SIG_SA_NODEFER`.
:c:macro:`K_SIG_SA_RESETHAND` restores the default action before the handler runs, so that
the handler runs once. :c:macro:`K_SIG_SA_SIGINFO` records that the handler takes the three
arguments. The ``user_data`` member is stored with the action and returned to a handler in
progress by :c:func:`k_sig_current`, for a layer that interposes a handler of its own in front
of the one its caller installed.

An action is a property of the installing thread. Actions other than the default are kept in a
database of :kconfig:option:`CONFIG_SIGNAL_ACTION_DB_SIZE` entries, shared by every thread and
sized, like the signal set, as the maximum of the configured value and every
``CONFIG_SIGNAL_ACTION_DB_SIZE_MIN_*`` option. :c:func:`k_sig_action` fails with ``-ENOMEM``
when it is full. A thread's actions are released when the thread ends.

Handlers
========

A handler runs in the thread the signal was delivered to, on that thread's stack, in that
thread's mode: a user thread's handler runs in user mode. The kernel saves what it needs to
resume the interrupted code once, in the thread's own kernel-side context, and nothing is
pushed onto the thread's stack beyond the handler's frame.

Handlers run in series. While one is in progress the kernel delivers no further signal to the
thread, so a signal that becomes deliverable inside a handler, for example at the return of a
system call the handler makes, pends until the handler returns. A handler that leaves by a
non-local jump instead of returning calls :c:func:`k_sig_abandon` to end its delivery, so that
later signals are delivered; it may install the signal mask to continue with at the same time.
When a handler returns, the kernel installs the signal mask from the handler's
:c:struct:`k_sig_ucontext`, which starts as the mask the thread had before delivery, and
resumes the interrupted code where it left off.

Nothing saves or restores floating-point or vector state around a handler, so a handler that
uses those registers corrupts the state of the code it interrupted. A handler confines itself to
integer code, and that includes code the compiler generates: a ``memcpy()`` or a large structure
assignment inside a handler may be vectorised onto those registers. Handler sources can be
compiled with ``-mgeneral-regs-only``, or the architecture's equivalent, to rule that out.

The number of signals a thread has handled is available from :c:func:`k_sig_delivered`.
Sampling it before and after a blocking operation tells whether a handler ran in between,
without any state shared between the handler and the code that waits.

Delivery Point
==============

Signals are delivered on the return from a system call. The generated system call wrappers
test one system-wide count of pending signal work inline, and only when it is non-zero do they
take the out-of-line path that claims the thread's next deliverable signal and runs its handler.
A build without user mode runs the handler directly after the call, in the calling thread. A
build with user mode redirects the thread through a trampoline that runs in the thread's own
mode and comes back into the kernel through :c:func:`k_sig_return`, which restores the mask and
the interrupted context. This requires the architecture to support user-mode signal delivery,
which it declares with ``CONFIG_ARCH_SUPPORTS_USERSPACE_SIGNALS``; an architecture may provide
its own trampoline with ``CONFIG_ARCH_HAS_SIGNAL_TRAMPOLINE``.

Interruptible Waits
===================

A signal queued to a thread blocked in a wait that signals may interrupt wakes the thread,
and the wait fails with ``-EINTR``. A wait opts in at its wait site, so the kernel's own waits
are never cut short; the sleeps, the socket accept, connect and receive waits, poll and
select, and the eventfd reads and writes opt in. A signal that the thread blocks or ignores
does not interrupt a wait. :c:func:`k_sig_timedwait` ends with ``-EINTR`` when a deliverable
signal outside its set arrives, so a thread waiting for one signal can still be terminated
by, or run the handler of, another.

A call interrupted by a signal whose handler was installed with :c:macro:`K_SIG_SA_RESTART`
does not fail: once the handler returns the call goes on, and a call with a timeout keeps the
deadline it started with however often it is interrupted. A user thread's frame re-enters the
call; a kernel thread's wait site waits again. A call interrupted by a signal that runs no
handler goes on as well.

Killing a Thread
================

``K_SIG_KILL`` reaches a thread wherever it runs. A thread blocked in an interruptible wait
wakes and ends at its next return to user mode. A thread spinning in user mode that never
enters the kernel is marked and its CPU is interrupted, and the thread ends on the way back
from that interrupt. A kernel thread has no user context to leave by, and the sender aborts
it. No code of the thread runs on the way out.

Faults
======

A fault a user thread takes, an invalid memory access, an illegal instruction, an arithmetic
exception or a breakpoint, generates ``K_SIG_SEGV``, ``K_SIG_BUS``, ``K_SIG_ILL``,
``K_SIG_FPE`` or ``K_SIG_TRAP`` for the faulting thread instead of a fatal error; the
:c:struct:`k_sig_info` carries the fault's code and address. The signal is delivered to the
thread's handler on its way back to user mode. When the thread blocks or ignores the signal,
has the default action for it, or faults inside a handler, the thread ends with the signal.
A handler for a fault that returns ends the thread the same way, since the faulting
instruction cannot be resumed.

Implementation
**************

Sending a Signal
================

A signal is sent with :c:func:`k_sig_queue`, which takes the target thread, the signal number
and a value. A signal number of ``0`` sends nothing and checks that the target exists.

.. code-block:: c

   union k_sig_val value = { .sival_int = 42 };
   int ret = k_sig_queue(target, K_SIG_USR1, value);

Catching a Signal
=================

A handler is installed with :c:func:`k_sig_action`. Here the thread blocks ``K_SIG_USR2``
while the handler for ``K_SIG_USR1`` runs.

.. code-block:: c

   static void handler(int sig, struct k_sig_info *info, void *context)
   {
           printk("signal %d, value %d\n", sig, info->value.sival_int);
   }

   struct k_sig_action act = {
           .handler = handler,
           .flags = K_SIG_SA_SIGINFO,
   };

   k_sig_emptyset(&act.mask);
   k_sig_addset(&act.mask, K_SIG_USR2);
   k_sig_action(K_SIG_USR1, &act, NULL);

Waiting for a Signal
====================

A thread takes a signal synchronously with :c:func:`k_sig_timedwait`. The signal is blocked
first, so that it is not delivered to a handler or acted on by default before the wait.

.. code-block:: c

   struct k_sig_set set;
   struct k_sig_info info;

   k_sig_emptyset(&set);
   k_sig_addset(&set, K_SIG_USR1);
   k_sig_mask(K_SIG_BLOCK, &set, NULL);

   int sig = k_sig_timedwait(&set, &info, K_SECONDS(1));

Declaring a Requirement
=======================

A subsystem that uses signals declares the signal numbers it needs and the number of actions
its threads install, so that a configuration that selects it is sized for it. The kernel takes
the largest of every such option.

.. code-block:: kconfig

   config SIGNAL_SET_SIZE_MIN_MY_SUBSYS
   	def_int 32
   	depends on MY_SUBSYS

   config SIGNAL_ACTION_DB_SIZE_MIN_MY_SUBSYS
   	def_int 4
   	depends on MY_SUBSYS

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_SIGNAL`
* :kconfig:option:`CONFIG_SIGNAL_SET_SIZE`
* :kconfig:option:`CONFIG_SIGNAL_QUEUE_SIZE`
* :kconfig:option:`CONFIG_SIGNAL_ACTION_DB_SIZE`

API Reference
*************

.. doxygengroup:: k_sig_apis
