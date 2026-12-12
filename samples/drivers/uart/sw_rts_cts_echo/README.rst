.. zephyr:code-sample:: uart-sw-rts-cts-echo
   :name: UART echo with software-managed RTS/CTS flow control
   :relevant-api: uart_interface

   Echo lines received on a UART whose RTS and CTS lines are GPIOs, pausing the peer with RTS
   instead of dropping data.

Overview
********

This sample is a variant of the :zephyr:code-sample:`uart` sample that uses a UART with
:ref:`software-managed RTS/CTS flow control <uart_sw_rts_cts>`. It reads lines from the
flow-controlled UART and echoes each one back after a line end is received.

As in the echo bot, the interrupt-driven API is used for receiving and the polling API for
sending. A received line is passed from the UART callback to the main thread through a message
queue of four lines, and the main thread spends 100 ms on each line after echoing it, standing
in for an application that is busy with other work.

When the peer sends faster than that, the queue fills up. The plain echo bot drops lines at this
point. This sample instead keeps the line that did not fit, stops reading and disables its RX
interrupt with :c:func:`uart_irq_rx_disable`. What happens next depends on the receive mode of
the flow control driver:

* Buffered receive (the default): the driver keeps moving received bytes into its ring buffer
  of ``rx-buf-size`` bytes (256 by default) and deasserts RTS when the buffer reaches
  ``rx-high-watermark`` percent (80 by default).
* Direct receive (``rx-buf-size = <0>`` on the flow control node): received bytes stay in the
  parent UART's RX FIFO and the driver deasserts RTS as soon as data arrives while the RX
  interrupt is disabled.

These are devicetree properties of the flow control node, so each instance has its own receive
mode and thresholds.

Either way the peer stops sending. Once the main thread has taken a line from the queue, it
queues the held-back line and enables the RX interrupt again with :c:func:`uart_irq_rx_enable`,
RTS is asserted again and the peer resumes. No data is lost as long as the peer honors RTS. In
the other direction, :c:func:`uart_poll_out` waits for the peer to assert CTS before sending each
character.

In direct receive mode, the UART callback reads until the FIFO is empty, or until the queue is
full and the RX interrupt has been disabled, since the parent UART interrupts again for anything
left in its FIFO while the RX interrupt is enabled.

The flow control driver uses its parent through the interrupt-driven API here. If the parent
also accepts the asynchronous API, the sample's call of
:c:func:`uart_irq_callback_user_data_set` selects interrupt-driven mode, as described in
:ref:`uart_sw_rts_cts`.

On ``native_sim`` the flow-controlled UART sits on an emulated UART and its RTS and CTS lines
are pins of the emulated GPIO controller. A peer, built in when the emulated UART driver is
enabled, sends 24 lines as fast as RTS allows, reports each time RTS stops it and checks that
every line is echoed. See :zephyr_file:`samples/drivers/uart/sw_rts_cts_echo/src/emul_peer.c`.

Requirements
************

* A UART whose own hardware flow control is not used, the parent of the flow control node.
* Two GPIOs: an output for RTS and an input for CTS that can interrupt on both edges.
* A peer with RTS/CTS flow control, for example a USB-to-UART adapter that honors CTS.

Wiring
======

Connect the board to the peer as follows (signal names from the board's point of view):

.. list-table::
   :header-rows: 1

   * - Board
     - Peer
   * - Parent UART TX
     - RX
   * - Parent UART RX
     - TX
   * - RTS GPIO (output)
     - CTS
   * - CTS GPIO (input)
     - RTS
   * - GND
     - GND

Supported Boards
================

Overlays in :file:`boards/` follow the boards on which :zephyr:code-sample:`bluetooth_hci_uart`
and the UART tests enable hardware flow control, using the same pins as GPIOs:

.. list-table::
   :header-rows: 1

   * - Board
     - Parent UART (TX, RX)
     - RTS
     - CTS
     - Peer
   * - ``nrf52840dk/nrf52840``
     - ``uart0`` (P0.06, P0.08)
     - P0.05
     - P0.07
     - Host, through the interface MCU (VCOM)
   * - ``nrf5340dk/nrf5340/cpuapp``
     - ``uart0`` (P0.20, P0.22)
     - P0.19
     - P0.21
     - Host, through the interface MCU (VCOM)
   * - ``nrf54l15dk/nrf54l15/cpuapp``
     - ``uart20`` (P1.04, P1.05)
     - P1.06
     - P1.07
     - Host, through the interface MCU (VCOM)
   * - ``nucleo_g474re``
     - ``usart1`` (PC4, PC5)
     - PA12
     - PA11
     - External adapter, wired as above

On the Nordic development kits the flow-controlled UART is the board's VCOM UART, whose RTS and
CTS lines are already connected to the interface MCU: connect the USB cable and enable RTS/CTS
flow control in the terminal on the host. The console shares that UART and writes to it without
waiting for CTS. On ``nucleo_g474re`` the console stays on ``lpuart1`` (ST-LINK VCOM) and the
peer is an external USB-to-UART adapter on the Arduino and Morpho headers.

Devicetree
==========

The sample uses the node labeled ``sw_rts_cts_uart``, which must have the
``zephyr,uart-sw-rts-cts`` compatible. Add it as a child of the parent UART in a board overlay,
for example in :file:`boards/<board>.overlay`:

.. code-block:: devicetree

   &uart1 {
           status = "okay";
           current-speed = <115200>;

           sw_rts_cts_uart: flow-control {
                   compatible = "zephyr,uart-sw-rts-cts";
                   rts-gpios = <&gpio0 5 GPIO_ACTIVE_LOW>;
                   cts-gpios = <&gpio0 6 GPIO_ACTIVE_LOW>;
           };
   };

The parent UART needs its pins in pinctrl as for any other use, without RTS and CTS. The
console stays on the board's usual UART. The optional ``rx-buf-size``, ``rx-high-watermark``,
``rx-low-watermark`` and ``poll-out-timeout-us`` properties of the flow control node keep their
defaults in the sample's overlays.

Building and Running
********************

The sample can be built and run on ``native_sim`` without any hardware:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/uart/sw_rts_cts_echo
   :board: native_sim
   :goals: build run
   :compact:

To try direct receive, add :zephyr_file:`samples/drivers/uart/sw_rts_cts_echo/direct.overlay`,
which sets ``rx-buf-size = <0>`` on the ``sw_rts_cts_uart`` node:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/uart/sw_rts_cts_echo
   :board: native_sim
   :goals: build run
   :gen-args: -DEXTRA_DTC_OVERLAY_FILE=direct.overlay
   :compact:

The same overlay works on the supported boards.

On a supported board, or another board with an overlay as described above, build and flash the
sample, replacing ``<board>`` with the board:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/uart/sw_rts_cts_echo
   :board: <board>
   :goals: build flash
   :compact:

Open a terminal on the peer with RTS/CTS flow control enabled and type or paste lines of text.

The driver changes RTS from an interrupt handler, so the peer keeps sending for a while after
RTS is deasserted. Keep the baud rate low enough for that overshoot to fit in the space above
``rx-high-watermark`` in the buffer, or in the parent UART's RX FIFO in direct receive mode, as
explained in :ref:`uart_sw_rts_cts`. If it does not, raise ``rx-buf-size`` or lower
``rx-high-watermark`` on the flow control node.

Sample Output
=============

On ``native_sim``, with buffered receive:

.. code-block:: console

   Echo bot with RTS/CTS flow control on flow-control
   peer: sending 24 lines
   peer: RTS deasserted before line 17, waiting
   peer: RTS asserted, resuming
   peer: RTS deasserted before line 21, waiting
   peer: RTS asserted, resuming
   peer: 24 of 24 lines echoed, 0 errors, paused 2 times by RTS

With direct receive, RTS stops the peer for almost every line once the queue is full, since the
only room left is the emulated UART's RX FIFO.

On a board connected to a terminal, the peer sees:

.. code-block:: console

   Hello! I'm your echo bot with RTS/CTS flow control.
   Tell me something and press enter:
   # Type e.g. "Hi there!" and hit enter!
   Echo: Hi there!
