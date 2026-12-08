.. _xtensa_developer_guide:

Xtensa Developer Guide
######################

Overview
********

This page contains information on certain aspects when developing for
Xtensa-based platforms.

Coprocessors
************

The kernel allows threads to use the registers of Xtensa coprocessors, such as
the HiFi Audio Engine DSP, on cores that have them. The kernel only supports
the use of coprocessor registers by threads and not ISRs.

.. note::
    Presently, only the Intel ADSP ACE hardware platforms are configured for
    HiFi support by default.

Concepts
========

Three modes of operation are supported, which are described below.

No coprocessor registers mode
-----------------------------

This mode is used when the application has no threads that use coprocessor
registers. It is the kernel's default mode.

Unshared HiFi registers mode
----------------------------

This mode is used when the application has only a single thread that uses the
HiFi registers. The HiFi registers are left unchanged whenever a context
switch occurs.

.. note::
    The behavior is undefined, if two or more threads attempt to use
    the HiFi registers, as the kernel does not attempt to detect
    (nor prevent) multiple threads from using these registers.

Coprocessor sharing mode
------------------------

This mode is used when the application has two or more threads that use the
registers of a coprocessor. When enabled for a coprocessor, the kernel
automatically allows all threads to use its registers. Conceptually, it can be
sub-divided into two models--eager and lazy. They will both save and restore
the registers of the shared coprocessors, but they differ in when the registers
are saved and restored, as well as to where they are saved and from where they
are restored:

======  =========================================  =======================================
Model   Save                                       Load
======  =========================================  =======================================
Eager   on every switch-out and interrupt entry    on every switch-in and interrupt return
Lazy    when another thread uses the coprocessor   on first use (coprocessor exception)
======  =========================================  =======================================

In the eager sharing model, the registers of all shared coprocessors are saved
on the stack and restored, regardless of whether the thread used them or not.
Additional stack space may be required for each thread to account for the extra
registers that must be saved. This is the default of the two models.

In the lazy sharing model, the kernel tracks the thread that 'owns' each shared
coprocessor. If the 'owning' thread is switched out, the coprocessor registers
will not be saved until a new thread attempts to use the coprocessor, after
which that new thread becomes the new owner and its registers are loaded. The
registers are kept in the thread structure.

.. note::
    If an SMP system detects that the owner-to-be is still an owner on another
    CPU, an IPI will be sent to that CPU to initiate the saving of its
    coprocessor registers to memory. The current processor will then spin until
    the registers are saved. This spinning may result in sporadically longer
    delays. For the best performance, it is recommended that a thread
    using a shared coprocessor be pinned to a single CPU.

Configuration Options
=====================

The unshared HiFi registers mode is selected when configuration options
:kconfig:option:`CONFIG_XTENSA_HIFI_SHARING` and
:kconfig:option:`CONFIG_XTENSA_CP1_SHARING`, the HiFi coprocessor, are both
disabled but one of the configuration options
:kconfig:option:`CONFIG_XTENSA_HIFI3`, :kconfig:option:`CONFIG_XTENSA_HIFI4` or
:kconfig:option:`CONFIG_XTENSA_HIFI5` is enabled.

Coprocessor sharing is enabled for coprocessor *n*, as numbered by the core
configuration, with :kconfig:option:`CONFIG_XTENSA_CP1_SHARING` to
:kconfig:option:`CONFIG_XTENSA_CP7_SHARING`. Coprocessor 0, the FPU on cores
that have one, is shared with :kconfig:option:`CONFIG_FPU_SHARING` instead.
The model applies to all shared coprocessors: eager sharing is the default and
can be explicitly selected with
:kconfig:option:`CONFIG_XTENSA_CP_SHARING_MODEL_EAGER`; to select lazy sharing
instead, enable :kconfig:option:`CONFIG_XTENSA_CP_SHARING_MODEL_LAZY`.

Sharing of the HiFi registers is enabled with
:kconfig:option:`CONFIG_XTENSA_HIFI_SHARING`, which selects
:kconfig:option:`CONFIG_XTENSA_CP1_SHARING`. Its model is then selected with
:kconfig:option:`CONFIG_XTENSA_EAGER_HIFI_SHARING`, the default, or
:kconfig:option:`CONFIG_XTENSA_LAZY_HIFI_SHARING`.

With eager sharing, threads must have sufficient stack space for saving the
coprocessor register values during context switches as described above.
