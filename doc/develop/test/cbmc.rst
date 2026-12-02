.. _cbmc_proofs:

Proofs with CBMC
################

`CBMC <https://www.cprover.org/cbmc/>`_ is a bounded model checker for C. Where a test runs the
code for the inputs the test picks, a CBMC proof checks a property of the code for every input
and every initial state the proof admits. The proofs under :zephyr_file:`tests/formal/cbmc` verify
unmodified kernel source files in the configuration of a regular Zephyr build.

Running the proofs
******************

Install CBMC 6 or later so that ``cbmc`` and ``goto-cc`` are in ``PATH``, then build the ``cbmc``
target of a proof application:

.. code-block:: console

   west build -b native_sim/native/64 tests/formal/cbmc/kernel/sem -t cbmc

Kconfig options given to the build apply to the verified code, for example ``-DCONFIG_POLL=y``.
The target fails if any proof fails; the output of each proof is kept in the ``cbmc`` directory of
the build directory. Proofs are supported on ``native_sim`` targets.

:zephyr_file:`scripts/cbmc/run_proofs.py` is the script behind the target. Its ``--coverage``
option lists the lines of the verified files that no proof reaches.

What a proof covers
*******************

The file under verification is analyzed as the build compiles it, with the compiler flags taken
from the build directory, together with every inline function it uses. Besides the properties the
proof states, CBMC checks that no execution dereferences an invalid pointer, accesses an object
out of bounds, overflows an integer or fails a kernel ``__ASSERT()``.

Functions the file calls but does not define are provided by the kernel model in
:zephyr_file:`tests/formal/cbmc/common`: the interrupt lock, the scheduler entry points
``z_pend_curr()``, ``z_reschedule()``, ``z_sched_ready_locked()`` and ``z_thread_prio_set()``,
the walk over a wait queue, the timeout queue, time points, poll event signaling, the thread
heap and ``memcpy()``. The model checks how these are called and records the calls, so a proof
holds for any implementation of them that behaves as the model does. A proof fails if it reaches a
function that has neither a definition nor a model. The proofs of :zephyr_file:`kernel/poll.c`
verify the signaling of poll events and build the model without it.

Concurrency is not explored. A proof analyzes one call from one context and relies on the lock the
code takes for exclusion; the model replaces the protected state with arbitrary values when the
lock is dropped, which makes a proof fail if the code uses that state afterwards.

Loops are unwound up to the ``UNWIND`` bound of the proof application, and a proof fails if a loop
can run longer. The kernel model therefore limits wait queues to ``CBMC_MAX_WAITERS`` threads.
CBMC cannot tell how often a loop runs when that depends on the state, and unwinds it to the
bound, a loop nested in another one as many times as both bounds allow. ``UNWINDSET`` gives such
loops a bound of their own.

Data sizes are bounded in the same way: the message queue proofs cover messages of up to three
bytes and queues of up to three messages, the pipe proofs buffers and transfers of up to three
bytes, the memory slab proofs slabs of up to three blocks of one or two words, the queue proofs
queues of up to three items, the stack proofs stacks of up to three entries, the mailbox proofs
messages of up to three bytes, the polling proofs objects with up to three events registered and
calls of ``k_poll()`` with up to two events. The solver does not
scale to the product of two arbitrary 32-bit values, so the proofs of ``k_msgq_alloc_init()`` and
``k_mem_slab_init()`` restrict one of the sizes to powers of two and small values.

A call that waits resumes on a state other contexts changed. The pipe proofs cover reads and
writes that wait once: the pass after the wait starts from an arbitrary pipe and an arbitrary
number of bytes already transferred, as the pass after any later wait does. The proofs of
``k_poll()`` let another context signal the events of the caller while it waits, and one of them
whenever the lock is dropped.

Adding proofs
*************

A proof application calls ``zephyr_cbmc_proofs()`` from :zephyr_file:`tests/formal/cbmc/cbmc.cmake`
with the files to verify, the harness sources and the names of the proof functions. Inline
functions of a header are verified through the harness that calls them; the header is named with
``HEADERS``. A proof
function sets up an arbitrary state with ``nondet_*()`` values restricted by
``__CPROVER_assume()``, calls the function under verification and states the expected outcome with
``__CPROVER_assert()``.

Objects the verified code reaches through pointers, such as the threads of a wait queue and the
buffers they wait with, are defined as separate objects and not as elements of one array. CBMC
does not track where in an object a pointer points once it may address two places of it, and
every access through such a pointer then involves the whole object, which makes a proof many
times slower. ``CBMC_WAITERS_DEFINE()`` defines the threads of a wait queue this way.

CBMC also loses track of a pointer that the verified code computes with integer arithmetic, such
as an address rounded to an alignment. A harness then establishes in one proof what the pointer
is, and assigns it from the object in the others.

CBMC 6.11.0 accesses another object, with no check failing, when the verified code dereferences a
pointer it takes from a union member through another pointer, as in ``event->signal->signaled``,
and the first member of the union has a different type. A read then returns an arbitrary value
and a write is lost. Passing the pointer to a function, or copying it to a variable first, is not
affected. ``k_poll()`` reads the state of a poll signal, a message queue and a pipe this way, so
its proofs use events on a semaphore and a queue only.

A kernel object that uses another one is verified against the API of that object and not
together with its code: the harness defines the API functions it calls, records how they are
called and lets them return an arbitrary result. The condition variable proofs treat the mutex
this way, whose behavior the mutex proofs establish, and the kernel heap proofs the heap of the
``sys_heap`` library.

Proofs exist for :ref:`semaphores <semaphores_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/sem`,
for :ref:`mutexes <mutexes_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/mutex`, for
:ref:`message queues <message_queues_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/msgq`, for
:ref:`pipes <pipes_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/pipe`, for
:ref:`events <events>` in :zephyr_file:`tests/formal/cbmc/kernel/event`, for
:ref:`memory slabs <memory_slabs_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/mem_slab`, for
:ref:`queues <queues>` in :zephyr_file:`tests/formal/cbmc/kernel/queue`, for
:ref:`condition variables <condvar>` in :zephyr_file:`tests/formal/cbmc/kernel/condvar`, for
:ref:`stacks <stacks_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/stack`, for
:ref:`timers <timers_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/timer`, for
:ref:`mailboxes <mailboxes_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/mailbox`, without
asynchronous sends, for :ref:`polling <polling_v2>` in
:zephyr_file:`tests/formal/cbmc/kernel/poll`, without triggered work, and for
:ref:`kernel heaps <heap_v2>` in :zephyr_file:`tests/formal/cbmc/kernel/kheap`. The heap
allocator behind a kernel heap has proofs in :zephyr_file:`tests/formal/cbmc/lib/heap`, which run
it on a small heap from its initialization on.

These proofs state which waiting thread is served as the first thread of a wait queue. The proofs
in :zephyr_file:`tests/formal/cbmc/kernel/waitq` establish that this is the highest-priority,
longest-waiting thread when the wait queue is kept as a list.
