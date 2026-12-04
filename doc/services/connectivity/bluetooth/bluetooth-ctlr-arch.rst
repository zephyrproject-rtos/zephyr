.. _bluetooth-ctlr-arch:

LE Controller
#############

Overview
********

.. image:: img/ctlr_overview.png

#. HCI

   * Host Controller Interface, Bluetooth standard
   * Provides Zephyr Bluetooth HCI Driver

#. HAL

   * Hardware Abstraction Layer
   * Vendor Specific, and Zephyr Driver usage

#. Ticker

   * Soft real time radio/resource scheduling

#. LL_SW

   * Software-based Link Layer implementation
   * States and roles, control procedures, packet controller

#. Util

   * Bare metal memory pool management
   * Queues of variable count, lockless usage
   * FIFO of fixed count, lockless usage
   * Mayfly concept based deferred ISR executions


Architecture
************

Execution Overview
==================

.. image:: img/ctlr_exec_overview.png


Architecture Overview
=====================

.. image:: img/ctlr_arch_overview.png


Scheduling
**********

.. image:: img/ctlr_sched.png


Ticker
======

.. image:: img/ctlr_sched_ticker.png


Upper Link Layer and Lower Link Layer
=====================================

.. image:: img/ctlr_sched_ull_lll.png


Scheduling Variants
===================

.. image:: img/ctlr_sched_variant.png


ULL and LLL Timing
==================

.. image:: img/ctlr_sched_ull_lll_timing.png


Event Handling
**************

.. image:: img/ctlr_sched_event_handling.png


Scheduling Closely Spaced Events
================================

.. image:: img/ctlr_sched_msc_close_events.png


Aborting Active Event
=====================

.. image:: img/ctlr_sched_msc_event_abort.png


Cancelling Pending Event
========================

.. image:: img/ctlr_sched_msc_event_cancel.png


Pre-emption of Active Event
===========================

.. image:: img/ctlr_sched_msc_event_preempt.png


Data Flow
*********

Transmit Data Flow
==================

.. image:: img/ctlr_dataflow_tx.png


Receive Data Flow
=================

.. image:: img/ctlr_dataflow_rx.png


Execution Priorities
********************

.. image:: img/ctlr_exec_prio.png

- Event handle (0, 1) < Event preparation (2, 3) < Event/Rx done (4) < Tx
  request (5) < Role management (6) < Host (7).

- LLL is vendor ISR, ULL is Mayfly ISR concept, Host is kernel thread.

Link Layer Control Procedures
*****************************

Following is a brief fly in on the main concepts in the implementation of
control procedures handling in ULL.

Three main execution contexts
=============================

- HCI/LLCP API
   * Miscellaneous procedure initiation API
   * From ull_llcp.c::ull_cp_<proc>() for initiating local procedures
   * Interface with running procedures, local and remote

- lll_prepare context to drive ull_cp_run()
   * LLCP main state machine entry/tick'er
   * From ull_peripheral.c/ull_central.c::ticker_cb via ull_conn_llcp()

- rx_demux context to drive ull_cp_tx_ack() and ull_cp_rx()
   * LLCP tx ack handling and PDU reception
   * From ull_conn.c::ull_conn_rx()
   * Handles passing PDUs into running procedures as well as possibly initiating remote procedures

Data structures and PDU helpers
===============================

- struct llcp_struct
   * Main LLCP data store
   * Defined in ull_conn_types.h and declared as part of struct ll_conn
   * Holds local and remote procedure request queues as well as conn specific LLCP data
   * Basic conn-level abstraction

- struct proc_ctx
   * General procedure context data, contains miscellaneous procedure data and state as well as sys_snode_t for queueing
   * Defined in ull_llcp_internal.h, declared/instantiated through ull_llcp.c::create_procedure()
   * Also holds node references used in tx_ack as well as rx_node retention mechanisms

- struct llcp_mem_pool
   * Mem pool used to implement procedure contexts resource - instantiated in both a local and a remote version
   * Used through ull_llcp.c::create_procedure()

- Miscellaneous pdu gymnastics
   * Encoding and decoding of control pdus done by ull_llcp_pdu.c::llcp_pdu_encode/decode_<PDU>()
   * Miscellaneous pdu validation handled by ull_llcp.c::pdu_validate_<PDU>() via ull_llcp.c::pdu_is_valid()

LLCP local and remote request/procedure state machines
======================================================

- ull_llcp_local.c
   * State machine handling local initiated procedures
   * Naming concept: lr _<...> => local request machine
   * Local procedure queue handling
   * Local run/rx/tx_ack switch

- ull_llcp_remote.c
   * Remote versions of the above
   * Naming concept: rr_<...> => remote request machine
   * Also handling of remote procedure initiation by llcp_rx_new()
   * Miscellaneous procedure collision handling (in rr_st_idle())

- ull_llcp_common/conn_upd/phy/enc/cc/chmu.c
   * Individual procedure implementations (ull_llcp_common.c collects the simpler ones)
   * Naming concept: lp_<...> => local initiated procedure, rp_<...> => remote initiated procedure
   * Handling of procedure flow from init (possibly through instant) to completion and host notification if applicable

Miscellaneous concepts
======================

- Procedure collision handling
   * See BT spec for explanation
   * Basically some procedures can exist in parallel but some can't - for instance only one instant based at a time
   * Spec states rules for how to handle/resolve collisions when they happen

- Termination handling
   * Specific rules apply re. how termination is handled.
   * Since we have resource handling re. procedure contexts and terminate must always be available this is handled as a special case
   * Note also - there are miscellaneous cases where connection termination is triggered on invalid peer behavior

- New remote procedure handling
   * Table new_proc_lut[] maps LLCP PDUs to procedures/roles used in llcp_rr_new()
   * Note - for any given connection, there can only ever be ONE remote procedure in the remote procedure queue

- Miscellaneous minors
   * pause/resume concepts - there are two (see spec for details)
   * procedure execution can be paused by the encryption procedure
   * data TX can be paused by PHY, DLE and ENC procedure
   * RX node retention - ensures no waiting for allocation of RX node when needed for notification


Miscellaneous unit test concepts
================================

- Individual ZTEST unit test for each procedure
   * zephyr/tests/bluetooth/controller/ctrl_<proc>

- Rx node handling is mocked
   * Different configs are handled by separate conf files (see ctrl_conn_update for example)
   * ZTEST(periph_rem_no_param_req, test_conn_update_periph_rem_accept_no_param_req)

- Emulated versions of rx_demux/prepare context used in unit tests - testing ONLY procedure PDU flow
   * event_prepare()/event_done() helpers emulating LLL prepare/done flow
   * lt_rx()/lt_tx() 'lower tester' emulation of rx/tx
   * ut_rx_node() 'upper tester' emulation of notification flow handling
   * Bunch of helpers to generate and parse PDUs, as well as miscellaneous mocked ull_stuff()




Lower Link Layer
****************

LLL implementations with a page of their own:

.. toctree::
   :maxdepth: 1

   bluetooth-ctlr-bsim-lll.rst

LLL Execution
=============

.. image:: img/ctlr_exec_lll.png


LLL Resume
----------

.. image:: img/ctlr_exec_lll_resume_top.png

.. image:: img/ctlr_exec_lll_resume_bottom.png

Advertising PDU Double Buffer
=============================

The advertising roles let the Host update the advertising data, scan response data and periodic
advertising data while the advertising set is enabled. The Upper Link Layer (ULL) writes the new
PDUs in thread context while the Lower Link Layer (LLL) transmits the current PDUs in ISR context.
To let both work at the same time without locks, each advertising PDU is double buffered. The
implementation is in :zephyr_file:`subsys/bluetooth/controller/ll_sw/nordic/lll/lll_adv_pdu.h`,
:zephyr_file:`subsys/bluetooth/controller/ll_sw/nordic/lll/lll_adv_internal.h` and
:zephyr_file:`subsys/bluetooth/controller/ll_sw/nordic/lll/lll_adv.c`.

The design has a single producer and a single consumer per double buffer:

* ULL is the producer. It writes a new PDU into the slot not in use by LLL and then commits it.
* LLL is the consumer. At the prepare of each advertising event it switches to the latest
  committed PDU and returns the stale PDU buffers to ULL.
* ULL only writes the ``last`` index and LLL only writes the ``first`` index, hence no locking
  is needed between the execution contexts.

Data Structures
---------------

``struct lll_adv_pdu``, declared in
:zephyr_file:`subsys/bluetooth/controller/ll_sw/nordic/lll/lll_adv_types.h`, holds the double
buffer:

``first``
  Index of the PDU in use by LLL. Written by LLL when it switches to a new PDU. Declared
  ``volatile`` as ULL reads it while LLL can change it.

``last``
  Index of the PDU last committed by ULL. Written by ULL only.

``pdu[DOUBLE_BUFFER_SIZE]``
  Pointers to the two PDU buffers. ``DOUBLE_BUFFER_SIZE`` is 2. A ``NULL`` pointer means no
  buffer is assigned to the slot.

``extra_data[DOUBLE_BUFFER_SIZE]``
  Pointers to configuration that has to change in sync with the PDU, for example the Constant
  Tone Extension (CTE) transmit configuration and the CTEInfo field of ``AUX_SYNC_IND`` PDUs.
  Present only with :kconfig:option:`CONFIG_BT_CTLR_ADV_EXT_PDU_EXTRA_DATA_MEMORY`.

When ``first`` equals ``last`` no update is pending and LLL uses ``pdu[first]``. When they differ,
``pdu[last]`` holds a committed update that LLL has not yet switched to.

The double buffer is embedded in the LLL contexts of the advertising roles:

* ``struct lll_adv``: ``adv_data`` for the primary channel PDU and ``scan_rsp`` for the scan
  response PDU.
* ``struct lll_adv_aux``: ``data`` for the auxiliary PDU (``AUX_ADV_IND``) of extended
  advertising.
* ``struct lll_adv_sync``: ``data`` for the periodic advertising PDU (``AUX_SYNC_IND``).

The PDU buffers come from a static pool, ``mem_pdu``, shared by all advertising sets. Each buffer
is ``PDU_ADV_MEM_SIZE`` bytes. With :kconfig:option:`CONFIG_BT_CTLR_ADV_PDU_LINK`, required for
advertising data trains (``AUX_CHAIN_IND``), each buffer also has a trailing pointer to the next
PDU of the chain, accessed with ``PDU_ADV_NEXT_PTR()``. The number of buffers in the pool depends
on the number of advertising sets, auxiliary sets, periodic advertising sets, the maximum number
of chained fragments and :kconfig:option:`CONFIG_BT_CTLR_ADV_DATA_BUF_MAX`.

Stale PDU buffers are returned from LLL to ULL through the ``pdu_free`` memory FIFO, and the
``sem_pdu_free`` semaphore wakes up a thread waiting for a free buffer. Extra data buffers have
their own pool, ``mem_extra_data``, return FIFO, ``extra_data_free``, and semaphore,
``sem_extra_data_free``.

.. mermaid::
   :caption: Advertising PDU double buffer data structures
   :alt: The LLL contexts of legacy, auxiliary and periodic advertising each contain one or two
         lll_adv_pdu double buffers. Each double buffer has the first and last indices and two
         slots that point to PDU buffers from the mem_pdu pool. A PDU buffer can link to the next
         PDU of a chain. Stale PDU buffers are returned by LLL through the pdu_free FIFO.

   flowchart LR
     subgraph ctx["LLL contexts"]
       adv["struct lll_adv<br/>adv_data, scan_rsp"]
       aux["struct lll_adv_aux<br/>data"]
       sync["struct lll_adv_sync<br/>data"]
     end

     subgraph dbuf["struct lll_adv_pdu"]
       idx["first (LLL writes)<br/>last (ULL writes)"]
       slot0["pdu[0]"]
       slot1["pdu[1]"]
       ed["extra_data[0], extra_data[1]"]
     end

     subgraph pool["mem_pdu pool"]
       pdu_a["PDU buffer"]
       pdu_b["PDU buffer"]
       pdu_c["Chained PDU buffer"]
     end

     fifo[("pdu_free FIFO")]
     ed_pool["mem_extra_data pool"]

     adv --> dbuf
     aux --> dbuf
     sync --> dbuf
     slot0 --> pdu_a
     slot1 --> pdu_b
     pdu_b -- "PDU_ADV_NEXT_PTR" --> pdu_c
     ed --> ed_pool
     fifo -. "stale buffers reused by ULL" .-> dbuf

Interfaces
----------

The interfaces are inline functions and functions in
:zephyr_file:`subsys/bluetooth/controller/ll_sw/nordic/lll/lll_adv_pdu.h`, for use by ULL, and in
:zephyr_file:`subsys/bluetooth/controller/ll_sw/nordic/lll/lll_adv_internal.h`, for use by LLL.
The generic functions take a ``struct lll_adv_pdu``. Wrappers named after the PDU they access
(``lll_adv_data_*``, ``lll_adv_scan_rsp_*``, ``lll_adv_aux_data_*`` and ``lll_adv_sync_data_*``)
take the LLL context instead.

.. list-table:: Advertising PDU double buffer interfaces
   :header-rows: 1
   :widths: 35 15 50

   * - Function
     - Context
     - Description
   * - ``lll_adv_data_init()``
     - ULL
     - Acquire the initial PDU buffer from the pool into slot 0.
   * - ``lll_adv_data_reset()``
     - ULL
     - Reset the indices and the other slots on HCI reset, before ``lll_adv_data_init()``.
   * - ``lll_adv_pdu_alloc()``
     - ULL
     - Return the PDU buffer to write the next update into and its slot index. Repeated calls
       before the commit return the same slot.
   * - ``lll_adv_pdu_and_extra_data_alloc()``
     - ULL
     - Same as ``lll_adv_pdu_alloc()`` and also allocate or free the extra data of the slot.
   * - ``lll_adv_pdu_alloc_pdu_adv()``
     - ULL
     - Allocate a single PDU buffer, used for the slot and for chained PDUs.
   * - ``lll_adv_pdu_enqueue()``
     - ULL
     - Commit the slot written after ``lll_adv_pdu_alloc()`` by setting ``last``.
   * - ``*_peek()``
     - ULL
     - Return ``pdu[last]``, the PDU last committed by ULL.
   * - ``lll_adv_pdu_latest_peek()``
     - ULL
     - Return the PDU LLL uses at its next event, without switching to it.
   * - ``*_curr_get()``
     - LLL
     - Return ``pdu[first]``, the PDU in use by LLL.
   * - ``lll_adv_pdu_latest_get()``
     - LLL
     - Switch to the latest committed PDU if an update is pending, return the stale PDU and its
       chain to ULL and report the switch in ``is_modified``.
   * - ``lll_adv_pdu_and_extra_data_latest_get()``
     - LLL
     - Same as ``lll_adv_pdu_latest_get()`` and also switch and return the extra data.
   * - ``lll_adv_data_dequeue()``
     - ULL
     - Release ``pdu[first]`` and switch to the pending update, when LLL is not using the set.
   * - ``lll_adv_data_release()``, ``lll_adv_and_extra_data_release()``
     - ULL
     - Release the buffers of both slots to the pool, when LLL is not using the set.
   * - ``lll_adv_pdu_linked_next_get()``, ``lll_adv_pdu_linked_last_get()``,
       ``lll_adv_pdu_linked_append()``, ``lll_adv_pdu_linked_append_end()``
     - ULL, LLL
     - Traverse and build PDU chains.
   * - ``lll_adv_pdu_linked_release_all()``
     - ULL
     - Release a PDU and all PDUs linked to it to the pool.

Dependencies
------------

The double buffer uses the following bare metal utilities and kernel services:

* :zephyr_file:`subsys/bluetooth/controller/util/mem.h`: ``mem_init()``, ``mem_acquire()`` and
  ``mem_release()`` manage the PDU and extra data pools.
* :zephyr_file:`subsys/bluetooth/controller/util/mfifo.h`: the lock-less ``pdu_free`` and
  ``extra_data_free`` FIFOs return the stale buffers from LLL to ULL.
* ``k_sem``: ``sem_pdu_free`` and ``sem_extra_data_free`` block ULL until LLL returns a buffer
  when the pool is exhausted, for at most ``PDU_FREE_TIMEOUT``.
* :zephyr_file:`subsys/bluetooth/controller/util/mayfly.h`: with
  :kconfig:option:`CONFIG_BT_CTLR_ZLI` LLL runs in a zero latency interrupt that cannot call
  kernel services, so the semaphore is given from the ULL high context through a mayfly.
* ``cpu_dmb()``: orders the memory accesses of ULL when it races with LLL switching the buffer.

.. mermaid::
   :caption: Advertising PDU double buffer dependencies
   :alt: ULL advertising code calls the interfaces in lll_adv_pdu.h and LLL advertising code calls
         the interfaces in lll_adv_internal.h. Both are implemented in lll_adv.c, which uses the
         mem pools, the mfifo, kernel semaphores, mayfly and cpu_dmb.

   flowchart TD
     ull["ULL: ull_adv.c, ull_adv_aux.c, ull_adv_sync.c, ull_adv_iso.c"]
     lll["LLL: lll_adv.c, lll_adv_aux.c, lll_adv_sync.c"]
     api_ull["lll_adv_pdu.h"]
     api_lll["lll_adv_internal.h"]
     impl["lll_adv.c"]
     mem["util/mem.h<br/>PDU and extra data pools"]
     mfifo["util/mfifo.h<br/>pdu_free, extra_data_free"]
     sem["k_sem<br/>sem_pdu_free, sem_extra_data_free"]
     mayfly["util/mayfly.h<br/>CONFIG_BT_CTLR_ZLI"]
     dmb["cpu_dmb()"]

     ull --> api_ull
     lll --> api_ull
     lll --> api_lll
     api_ull --> impl
     api_lll --> impl
     impl --> mem
     impl --> mfifo
     impl --> sem
     impl --> mayfly
     impl --> dmb

Data Flow
---------

An update of an advertising PDU, for example on the HCI LE Set Advertising Data command, follows
these steps:

#. ULL calls ``lll_adv_data_peek()`` to read the fields to keep from the latest committed PDU.
#. ULL calls ``lll_adv_data_alloc()`` to get a PDU buffer in the slot not in use by LLL. If the
   slot has no buffer, one is taken from the ``pdu_free`` FIFO, else from the ``mem_pdu`` pool,
   else ULL waits on ``sem_pdu_free`` for LLL to return one.
#. ULL writes the new PDU, and appends chained PDUs if needed.
#. ULL calls ``lll_adv_data_enqueue()`` to commit the PDU by setting ``last`` to its slot index.
#. At the prepare of the next advertising event LLL calls ``lll_adv_data_latest_get()``. If
   ``first`` differs from ``last``, LLL enqueues the stale PDU and its chain into the
   ``pdu_free`` FIFO, gives ``sem_pdu_free``, sets the stale slot to ``NULL`` and advances
   ``first``. If the FIFO is full, the PDUs not returned stay in the stale slot and are reused by
   ULL.
#. LLL transmits ``pdu[first]`` and uses ``*_curr_get()`` for the rest of the event.

.. mermaid::
   :caption: Advertising PDU update sequence
   :alt: The thread calls ULL to set advertising data. ULL peeks the latest PDU, allocates the
         free slot, takes a buffer from the pdu_free FIFO or the pool, writes the PDU and commits
         it by setting last. At the next event prepare LLL gets the latest PDU, enqueues the
         stale buffer into the pdu_free FIFO, gives the semaphore, advances first and transmits
         the new PDU.

   sequenceDiagram
     participant HCI as HCI (thread)
     participant ULL as ULL (thread)
     participant DB as lll_adv_pdu
     participant FIFO as pdu_free FIFO and mem_pdu pool
     participant LLL as LLL (ISR)

     HCI->>ULL: ll_adv_data_set()
     ULL->>DB: lll_adv_data_peek()
     DB-->>ULL: pdu[last]
     ULL->>DB: lll_adv_data_alloc()
     alt slot has no buffer
       DB->>FIFO: lll_adv_pdu_alloc_pdu_adv()
       FIFO-->>DB: free PDU buffer
     end
     DB-->>ULL: PDU buffer and idx
     ULL->>ULL: write PDU
     ULL->>DB: lll_adv_data_enqueue(idx), last = idx
     Note over LLL: prepare of next advertising event
     LLL->>DB: lll_adv_data_latest_get()
     alt first != last
       DB->>FIFO: enqueue stale pdu[first] and its chain
       DB->>ULL: give sem_pdu_free
       DB->>DB: pdu[first] = NULL, first = last
     end
     DB-->>LLL: pdu[first]
     LLL->>LLL: radio_pkt_tx_set()

ULL can update a PDU again before LLL has switched to the previous update. In that case
``lll_adv_pdu_alloc()`` withdraws the pending update by setting ``last`` back to ``first``,
executes a data memory barrier and reads ``first`` again:

* If ``first`` has not changed, LLL has not switched and will not switch to the withdrawn
  update. ULL reuses the slot and buffer of the withdrawn update.
* If ``first`` has changed, LLL switched to the pending update just before it was withdrawn.
  ULL restores ``last`` and uses the other slot, which LLL has just released.

In both cases ULL never writes the slot indexed by ``first``, and LLL switches only to a fully
written PDU, as ``last`` is set by ULL only after the PDU is written.

.. mermaid::
   :caption: Advertising PDU double buffer states
   :alt: In the idle state first equals last. Allocation by ULL leads to the writing state.
         Enqueue by ULL leads to the pending state, where first differs from last. LLL getting
         the latest PDU returns to the idle state. Allocation by ULL in the pending state
         withdraws the update and returns to the writing state.

   stateDiagram-v2
     direction LR
     idle: Idle, first == last
     writing: ULL writing, slot other than first
     pending: Update pending, first != last

     [*] --> idle: lll_adv_data_init()
     idle --> writing: lll_adv_pdu_alloc()
     writing --> pending: lll_adv_pdu_enqueue()
     pending --> idle: lll_adv_pdu_latest_get() in LLL
     pending --> writing: lll_adv_pdu_alloc(), update withdrawn

With :kconfig:option:`CONFIG_BT_CTLR_ADV_EXT_PDU_EXTRA_DATA_MEMORY` the extra data follows the
same flow, using ``lll_adv_pdu_and_extra_data_alloc()`` in ULL and
``lll_adv_pdu_and_extra_data_latest_get()`` in LLL. LLL switches the PDU and the extra data
together. If a return FIFO has no free element, the function returns ``NULL`` instead of a PDU.


Bare metal utilities
********************

Memory FIFO and Memory Queue
============================

.. image:: img/ctlr_mfifo_memq.png

Mayfly
======

.. image:: img/ctlr_mayfly.png


* Mayfly are multi-instance scalable ISR execution contexts
* What a Work is to a Thread, Mayfly is to an ISR
* List of functions executing in ISRs
* Execution priorities map to IRQ priorities
* Facilitate cross execution context scheduling
* Race-to-idle execution
* Lock-less, bare metal

Legacy Controller
*****************

.. image:: img/ctlr_legacy.png

Bluetooth Low Energy Controller - Vendor Specific Details
*********************************************************

Hardware Requirements
=====================

Nordic Semiconductor
--------------------

The Nordic Semiconductor Bluetooth Low Energy Controller implementation
requires the following hardware peripherals.

.. list-table:: SoC Peripheral Use
   :header-rows: 1
   :widths: 15 15 15 10 50

   * - Resource
     - nRF Peripheral
     - # instances
     - Zephyr Driver Accessible
     - Description
   * - Clock
     - NRF_CLOCK
     - 1
     - Yes
     - * A Low Frequency Clock (LFCLOCK) or sleep clock, for low power
         consumption between Bluetooth radio events
       * A High Frequency Clock (HFCLOCK) or active clock, for high precision
         packet timing and software based transceiver state switching with
         inter-frame space (tIFS) timing inside Bluetooth radio events
   * - RTC [a]_
     - NRF_RTC0
     - 1
     - **No**
     - * Uses 2 capture/compare registers
   * - Timer
     - NRF_TIMER0 or NRF_TIMER4 [1]_, and NRF_TIMER1 [0]_
     - 2 or 1 [1]_
     - **No**
     - * 2 instances, one each for packet timing and tIFS software switching,
         respectively
       * 7 capture/compare registers (3 mandatory, 1 optional for ISR profiling,
         4 for single timer tIFS switching) on first instance
       * 4 capture/compare registers for second instance, if single tIFS timer
         is not used.
   * - PPI [b]_
     - NRF_PPI
     - 21 channels (20 [2]_), and 2 channel groups [3]_
     - Yes [4]_
     - * Used for radio mode switching to achieve tIFS timings, for PA/LNA
         control
   * - DPPI [c]_
     - NRF_DPPI
     -  20 channels, and 2 channel groups [3]_
     - Yes [4]_
     - * Used for radio mode switching to achieve tIFS timings, for PA/LNA
         control
   * - SWI [d]_
     - NRF_SWI4 and NRF_SWI5, or NRF_SWI2 and NRF_SWI3 [5]_
     - 2
     - **No**
     - * 2 instances, for Lower Link Layer and Upper Link Layer Low priority
         execution context
   * - Radio
     - NRF_RADIO
     - 1
     - **No**
     - * 2.4 GHz radio transceiver with multiple radio standards such as 1 Mbps,
         2 Mbps and Coded PHY S2/S8 Long Range Bluetooth Low Energy technology
   * - RNG [e]_
     - NRF_RNG
     - 1
     - Yes
     -
   * - ECB [f]_
     - NRF_ECB
     - 1
     - **No**
     -
   * - CBC-CCM [g]_
     - NRF_CCM
     - 1
     - **No**
     -
   * - AAR [h]_
     - NRF_AAR
     - 1
     - **No**
     -
   * - GPIO [i]_
     - NRF_GPIO
     - 2 GPIO pins for PA and LNA, 1 each
     - Yes
     - * Additionally, 10 Debug GPIO pins (optional)
   * - GPIOTE [j]_
     - NRF_GPIOTE
     - 1
     - Yes
     - * Used for PA/LNA
   * - TEMP [k]_
     - NRF_TEMP
     - 1
     - Yes
     - * For RC sourced LFCLOCK calibration
   * - UART [l]_
     - NRF_UART0
     - 1
     - Yes
     - * For HCI interface in Controller only builds
   * - IPC [m]_
     - NRF_IPC [5]_
     - 1
     - Yes
     - * For HCI interface in Controller only builds


.. [a] Real Time Counter (RTC)
.. [b] Programmable Peripheral Interconnect (PPI)
.. [c] Distributed Programmable Peripheral Interconnect (DPPI)
.. [d] Software Interrupt (SWI)
.. [e] Random Number Generator (RNG)
.. [f] AES Electronic Codebook Mode Encryption (ECB)
.. [g] Cipher Block Chaining (CBC) - Message Authentication Code with Counter
       Mode encryption (CCM)
.. [h] Accelerated Address Resolver (AAR)
.. [i] General Purpose Input Output (GPIO)
.. [j] GPIO tasks and events (GPIOTE)
.. [k] Temperature sensor (TEMP)
.. [l] Universal Asynchronous Receiver Transmitter (UART)
.. [m] Interprocess Communication peripheral (IPC)


.. [0] :kconfig:option:`CONFIG_BT_CTLR_TIFS_HW` ``=n``
.. [1] :kconfig:option:`CONFIG_BT_CTLR_SW_SWITCH_SINGLE_TIMER` ``=y``
.. [2] When not using pre-defined PPI channels
.. [3] For software-based tIFS switching
.. [4] Drivers that use nRFx interfaces
.. [5] For nRF53x Series
