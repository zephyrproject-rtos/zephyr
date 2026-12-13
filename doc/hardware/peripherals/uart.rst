.. _uart_api:

Universal Asynchronous Receiver-Transmitter (UART)
##################################################

Overview
********

Zephyr provides three different ways to access the UART peripheral. Depending
on the method, different API functions are used according to below sections:

1. :ref:`uart_polling_api`
2. :ref:`uart_interrupt_api`
3. :ref:`uart_async_api` using :ref:`dma_api`

Polling is the most basic method to access the UART peripheral. The reading
function, :c:func:`uart_poll_in`, is a non-blocking function and returns a character
or ``-1`` when no valid data is available. The writing function,
:c:func:`uart_poll_out`, is a blocking function and the thread waits until the given
character is sent.

With the Interrupt-driven API, possibly slow communication can happen in the
background while the thread continues with other tasks. The Kernel's
:ref:`kernel_data_passing_api` features can be used to communicate between
the thread and the UART driver.

The Asynchronous API allows to read and write data in the background using DMA
without interrupting the MCU at all. However, the setup is more complex
than the other methods.

.. warning::

   Interrupt-driven API and the Asynchronous API should NOT be used at
   the same time for the same hardware peripheral, since both APIs require
   hardware interrupts to function properly. Using the callbacks for both
   APIs would result in interference between each other.
   :kconfig:option:`CONFIG_UART_EXCLUSIVE_API_CALLBACKS` is enabled by default
   so that only the callbacks associated with one API is active at a time.


Configuration Options
*********************

Most importantly, the Kconfig options define whether the polling API (default),
the interrupt-driven API or the asynchronous API can be used. Only enable the
features you need in order to minimize memory footprint.

Related configuration options:

* :kconfig:option:`CONFIG_SERIAL`
* :kconfig:option:`CONFIG_UART_INTERRUPT_DRIVEN`
* :kconfig:option:`CONFIG_UART_ASYNC_API`
* :kconfig:option:`CONFIG_UART_WIDE_DATA`
* :kconfig:option:`CONFIG_UART_USE_RUNTIME_CONFIGURE`
* :kconfig:option:`CONFIG_UART_LINE_CTRL`
* :kconfig:option:`CONFIG_UART_DRV_CMD`


.. _uart_sw_rts_cts:

Software-managed RTS/CTS Flow Control
*************************************

Some UARTs have no RTS/CTS hardware, or the board routes RTS and CTS to ordinary GPIO pins. The
``zephyr,uart-sw-rts-cts`` devicetree compatible adds RTS/CTS flow control to such a UART in
software. It is not XON/XOFF: RTS and CTS are real signals, driven and sampled as GPIOs by
the driver.

The flow control node is a child of the UART it controls (its parent) and is itself a UART.
Applications and subsystems use it in place of the parent:

.. code-block:: devicetree

   &uart1 {
           status = "okay";
           current-speed = <115200>;

           uart1_fc: flow-control {
                   compatible = "zephyr,uart-sw-rts-cts";
                   rts-gpios = <&gpio0 5 GPIO_ACTIVE_LOW>;
                   cts-gpios = <&gpio0 6 GPIO_ACTIVE_LOW>;
           };
   };

   / {
           chosen {
                   zephyr,shell-uart = &uart1_fc;
           };
   };

RTS and CTS are active low on the wire, so describe them with ``GPIO_ACTIVE_LOW``. The parent
must not enable its own hardware flow control, the CTS GPIO must support interrupts on both
edges, and both GPIOs must be usable from interrupt context.

The :zephyr:code-sample:`uart-sw-rts-cts-echo` sample shows an application that pauses the
peer with RTS while it cannot take more data.

Configuration
=============

All configuration of an instance is in its devicetree node, so instances with different
settings, including buffered, direct and asynchronous ones, can coexist in one build:

.. list-table::
   :header-rows: 1
   :widths: 22 12 66

   * - Property
     - Default
     - Meaning
   * - ``rx-buf-size``
     - 256
     - Receive buffer in bytes, at most 32768. 0 selects direct receive. Not used in
       asynchronous mode.
   * - ``rx-high-watermark``
     - 80
     - Fill level, in percent of ``rx-buf-size`` (1 to 99), at which RTS is deasserted.
   * - ``rx-low-watermark``
     - 50
     - Fill level, in percent of ``rx-buf-size`` (0 to 98), at which RTS is asserted again.
       Must be lower than ``rx-high-watermark``.
   * - ``poll-out-timeout-us``
     - 100000
     - How long :c:func:`uart_poll_out` waits for CTS before it drops the character. 0 waits
       forever.

Invalid combinations fail the build with a message naming the node. For example, one buffered
instance with a larger buffer and one direct instance:

.. code-block:: devicetree

   &uart1 {
           uart1_fc: flow-control {
                   compatible = "zephyr,uart-sw-rts-cts";
                   rts-gpios = <&gpio0 5 GPIO_ACTIVE_LOW>;
                   cts-gpios = <&gpio0 6 GPIO_ACTIVE_LOW>;
                   rx-buf-size = <1024>;
                   rx-high-watermark = <75>;
                   rx-low-watermark = <25>;
           };
   };

   &uart2 {
           uart2_fc: flow-control {
                   compatible = "zephyr,uart-sw-rts-cts";
                   rts-gpios = <&gpio0 7 GPIO_ACTIVE_LOW>;
                   cts-gpios = <&gpio0 8 GPIO_ACTIVE_LOW>;
                   rx-buf-size = <0>;
                   poll-out-timeout-us = <0>;
           };
   };

Modes
=====

Each instance uses its parent in one of the following ways. Transmission is the same in the
first two; they differ in where received data is kept.

.. list-table::
   :header-rows: 1
   :widths: 18 30 26 26

   * - Mode
     - Selected by
     - Received data is kept in
     - RTS is deasserted when
   * - Buffered
     - interrupt-driven mode with ``rx-buf-size`` greater than 0 (default 256)
     - a ring buffer of that size per instance
     - the buffer reaches ``rx-high-watermark`` percent
   * - Direct
     - interrupt-driven mode with ``rx-buf-size = <0>``
     - the parent's hardware RX FIFO only
     - received data waits in the parent's FIFO
   * - Asynchronous
     - asynchronous mode
     - the consumer's own buffers, filled by the parent's DMA
     - the parent has no buffer after the one it fills

In interrupt-driven mode (buffered or direct receive) the instance drives the parent through
its interrupt-driven API and provides the polling and interrupt-driven APIs. In asynchronous
mode it drives the parent through its asynchronous API and provides the asynchronous API and
:c:func:`uart_poll_out`.

Mode selection
--------------

The mode is not configured: each instance detects at initialization which APIs its parent
accepts.

* The parent accepts the interrupt-driven API if its driver implements
  :c:func:`uart_irq_callback_set`.
* The parent accepts the asynchronous API if :kconfig:option:`CONFIG_UART_ASYNC_API` is
  enabled, its driver implements :c:func:`uart_callback_set` and a call of
  :c:func:`uart_callback_set` on the parent succeeds. Drivers that enable the asynchronous API
  per instance, such as the nRF UARTE driver, fail that call on an instance without it.

Depending on the result:

* Only the interrupt-driven API: the instance starts in interrupt-driven mode, the parent's RX
  is enabled and RTS follows the buffer or the parent's FIFO.
* Only the asynchronous API: the instance starts in asynchronous mode, with RTS deasserted
  until the consumer provides buffers.
* Neither: initialization fails with ``-ENOTSUP``.
* Both, for example on STM32 or with the emulated UART when both APIs are built in: the mode is
  undecided. RTS is deasserted, holding off the peer, and the parent's RX is not started. The
  consumer's first mode-specific call decides the mode, which then stays:

  * :c:func:`uart_callback_set`, :c:func:`uart_rx_enable` and :c:func:`uart_tx` select
    asynchronous mode.
  * :c:func:`uart_irq_callback_set`, :c:func:`uart_irq_callback_user_data_set`,
    :c:func:`uart_irq_rx_enable`, :c:func:`uart_irq_tx_enable`, :c:func:`uart_poll_in`,
    :c:func:`uart_fifo_read` and :c:func:`uart_fifo_fill` select interrupt-driven mode. The
    driver then unregisters its asynchronous callback from the parent and starts RX.
  * Other calls, such as :c:func:`uart_poll_out`, :c:func:`uart_err_check`,
    :c:func:`uart_configure`, the ``*_disable`` functions, :c:func:`uart_irq_err_enable` and the
    ready and pending queries, do not decide the mode. :c:func:`uart_irq_err_enable` is recorded
    and applied if interrupt-driven mode is selected later.

Once the mode is decided, functions of the other mode that return an error code return
``-ENOTSUP``, functions that return nothing do nothing, and ready and pending queries return 0.
:c:func:`uart_irq_callback_set` and :c:func:`uart_irq_callback_user_data_set` still return 0 in
asynchronous mode, because the driver API gives them no way to report an error; the driver logs
one instead.

When the parent accepts both APIs, use the one the parent instance is really configured for, as
with the parent directly: some drivers fault when the interrupt-driven API is used on an
instance configured for the asynchronous API.

The receive buffer is allocated whatever mode the instance ends up in. Set
``rx-buf-size = <0>`` on instances used through the asynchronous API to save its RAM.

Transmit
--------

In every mode, data is handed to the parent only while CTS is asserted, without copying it.
:c:func:`uart_fifo_fill` returns 0 while CTS is deasserted and the parent's TX interrupt is
kept disabled until CTS is asserted again. :c:func:`uart_poll_out` busy-waits for CTS and drops
the character after ``poll-out-timeout-us``; further characters are then dropped without
waiting until CTS is seen asserted again, so that an absent peer does not stall
:c:func:`printk` and logging on every character. In asynchronous mode a CTS deassertion aborts
the parent's transfer, and the rest of the buffer is sent when CTS is asserted again, ending in
a single ``UART_TX_DONE``.

Buffered receive
----------------

The parent's RX interrupt handler copies every received byte into the ring buffer.
:c:func:`uart_poll_in` and :c:func:`uart_fifo_read` read from that buffer. RTS is deasserted at
``rx-high-watermark`` and asserted again at ``rx-low-watermark``. The space above the high
watermark absorbs what the peer sends after RTS is deasserted, so this mode tolerates slow
reactions and high baud rates, at the cost of the buffer's RAM and two extra copies of every
received byte.

Direct receive
--------------

The driver holds no data, like a UART whose hardware drives RTS. Received bytes stay in the
parent's RX FIFO until the application reads them, and RTS follows that FIFO:

* When data arrives while the application has its RX interrupt disabled, the driver deasserts
  RTS and masks the parent's RX interrupt. The data stays in the parent's FIFO.
* :c:func:`uart_poll_in` reads the parent's FIFO directly. When it finds the FIFO empty, RTS is
  asserted again. A call that returns a character leaves RTS deasserted, since more data may be
  waiting, so poll until :c:func:`uart_poll_in` returns -1 to let the peer resume.
* With the RX interrupt enabled, the callback reads the parent's FIFO directly through
  :c:func:`uart_fifo_read` and RTS stays asserted, since the parent interrupts again for
  anything left. An application that cannot take more data disables its RX interrupt; the next
  data then deasserts RTS. :c:func:`uart_irq_rx_enable` asserts RTS again and delivers waiting
  data.

This saves the buffer and the copies, but the only room for what the peer sends after RTS is
deasserted is the free space in the parent's FIFO. Read the next section before choosing it.

Initialization
--------------

The init level is a build-wide choice:

* :kconfig:option:`CONFIG_UART_SW_RTS_CTS_INIT_POST_KERNEL` (default) works with every GPIO
  controller and parent, including those that initialize at ``POST_KERNEL``.
* :kconfig:option:`CONFIG_UART_SW_RTS_CTS_INIT_PRE_KERNEL_1` makes the instances usable from
  boot, for example by the console and early :c:func:`printk`. The GPIO controllers of the RTS
  and CTS lines and the parent UART must then also initialize at ``PRE_KERNEL_1``, with a lower
  priority than :kconfig:option:`CONFIG_UART_SW_RTS_CTS_INIT_PRIORITY`. Not all GPIO drivers do.
  Until the kernel starts, the system timer may not run yet, so :c:func:`uart_poll_out` does not
  wait for CTS then: while CTS is deasserted it drops the character.

:kconfig:option:`CONFIG_UART_SW_RTS_CTS_INIT_PRIORITY` (default 55) places the instances after
the serial and GPIO drivers at their default priorities and before the console.
:kconfig:option:`CONFIG_CHECK_INIT_PRIORITIES` fails the build when a GPIO controller or the
parent initializes later than an instance that uses it.

Reaction Time and Baud Rate
===========================

A UART with hardware flow control changes RTS within a bit time. This driver changes RTS from
an interrupt handler, so the peer keeps sending for a while after the condition that should
stop it. Choose the mode and the baud rate so that this overshoot fits.

The character time is :math:`t_{char} = bits / baud`, where *bits* is the number of bits per
character on the wire: 10 for 8N1, 11 with a parity bit or a second stop bit. After the
condition that deasserts RTS, the peer sends up to

.. math::

   overshoot = \left\lceil \frac{t_{detect} + t_{rts} + t_{peer}}{t_{char}} \right\rceil + 1

characters, where:

* :math:`t_{detect}` is the time until the driver learns about the condition: the parent's RX
  interrupt latency, plus any delay the parent adds before raising that interrupt, such as an RX
  FIFO trigger level or a receive timeout of several character times,
* :math:`t_{rts}` is the time to write the RTS GPIO,
* :math:`t_{peer}` is the time the peer needs to notice RTS and stop; some peers, USB-to-UART
  bridges in particular, are documented to send several more characters,
* the final character is the one already being sent, which the peer always completes.

The overshoot must fit in:

* buffered receive: the space above the high watermark, that is
  ``rx-buf-size * (100 - rx-high-watermark) / 100`` bytes,
* direct receive: the free space in the parent's RX FIFO at the moment its RX interrupt fires,
* asynchronous mode: the buffer the parent has just started.

The following table gives the overshoot for two reaction times
(:math:`t_{detect} + t_{rts} + t_{peer}`) at 8N1. It is a guide only: measure the interrupt
latency on the target with the rest of the application running, since other interrupts, locked
sections and logging all add to it.

.. list-table::
   :header-rows: 1

   * - Baud rate
     - Character time
     - Overshoot at 20 µs
     - Overshoot at 50 µs
   * - 9600
     - 1042 µs
     - 2
     - 2
   * - 115200
     - 86.8 µs
     - 2
     - 2
   * - 460800
     - 21.7 µs
     - 2
     - 4
   * - 921600
     - 10.9 µs
     - 3
     - 6
   * - 1000000
     - 10 µs
     - 3
     - 6
   * - 2000000
     - 5 µs
     - 5
     - 11
   * - 3000000
     - 3.3 µs
     - 7
     - 16

Guidelines:

* Buffered receive is the safe default. Raise ``rx-buf-size`` or lower ``rx-high-watermark``
  on the instance if the overshoot comes close to the space above the high watermark.
* Use direct receive only with a parent whose RX FIFO keeps enough free space when its RX
  interrupt fires, for example a 16- or 32-byte FIFO with a low interrupt trigger level, and
  at a baud rate where the overshoot in the table, plus the peer's documented slack, fits in
  that space.
* A parent with no RX FIFO, only a receive register, has no free space at all: the character
  in flight when RTS changes overruns it unless the application has already read the previous
  one. Keep a buffer on such parents unless the application keeps up by itself.
* Each instance has its own settings, so a fast link can keep a large buffer while a slow one
  on a parent with a deep FIFO uses direct receive.
* Overruns in direct receive are detected by the parent and reported by
  :c:func:`uart_err_check`; in buffered receive the driver reports ``UART_ERROR_OVERRUN`` when
  its buffer overflows.

Related configuration options:

* :kconfig:option:`CONFIG_UART_SW_RTS_CTS_INIT_PRE_KERNEL_1`
* :kconfig:option:`CONFIG_UART_SW_RTS_CTS_INIT_POST_KERNEL`
* :kconfig:option:`CONFIG_UART_SW_RTS_CTS_INIT_PRIORITY`
* :kconfig:option:`CONFIG_UART_ASYNC_API`

The buffer, watermarks and :c:func:`uart_poll_out` timeout are devicetree properties of each
instance, described in the :dtcompatible:`zephyr,uart-sw-rts-cts` binding.


API Reference
*************

.. doxygengroup:: uart_interface


.. _uart_polling_api:

Polling API
===========

.. doxygengroup:: uart_polling


.. _uart_interrupt_api:

Interrupt-driven API
====================

.. doxygengroup:: uart_interrupt


.. _uart_async_api:

Asynchronous API
================

.. doxygengroup:: uart_async
