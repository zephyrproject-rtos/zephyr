.. _sys_thread_pools:

System Thread Pools
###################

The :ref:`system thread pool API <sys_thread_apis>` creates threads and thread stacks
without the caller providing storage for them. It is what a runtime uses when the number of
threads is not known at build time: a C library, a language runtime, or an application
that starts workers on demand.

.. contents::
    :local:
    :depth: 2

Concepts
********

A thread created with :c:func:`k_thread_create` runs on a :c:struct:`k_thread` object and
a stack that the application defines. With :c:func:`sys_thread_create` both come from
system pools, and both return to their pools when the thread has terminated and has been
joined, or has terminated after :c:func:`k_thread_detach`.

Each pool has two parts:

* a **static minimum**, a number of objects reserved at build time, which are always
  available and need no heap;
* an **elastic part** above the minimum and up to a maximum, allocated on demand and
  released when it is no longer used.

A pool whose maximum equals its minimum never allocates at run time.

Thread stacks
=============

:c:func:`sys_thread_stack_alloc` hands out a stack of at least the requested size. A request
of up to :kconfig:option:`CONFIG_SYS_THREAD_STACK_SIZE` bytes is served from the pool. A
larger one is served from anonymous memory with
:kconfig:option:`CONFIG_SYS_THREAD_STACK_ALLOC_ANON`, or from the system heap with
:kconfig:option:`CONFIG_SYS_THREAD_STACK_ALLOC_HEAP`.

A stack belongs to whoever asked for it:

* a stack that :c:func:`sys_thread_create` allocates for its thread, because the caller
  passed ``NULL``, is returned to the pool with the thread;
* a stack that the caller allocated with :c:func:`sys_thread_stack_alloc` and passed to
  :c:func:`sys_thread_create` stays the caller's, also after the thread has terminated,
  until the caller releases it with :c:func:`sys_thread_stack_destroy`.

:c:func:`sys_thread_stack_destroy` fails with ``-EBUSY`` while a thread that has not
terminated still runs on the stack.

User mode
=========

The API is available to user threads. A thread object and a stack drawn from the pools are
kernel objects; the creating thread is granted access to them, and the new thread to its
own. A kernel thread that allocates a stack for a user thread passes :c:macro:`K_USER`.

Implementation
**************

Creating a thread
=================

.. code-block:: c

    static void worker(void *p1, void *p2, void *p3)
    {
        /* ... */
    }

    struct k_thread *th;
    int ret;

    ret = sys_thread_create(&th, NULL, 0, 0, worker, NULL, NULL, NULL,
                            K_PRIO_PREEMPT(5), 0);
    if (ret == 0) {
        (void)k_thread_join(th, K_FOREVER);
    }

Passing ``NULL`` and ``0`` for the stack and its size lets the pool choose both. After the
join returns, ``th`` must not be used again: the object is back in its pool.

Running once
============

:c:func:`sys_thread_once` runs an initialization function exactly once, however many
threads call it with the same :c:type:`sys_thread_once_t`. The others wait until the
function has returned.

Configuration Options
*********************

* :kconfig:option:`CONFIG_SYS_THREAD`
* :kconfig:option:`CONFIG_SYS_THREAD_THREAD_MIN`
* :kconfig:option:`CONFIG_SYS_THREAD_THREAD_MAX`
* :kconfig:option:`CONFIG_SYS_THREAD_STACK_MIN`
* :kconfig:option:`CONFIG_SYS_THREAD_STACK_MAX`
* :kconfig:option:`CONFIG_SYS_THREAD_STACK_SIZE`
* :kconfig:option:`CONFIG_SYS_THREAD_STACK_ALLOC_ANON`
* :kconfig:option:`CONFIG_SYS_THREAD_STACK_ALLOC_HEAP`

API Reference
*************

.. doxygengroup:: sys_thread_apis
