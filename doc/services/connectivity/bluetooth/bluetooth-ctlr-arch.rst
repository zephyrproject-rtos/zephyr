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


Ticker Collision Resolution
---------------------------

Overlapping ticker reservations are resolved by fairness, not by static priority. A ticker node
that is skipped accumulates laziness, and the older request, i.e. the node with the larger age,
is not displaced by a younger one. Static priority is suitable only when all contenders complete
within their deadline, e.g. four 10 ms activities in a 100 ms period. When the demand equals the
deadline window, e.g. four 10 ms activities in a 10 ms period, round robin and oldest request
first is used.

The following roles and states are arbitrated by fairness alone:

.. list-table::
   :header-rows: 1
   :widths: 25 35 40

   * - Role / state
     - What arbitrates
     - Why it is enough
   * - Legacy and extended advertising
     - Must-expire, random advertising delay, slot window
     - Has slack, skipping accumulates laziness
   * - Auxiliary and periodic advertising
     - Slot window, drift in window
     - Can be moved within its window
   * - Scanning and auxiliary scanning
     - Slot window, force only when the scan duration is reloaded
     - Best effort
   * - ACL Central and Peripheral in normal state
     - Laziness, Peripheral latency, must-expire
     - Supervision timeout gives many intervals of slack
   * - Periodic sync
     - Ousting of previous events, jitter in window
     - Uses only the events it needs, other events fall back to fairness
   * - BIG sync
     - Ousting of previous events, jitter in window, deadline in window, resume ticker per
       selected BIS
     - One repetition of each selected BIS is reserved, other repetitions are in the window
   * - BIG broadcast
     - Jitter in window, deadline in window, resume ticker per BIS
     - One repetition of each BIS is reserved, other repetitions are in the window
   * - Channel Sounding
     - No reserved time, LLL abort check
     - Does not compete in collision resolution

Precedence that is needed close to a deadline is derived from the time left, by forcing the
ticker expiry, not from a static priority:

* ACL close to supervision timeout, before connection establishment, or with a pending instant.
* Peripheral, periodic sync and BIG sync that are skipped repeatedly or close to their timeout.

The CIG and CIS resume tickers use the whole ISO interval within the flush timeout. The BIG
broadcast and BIG sync tickers, and their resume tickers, reserve one repetition of each BIS, or
of each selected BIS, the remaining repetitions are in their slot window. These tickers mark
their reservation as a deadline in their slot window: the reservation neither yields to nor is
displaced by an overlapping ticker without slot window, unless that ticker is forced. A deadline
reservation that cannot be placed after an overlapping ticker with slot window is not skipped
when that ticker fits after it within its own slot window, i.e. the earliest deadline is served
first. Static ticker priorities for the CIG are only used when
:kconfig:option:`CONFIG_BT_TICKER_PRIORITY_SET` is enabled, which is disabled by default.

A preempted BIG event, broadcast or sync, is resumed at the next subevent. Its deadline is the
last repetition of a BIS, in sequential packing, that has not been transmitted or received yet in
the BIG event. The resume after a preempting event is dated at the end of the reserved time of the
preempting event, and the deadline is reached when the resume would start after the deadline.
The Lower Link Layer decides on a preempting event that is not a BIG event as follows:

.. list-table::
   :header-rows: 1
   :widths: 40 30 30

   * - Condition
     - BIG broadcast
     - BIG sync
   * - Preempting event is scanning
     - Continue, scanning is deferred
     - Continue, scanning is deferred
   * - No payload remains to be received
     - Not applicable
     - Yield, resume when idle
   * - Preempting event ends before the next subevent
     - Not applicable
     - Yield, resume in the gap
   * - Deadline reached and the preempting event is not forced
     - Continue, preempting event is cancelled
     - Continue, preempting event is cancelled
   * - Otherwise
     - Yield, resume at the end of the preempting event
     - Yield, resume at the end of the preempting event

A connection or a periodic sync event is forced when it is close to its supervision timeout.
Between BIG events the event with the earliest deadline continues, and on equal deadlines the
older event continues. When a resume ticker of a BIS expires while the yielded BIG event waits in
the prepare pipeline, the BIG event is prepared at the reserved time of that BIS and preempts the
event using the radio. When the BIG event yields after the reserved time of a BIS, it is prepared
to preempt at the end of the preempting event. Interleaved packing has no deadline, its BIG event
yields to the preempting event and is resumed when idle.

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


Radio Coexistence
*****************

nRF71 Coexistence Controller Client
===================================

On nRF71 Series SoCs the 2.4 GHz antenna and the LNA are shared between the Bluetooth radio and
Wi-Fi. The Coexistence Controller (COEXC) arbitrates between its clients. The Bluetooth radio is
its RX and its TX client, each with a request and a release Interprocessor Communication
Transceiver (IPCT) channel. Sending on the request channel requests the radio. COEXC grants the
radio with a receive event on the request channel and revokes it with a receive event on the
release channel. Sending on the release channel releases the radio.

The Controller side, :kconfig:option:`CONFIG_BT_CTLR_COEX_NRF71`, is in
``subsys/bluetooth/controller/coex/coex_nrf71.c`` and only accesses the COEXC and IPCT registers.
The glue to the Wi-Fi coexistence driver, ``nrf71_sr_coex_bt_ctlr.c``, is in the ``nrf71_wifi``
module. It registers the Controller as the short-range driver of the Wi-Fi coexistence driver, and
passes on the enable and the priority ranges.

The radio is requested for both clients when a radio event is prepared, and released when the
event is done, both in LLL context. The radio does not wait for the grant. The antenna switch
follows the grant only when its select pin is controlled by the antenna switch controller
(ANTSWC), otherwise it stays at the radio selected at boot by
:kconfig:option:`CONFIG_SOC_SERIES_NRF71_ANTSW_DEFAULT_BLE` or
:kconfig:option:`CONFIG_SOC_SERIES_NRF71_ANTSW_DEFAULT_WIFI`. A radio event that is not granted,
or is revoked, loses its packets as it would to interference, unless its role checks the grant
and the revoke in its radio
ISR, as the BIG and scan events do. The outcome of each request is counted, and is logged by the
glue every :kconfig:option:`CONFIG_NRF71_SR_COEX_BT_CTLR_STATS_INTERVAL` seconds.

.. list-table:: Execution contexts
   :header-rows: 1
   :widths: 30 15 55

   * - Context
     - Priority
     - Role in coexistence
   * - Boot, ``SYS_INIT`` (thread)
     - \-
     - Controller client sets up its IPCT channels. Glue registers the Controller callbacks and
       enables the client. Wi-Fi coexistence driver configures COEXC.
   * - ``nrf71_coex_cm`` workqueue (thread)
     - thread
     - When the Wi-Fi interface is up, sends the priority ranges to the Wi-Fi core and passes
       the short-range ranges to the Controller.
   * - System workqueue (thread)
     - thread
     - Glue reads and logs the Controller client statistics.
   * - ULL_HIGH (``GRTC_1`` IRQ)
     - 1
     - Ticker expiry, enqueues the radio event prepare to LLL using a Mayfly.
   * - LLL (``SWI02`` IRQ)
     - 0
     - ``lll_prepare_resolve()`` requests the radio before calling the role's ``prepare_cb()``.
       A BIG event raises its request to the critical priority, with
       :kconfig:option:`CONFIG_BT_CTLR_COEX_NRF71_CRITICAL`.
   * - Radio ISR (``RADIO_0`` IRQ)
     - 0
     - A BIG event lowers its request below the Wi-Fi priorities, and resumes at a later subevent
       after a revoke or a late grant. A scan event releases a revoked radio. ``lll_done()``
       releases the radio when the event is done or aborted.
   * - COEXC and Wi-Fi core
     - hardware
     - Arbitrates, grants or revokes the radio over IPCT. Switches the antenna with ANTSWC
       when ANTSWC controls the antenna switch select pin.

.. mermaid::

   sequenceDiagram
       autonumber
       participant SI as SYS_INIT (boot thread)
       participant WQ as nrf71_coex_cm workqueue
       participant GL as Glue (nrf71_wifi module)
       participant CX as coex_nrf71 (Controller)
       participant ULL as ULL_HIGH (GRTC_1, prio 1)
       participant LLL as LLL (SWI02, prio 0)
       participant RIS as Radio ISR (RADIO_0, prio 0)
       participant HW as COEXC + IPCT
       participant WF as Wi-Fi core

       Note over SI,WF: Boot
       SI->>CX: coex_nrf71_init(), POST_KERNEL
       CX->>HW: IPCT receive-to-flush shorts, flush the 4 channels
       SI->>GL: sr_coex_bt_ctlr_init(), POST_KERNEL
       GL->>GL: nrf71_sr_coex_sr_register({enable, set_priority})
       GL->>CX: power_notify(POWERED_UP_READY): coex_nrf71_prio_set(default ranges)
       GL->>CX: coex_nrf71_enable(true)
       CX->>HW: select the shared LNA, client enabled
       SI->>HW: nrf71_sr_coex_sys_init(), APPLICATION: CCMALLOW, CCCONF, TURNAROUND

       Note over WQ,WF: Wi-Fi interface admin up
       WQ->>WF: coex_cm_set_priority_ranges() over IPC
       WQ->>GL: set_priority(rx, tx, rx_critical, tx_critical, level)
       GL->>CX: coex_nrf71_prio_set(resolved PTI values)
       WQ->>WF: user parameters, coexistence parameters, enable

       loop Every radio event (advertising, ACL, BIG, scanning)
           ULL->>LLL: ticker expiry, Mayfly to lll_prepare_resolve()
           LLL->>CX: coex_nrf71_request()
           alt Resumed event, radio not revoked
               CX-->>LLL: already requested, nothing sent
           else New event, or radio revoked
               CX->>HW: clear IPCT events, CCCONF PRIORITY of the RX and TX clients
               CX->>HW: IPCT send RX REQUEST, TX REQUEST
           end
           LLL->>LLL: prepare_cb(), radio and timer setup
           opt BIG event, CONFIG_BT_CTLR_COEX_NRF71_CRITICAL, payloads not yet sent
               LLL->>CX: coex_nrf71_critical()
               CX->>HW: CCCONF PRIORITY of the critical range
           end
           HW-->>WF: arbitration against the Wi-Fi clients
           HW-->>HW: GRANT on the request channels
           opt Higher priority Wi-Fi activity
               HW-->>HW: REVOKE on the release channels
           end
           opt BIG event, CONFIG_BT_CTLR_COEX_NRF71_BIG_YIELD, payloads sent the configured count
               RIS->>CX: coex_nrf71_yield()
               CX->>HW: CCCONF PRIORITY below the Wi-Fi priorities
           end
           opt BIG event, CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER, revoked or granted late
               RIS->>CX: coex_nrf71_is_revoked(), coex_nrf71_request() when revoked
               RIS->>RIS: radio disabled, resume at the next on-time subevent
           end
           opt Scan event
               RIS->>CX: coex_nrf71_is_revoked(), coex_nrf71_release() when revoked
               RIS->>CX: coex_nrf71_is_granted() before a scan request
           end
           RIS->>RIS: event done or aborted, lll_done(NULL)
           RIS->>CX: coex_nrf71_release()
           CX->>HW: IPCT send RX RELEASE, TX RELEASE
           CX->>CX: count granted, denied or revoked from the IPCT events
           RIS->>ULL: done event, Mayfly to ull_event_done()
       end

       opt Every CONFIG_NRF71_SR_COEX_BT_CTLR_STATS_INTERVAL seconds
           GL->>CX: coex_nrf71_stats_get(), on the system workqueue
       end

- **No wait for the grant.** The request is sent before ``prepare_cb()``, the event start overhead
  before the radio is enabled, giving COEXC its turnaround time. The timing of the LLL is not
  changed and no interrupt is added. While the TX client is not granted, the radio waits in its TX
  ramp-up.
- **One request per radio event for both clients.** A radio event both transmits and receives,
  hence the RX and TX clients are requested and released together. A resumed event is prepared
  again, the radio is then requested again only when it was revoked.
- **Priority set on every request.** The Wi-Fi coexistence driver rewrites CCCONF when it
  configures COEXC, hence the Controller writes the PRIORITY field of its clients on every
  request. All radio events request the radio with the normal priority, except the BIG events
  below.
- **BIG yield.** With :kconfig:option:`CONFIG_BT_CTLR_COEX_NRF71_BIG_YIELD`, once every BIS has
  transmitted each payload :kconfig:option:`CONFIG_BT_CTLR_COEX_NRF71_BIG_YIELD_TX_COUNT` times,
  with the critical priority when :kconfig:option:`CONFIG_BT_CTLR_COEX_NRF71_CRITICAL` is enabled
  or else the normal priority, a BIG event lowers its request to
  :kconfig:option:`CONFIG_BT_CTLR_COEX_NRF71_BIG_YIELD_PRIORITY`, below the Wi-Fi priorities, and
  continues to transmit its remaining subevents while Wi-Fi does not use the radio. A revoked radio
  is requested again with this priority, and the BIG control subevent with the normal priority.
- **Grant and revoke checked in the radio ISR.** No interrupt is added for a grant or a revoke,
  the IPCT events are read at the end of a subevent. With
  :kconfig:option:`CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER`, a BIG subevent that started on air
  later than expected waited in its TX ramp-up for the grant, as a revoke or a late grant stalls
  the transmission and shifts the subevents that follow it back-to-back. The BIG event then
  disables the radio and resumes at its next subevent that can be transmitted on time, as it does
  after a preemptor; a revoked radio is requested again. A scan event releases a revoked radio
  until it is prepared or resumed again, and does not transmit a scan request while the radio is
  not granted, as the scan request would wait for the grant beyond its inter frame space.
- **Enabling.** :kconfig:option:`CONFIG_BT_CTLR_COEX_NRF71` depends on an enabled
  ``nordic,nrf71-coex`` devicetree node. The node gives the IPCT instance, the request and release
  channels, and the COEXC client indices of the RX and TX clients. Until the glue enables the
  client, the radio is used without arbitration.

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
