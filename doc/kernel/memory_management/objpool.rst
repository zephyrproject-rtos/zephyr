.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. _sys_objpool_api:

Object Pools
############

An object pool hands out objects of one type from a bounded set. It replaces an array of
structures with an "in use" member and the code to find a free entry in it. The pool
tracks the allocated objects itself, so it can iterate over them and give each an index.

The objects are stored in one of two ways, chosen where the pool is defined:

* In a static array, reserved at build time.
* On the system heap. Only a table of pointers is reserved and an object takes memory
  while it is allocated. Allocation also fails when the heap is exhausted.

The API is the same for both.

Usage
*****

Enable :kconfig:option:`CONFIG_SYS_OBJPOOL`.

.. code-block:: c

   #include <zephyr/sys/objpool.h>

   struct session {
           int id;
           struct k_work work;
   };

   SYS_OBJPOOL_DEFINE_STATIC(sessions, struct session, 4);

   struct session *session_open(int id)
   {
           struct session *session = sys_objpool_zalloc(&sessions);

           if (session == NULL) {
                   return NULL;
           }

           session->id = id;
           k_work_init(&session->work, session_work_handler);

           return session;
   }

   void session_close(struct session *session)
   {
           sys_objpool_free(&sessions, session);
   }

   struct session *session_find(int id)
   {
           struct session *session;

           SYS_OBJPOOL_FOR_EACH(&sessions, session) {
                   if (session->id == id) {
                           break;
                   }
           }

           return session;
   }

:c:func:`sys_objpool_zalloc` returns a zero-filled object. Initialize what is not valid
when zero, such as an embedded kernel object, after each allocation.
:c:func:`sys_objpool_alloc` leaves the contents of the object undefined, for code that
initializes all of it.

:c:func:`sys_objpool_index` and :c:func:`sys_objpool_from_index` convert between an
allocated object and its index, which can serve as a handle or index an array with
additional data per object. :c:func:`sys_objpool_is_allocated` validates a pointer of
unknown origin.

A reference counted object embeds a :c:struct:`sys_ref` and frees itself to the pool
in its release handler.

A pool per structure instance
*****************************

:c:macro:`SYS_OBJPOOL_MEMBER` declares a pool as a member of a structure, for objects that
belong to an instance of it. It is backed by an array inside the member, which has to
start zero-filled, and :c:macro:`SYS_OBJPOOL_OF` gives the pool to operate on:

.. code-block:: c

   struct connection {
           SYS_OBJPOOL_MEMBER(channels, struct channel, 4);
   };

   struct channel *channel_open(struct connection *conn)
   {
           return sys_objpool_alloc(SYS_OBJPOOL_OF(&conn->channels));
   }

Choosing the backing
********************

:c:macro:`SYS_OBJPOOL_DEFINE` uses a static array. :c:macro:`SYS_OBJPOOL_DEFINE_BACKING`
takes the backing as an argument: 1 for the system heap, 0 for a static array, or
``IS_ENABLED()`` of an option.

.. code-block:: c

   /* Heap backed, at most 16 sessions */
   SYS_OBJPOOL_DEFINE_STATIC_BACKING(sessions, struct session, 16, 1);

To leave the number of objects and the backing to the user, source the Kconfig template
once per pool and define the pool with :c:macro:`SYS_OBJPOOL_DEFINE_CONFIGURABLE`, passing
it the value of ``objpool``:

.. code-block:: kconfig

   config FOO
           bool "Foo"
           select SYS_OBJPOOL

   if FOO

   objpool = FOO_SESSIONS
   objpool-str = foo sessions
   objpool-count = 4
   source "lib/utils/Kconfig.template.objpool"

   endif # FOO

.. code-block:: c

   SYS_OBJPOOL_DEFINE_STATIC_CONFIGURABLE(sessions, struct session, FOO_SESSIONS);

This creates the option ``FOO_SESSIONS_OBJPOOL_COUNT``, defaulting to ``objpool-count``,
and a choice between ``FOO_SESSIONS_OBJPOOL_STATIC`` and ``FOO_SESSIONS_OBJPOOL_HEAP``.
:kconfig:option:`CONFIG_SYS_OBJPOOL_PREFER_HEAP` changes the default of all pools from a
static array to the system heap.

To narrow the range of the number of objects or to add a help text, define the option
before sourcing the template:

.. code-block:: kconfig

   config FOO_SESSIONS_OBJPOOL_COUNT
           range 1 255
           help
             Maximum number of sessions that can be open at a time.

A heap backed pool needs room on the system heap for the objects in use, each with a small
header. Request it with a ``HEAP_MEM_POOL_ADD_SIZE_`` option, see :ref:`heap_v2`:

.. code-block:: kconfig

   config HEAP_MEM_POOL_ADD_SIZE_FOO_SESSIONS
           int
           default 1024 if FOO_SESSIONS_OBJPOOL_HEAP
           default 0

The heap backing costs memory of its own: a pointer per object of the pool, whether it is
allocated or not, and three pointers of bookkeeping per allocated object, rounded up to a
multiple of 8 bytes. On a 32-bit target, an allocated object of 16 bytes takes 36 bytes
where the static array takes 16.

The heap backing therefore only saves memory for a pool that is mostly empty, and less so
the smaller its objects are. With objects of 16 bytes it does up to about 40% of the pool
in use, with 64 bytes up to about 80%. A pool of objects no larger than a pointer never
gains from it: use a static array for those and do not offer the choice.

Kernel objects and user mode
****************************

With :kconfig:option:`CONFIG_USERSPACE`, system calls only accept kernel objects known
from the build, which objects on the heap are not. Use a static array for a type that is
or contains a kernel object that user threads operate on, such as a socket object.

Concurrency
***********

Allocating and freeing take no lock and can be done from any context, including interrupt
handlers.

The pool does not protect the objects. Code that looks an object up and then uses it, or
that searches before allocating, serializes that against the contexts allocating and
freeing. That includes iteration that accesses the objects: an object that another
context allocates can be visited before it is initialized, and one that it frees after it
is freed.

Allocation does not block. Use a :ref:`memory slab <memory_slabs_v2>` when that is needed.

API Reference
*************

.. doxygengroup:: sys_objpool
