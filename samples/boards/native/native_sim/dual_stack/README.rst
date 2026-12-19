.. SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
.. SPDX-License-Identifier: Apache-2.0

.. _native_sim_dual_stack_sample:

Native simulator dual stack
###########################

This sample runs two Zephyr threads on their Zephyr stack objects.
Each thread also has a Linux pthread stack. The generated wrapper for the
sample's ``__hostcall`` function switches to the original stack of the same
pthread. The sample checks the addresses of local variables against the Zephyr
stack bounds and the bounds reported by ``pthread_getattr_np()``.

The worker sleeps and resumes on a simulated timer interrupt. The main
thread joins the worker and checks its own stack again. The reported stack
high-water marks refer to the Zephyr stack objects.

Build and run
*************

Use an x86-64 Linux host with glibc.

.. code-block:: console

   west build -b native_sim/native/64 -d build/dual-stack samples/boards/native/native_sim/dual_stack
   build/dual-stack/zephyr/zephyr.exe -stop_at=0.1

The run ends with ``PASS: guest and pthread stacks verified``.

The backend uses ``swapcontext()`` and retains pthread scheduling. Zephyr core
thread handoffs, the CPU idle wait, and native simulator tracing and exit use
generated wrappers. Native drivers can mark a host function with
``__hostcall`` or enter the bridge explicitly through
``posix_call_on_host_stack()``. A simulated interrupt executes on the Zephyr
thread stack. The startup context before the first Zephyr thread runs on its
pthread stack.
