.. _elastipool_api:

Elastic Object Pools
####################

An :dfn:`elastic object pool`, or :dfn:`elastipool`, allocates objects of a single fixed size.
It bridges the gap between guaranteed static allocation and on-demand dynamic growth: a
configured number of objects is allocated statically and is always available, and the pool may
grow from a heap, on demand, up to a configured maximum.

.. contents::
    :local:
    :depth: 2

Concepts
********

Any number of elastipool instances can be defined. Each instance is referenced by its memory
address.

An elastipool instance has the following key properties:

* The **size** and **alignment** of each object, measured in bytes. The size must be greater
  than zero. The alignment must be zero or a power of two; zero selects an alignment of one.

* **min**, the number of objects allocated statically at build time. These objects are
  guaranteed to be available, and they are allocated through a bitmap without using a heap.

* **max**, the upper bound on the number of objects allocated from the pool at any time. It
  must be greater than or equal to ``min``. When ``max`` is greater than ``min``, up to
  ``max - min`` additional objects may be allocated at run time from a heap or another memory
  pool. These allocations are not guaranteed.

Elastipool is useful where the number of objects required is not known at build time, such as
on larger systems that load applications at run time, while a minimum number of objects must
be available under all conditions.

The following figure shows the two parts of a pool. Allocation first consults the bitmap of
the statically allocated objects. Only when every one of them is in use does it fall through
to the heap, where a hash map records each object that the pool hands out.

.. graphviz::
   :caption: Parts of an elastic object pool

   digraph {
       rankdir=TB;
       ranksep=0.7;
       node [shape=box];
       edge [fontcolor=gray25];

       alloc [label="sys_elastipool_alloc()" shape=ellipse];

       subgraph cluster_static {
           label="Statically allocated objects (min)";
           color=gray60;
           fontcolor=gray25;
           bmp [label="Bitmap"];
           slab [label="{obj[0]|obj[1]|...|obj[min - 1]}" shape=record];
           bmp -> slab [label=" index"];
       }

       subgraph cluster_dynamic {
           label="Heap objects (up to max - min)";
           color=gray60;
           fontcolor=gray25;
           style=dashed;
           heap [label="Heap allocator"];
           map [label="Hash map"];
           heap -> map [label=" record"];
       }

       alloc -> bmp;
       alloc -> heap [style=dashed];
   }

The relationship between ``min`` and ``max`` selects one of three modes of operation. The mode
is selected when the pool is defined, so the same calls are used to allocate and release
objects in every mode.

Static-only Pools
=================

When ``min`` equals ``max``, the pool consists only of its statically allocated objects. No
heap and no hash map are required.

This is the most deterministic mode. It is appropriate for safety-critical or
memory-constrained systems where heap allocation is undesirable or unavailable.

Dynamic-only Pools
==================

When ``min`` is zero, all objects are allocated from the heap. The hash map tracks outstanding
allocations, so that a pointer can be validated when it is released or checked.

This mode requires :kconfig:option:`CONFIG_SYS_HASH_MAP` and
:kconfig:option:`CONFIG_SYS_HASH_FUNC32`.

Hybrid Pools
============

When ``min`` is non-zero and ``max`` is greater than ``min``, the pool operates in hybrid
("elastic") mode and uses both parts.

This mode provides guaranteed availability of the first ``min`` objects together with the
ability to allocate up to ``max``. Like dynamic-only pools, it requires
:kconfig:option:`CONFIG_SYS_HASH_MAP` and :kconfig:option:`CONFIG_SYS_HASH_FUNC32`.

Pools without a Hash Map
========================

When :kconfig:option:`CONFIG_SYS_HASH_MAP` is disabled, a pool defined at build time is
limited to its ``min`` statically allocated objects and becomes a static-only pool. One
definition therefore serves configurations with and without a heap. Allocation fails with
``-ENOMEM`` once the ``min`` objects are in use.

Synchronization
===============

Elastipool instances are externally synchronized. An instance contains no synchronization
primitive of its own, such as a mutex, a semaphore or a spinlock. The code that owns an
elastipool instance is required to serialize the calls that operate on it, if that is
necessary, typically with the lock that already protects the objects.

Implementation
**************

Defining an Elastipool
======================

An elastipool is defined at build time by calling :c:macro:`SYS_ELASTIPOOL_DEFINE`. The macro
defines the pool together with the storage and bitmap of its statically allocated objects.

The following code defines a pool of ``struct foo`` objects, of which 4 are allocated
statically and up to 12 more may be allocated from the heap.

.. code-block:: c

    SYS_ELASTIPOOL_DEFINE(foo_pool, sizeof(struct foo), __alignof__(struct foo), 4, 16);

Similarly, an elastipool can be defined in private scope:

.. code-block:: c

    SYS_ELASTIPOOL_DEFINE_STATIC(foo_pool, sizeof(struct foo), __alignof__(struct foo), 4, 16);

Pools defined with these macros allocate objects beyond ``min`` from the C library heap.

:c:macro:`SYS_ELASTIPOOL_DEFINE_ADVANCED` additionally accepts the heap allocator and the
storage of the statically allocated objects. It is intended for objects with their own
allocation or storage requirements, such as objects that must be placed in a particular memory
region. The allocator is a function of type :c:type:`sys_elastipool_api_heap_alloc_t`, which
allocates when its ``size`` argument is non-zero and releases otherwise.

The following code defines a pool whose objects beyond ``min`` are allocated from the kernel
heap.

.. code-block:: c

    static void *foo_heap_alloc(const void *ptr, size_t size, size_t align, uint32_t flags)
    {
        ARG_UNUSED(flags);

        if (size == 0) {
            k_free((void *)ptr);
            return NULL;
        }

        return k_aligned_alloc(align, size);
    }

    static struct foo foo_storage[4];
    SYS_ELASTIPOOL_DEFINE_ADVANCED(foo_pool, sizeof(struct foo), __alignof__(struct foo), 4, 16,
                                   foo_heap_alloc, foo_storage, static);

An elastipool can also be initialized at run time by calling :c:func:`sys_elastipool_init`.
The caller then provides every part of the instance.

.. code-block:: c

    static struct sys_elastipool foo_pool;
    static struct sys_elastipool_api foo_api;
    static struct sys_elastipool_config foo_config;
    static struct sys_elastipool_data foo_data;
    static struct foo foo_storage[4];
    static unsigned long foo_bitmap[1];

    sys_elastipool_init(&foo_pool, &foo_api, &foo_config, &foo_data, sizeof(struct foo),
                        __alignof__(struct foo), 4, 4, (uint8_t *)foo_storage, foo_bitmap,
                        NULL, NULL);

Allocating an Object
====================

An object is allocated by calling :c:func:`sys_elastipool_alloc`. The call does not block. It
fails with ``-ENOMEM`` when ``max`` objects are allocated or when the heap is exhausted.

The following code builds on the example above, and allocates an object, then fills it with
zeroes. A warning is printed if an object is not obtained.

.. code-block:: c

    struct foo *foo;

    if (sys_elastipool_alloc(&foo_pool, (void **)&foo) == 0) {
        memset(foo, 0, sizeof(*foo));
        ...
    } else {
        printf("Out of foo objects");
    }

:c:func:`sys_elastipool_alloc_flags` additionally passes flags to the heap allocator of the
pool, for allocators that distinguish between kinds of allocation.

Releasing an Object
===================

An object is released by calling :c:func:`sys_elastipool_free`. The call fails with
``-EINVAL`` when the pointer does not refer to an object that is currently allocated from the
pool.

.. code-block:: c

    struct foo *foo;

    sys_elastipool_alloc(&foo_pool, (void **)&foo);
    ... /* use the object pointed at by foo */
    sys_elastipool_free(&foo_pool, foo);

Every object of a pool can be released at once by calling :c:func:`sys_elastipool_clear`.

Validating a Pointer
====================

:c:func:`sys_elastipool_check` returns 0 when a pointer refers to an object that is currently
allocated from the pool. It may be used to validate a handle received from an untrusted
caller before the object is used.

Suggested Uses
**************

Use an elastipool to allocate objects of one type when a minimum number of them must always
be available and more may be required, depending on the application.

Use a static-only elastipool to let the application choose between static and dynamic
allocation in its configuration, without changes to the code that uses the pool.

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_SYS_ELASTIPOOL`
* :kconfig:option:`CONFIG_SYS_HASH_MAP`
* :kconfig:option:`CONFIG_SYS_HASH_FUNC32`

API Reference
*************

.. doxygengroup:: elastipool_apis
