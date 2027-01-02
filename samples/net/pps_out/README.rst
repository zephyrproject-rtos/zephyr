.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: pps-out
   :name: PTP PPS output
   :relevant-api: ptp precision_clock precision_clock_pps

   Generate a PPS signal from a PTP-synchronized hardware clock.

Overview
********

This sample runs a time-receiver-only PTP ordinary clock using IEEE 802.3
Layer-2 transport and the peer-to-peer (P2P) delay mechanism. It adapts the
Ethernet PTP hardware clock (PHC) to the protocol-neutral precision timing API
and drives a one-pulse-per-second (PPS) hardware output aligned to PHC second
boundaries. This differs from the :zephyr:code-sample:`ptp` sample, whose
default configuration uses UDP/IPv4 transport and the end-to-end (E2E) delay
mechanism.

The sample selects the first Ethernet interface, matching the PTP clock
instance's PHC selection, rather than the default network interface. A loopback
or dummy default interface therefore does not prevent PHC discovery.

The PPS output is produced by the autonomous
:kconfig:option:`CONFIG_PRECISION_CLOCK_PPS` service, which is built on the
generic scheduled clock output provider. That provider is protocol-neutral: it
exposes hardware-timed outputs in the owning clock's own time domain and knows
nothing about PTP. This sample supplies a PTP-backed precision clock, but the
PPS service would work the same way on any precision clock whose provider
advertises scheduled output; PTP merely adapts the Ethernet PHC to it.

A scheduled output drives a periodic *waveform*, which repeats a high pulse
every period starting at an absolute first rising edge. A PPS signal is a
waveform with a fixed one-second period. The high-pulse width follows one of two policies: the
provider's native default width, or an exact width supplied by the caller. This
sample uses the subsystem Kconfig defaults via
``PRECISION_CLOCK_PPS_CONFIG_DEFAULTS``. The default is an exact 200-millisecond
active-high pulse. Unsupported exact requests fail without changing policy.

The service is instance-based. The sample owns a single
:c:struct:`precision_clock_pps` object. It initializes the instance with
:c:func:`precision_clock_pps_init`, passing the clock and a configuration
that includes its event callback. It starts the service with
:c:func:`precision_clock_pps_start` and reads the current phase and events
with :c:func:`precision_clock_pps_state_get`. The compiled-in
configuration selects channel 0, the preferred 200-millisecond pulse width, a
10-millisecond start guard beyond the provider's minimum lead time, a
100-millisecond hard-step threshold, and a 250-millisecond poll interval.
Additional instances could run independently on other clocks or channels; this
sample uses one.

The service polls the PHC and the output status on its own, on a workqueue
shared by all PPS instances and independent of the sample's application code.
It arms the output as soon as the PHC is available and does not gate the output
on PTP port state. Before PTP synchronizes, the output follows the PHC's
unsynchronized timescale. If PTP steps the PHC beyond the configured threshold,
the output becomes unconfigured or inactive, or its configuration changes, the
service stops and rearms the channel from a fresh PHC reading. A successful
rearm produces a ``PRECISION_CLOCK_PPS_EVENT_RECOVERED`` notification.

The sample reports transitions through the callback and periodic state
snapshots. The logged ``service_active`` flag and the "service armed" messages
describe the *service's* view of the channel, which is distinct from the
physical signal. Output status separately reports whether the channel is
*configured* and, only when the provider can observe it, whether the output is
physically active. Successfully arming the channel confirms only that the
provider accepted the configuration; it does not prove PTP synchronization,
physical waveform presence, or edge accuracy. Confirming the pulse train
requires external measurement.

Requirements
************

The sample's hardware setup is :zephyr:board:`nucleo_h563zi`. It routes the
Ethernet MAC FlexPPS output to ``PG8`` on the ST Morpho connector (CN12 pin 66,
unpopulated by default). Connect the measurement instrument and board with a
common ground. The PTP time-transmitter and all PTP-aware network devices must
use Layer-2 transport and the P2P delay mechanism.

Twister also builds the sample for :zephyr:board:`stm32h5f5j_dk` to cover the
native FlexPPS pulse-train path without single-pulse rearming. This is build-only
coverage, not a calibrated or hardware-validated sample setup.

STM32 FlexPPS providers
=======================

The default STM32 HAL driver supports scheduled output only on STM32H5. It exposes
channel 0 when the MAC supports FlexPPS and :kconfig:option:`CONFIG_PTP_CLOCK_STM32_HAL_OUTPUT`
is enabled. The first edge must align to the resolution set by
:kconfig:option:`CONFIG_ETH_STM32_HAL_PTP_CLOCK_SRC_HZ`, meet the minimum lead
time, and fit the MAC's 32-bit seconds register. If the configured source
frequency exceeds the MAC timestamp reference, no scheduled channel is
advertised; timestamping is unchanged.

The generic DesignWare Ethernet QoS (DWMAC) driver exposes the same channel on
STM32H5 with :kconfig:option:`CONFIG_PTP_CLOCK_DWC_MAC_OUTPUT`. It selects the
smallest timestamp increment at least as large as its normal increment that
divides one second exactly. This changes the resolution from 17 ns to 20 ns on
the Nucleo and from 9 ns to 10 ns on the Discovery Kit. The driver rejects
unaligned first edges, periods, and exact widths rather than rounding them.

The Nucleo overlay selects ``eth_pps_out_pg8`` in the default pinctrl state of
``&ptp_clock``, not the Ethernet MAC node. The Discovery Kit build reuses the
PTP sample's ``PB5`` routing, which disables SPI1 to avoid a pin conflict.
These pin states can also route the MAC's fixed PPS signal, so the PTP driver
applies them even when scheduled output is disabled. A pinctrl error prevents
the PTP clock from initializing; omitting pinctrl does not prevent timestamping.
Disabling ``&ptp_clock`` leaves the PPS pin untouched by the PTP driver. The
MAC's RMII pin configuration is unchanged.

On STM32H562/H563/H573, ES0565 section 2.22.9 documents incorrect FlexPPS
pulse-train intervals in fine timestamp mode. The provider keeps fine clock
correction and uses a dedicated workqueue to arm each absolute single pulse
after the previous pulse's falling-edge guard has elapsed. It supports only a
one-second period. The maximum pulse width depends on the configured rate
limits, the PTP adjustment API's ±100 percent range, the MAC timestamp
reference, and the time needed to rearm. The width is at most 500 milliseconds
and the falling edge plus its guard must fit the MAC's 32-bit seconds range.
This workaround differs from ST's coarse-correction workaround. The STM32H563
measurements used the HAL driver, not DWMAC.

On these affected devices, DWMAC limits clock rate adjustments to 90% through
110% of nominal whenever the channel is available, even while idle. Native
pulse trains on the Discovery Kit retain the normal adjustment range. Their
exact high-pulse width must be at least one resolution tick shorter than the
period.

The following STM32H7 devices have the same pulse-train erratum. Scheduled
output is disabled on these devices because the single-pulse workaround has
not been validated on them. PTP fine clock correction remains available.

* STM32H742/H743/H750/H753: ES0392 section 2.26.19
* STM32H745/H747/H755/H757 (both cores): ES0445 section 2.25.9
* STM32H723/H725/H730/H733/H735: ES0491 section 2.24.9
* STM32H7R3/H7R7/H7S3/H7S7: ES0596 section 2.23.9

PTP Time-Transmitter Configuration
**********************************

For example, configure a Linux ``ptp4l`` time-transmitter with hardware
timestamping, Layer-2 transport, and P2P delay measurement:

.. code-block:: ini

   [global]
   time_stamping       hardware
   network_transport   L2
   delay_mechanism     P2P
   domainNumber        0

Start ``ptp4l`` on the PTP-capable Ethernet interface:

.. code-block:: console

   sudo ptp4l -i <interface> -f p2p-l2.cfg -m

Building and Running
********************

Build and flash the sample with the default STM32 HAL driver:

.. zephyr-app-commands::
   :zephyr-app: samples/net/pps_out
   :board: nucleo_h563zi/stm32h563xx
   :goals: build flash
   :compact:

To use DWMAC instead, select both configuration files explicitly. Use
``CONF_FILE`` rather than ``EXTRA_CONF_FILE`` to skip the HAL-specific board
configuration while retaining the PPS pin overlay. The same selection works
with ``-b stm32h5f5j_dk``.

.. zephyr-app-commands::
   :zephyr-app: samples/net/pps_out
   :board: nucleo_h563zi/stm32h563xx
   :gen-args: -DCONF_FILE="prj.conf;dwmac.conf"
   :goals: build
   :compact:

After startup, the sample logs the service-armed configuration and periodic
service-state snapshots, and reports clock steps, inactive output, rearms, and
transient provider errors. These logs reflect the service's view of the
channel, not a measured signal. Use the network shell commands to inspect the
PTP instance and its ports:

.. code-block:: console

   net ptp
   net ptp 1

Use the PTP clock shell command to read the PHC that drives the output:

.. code-block:: console

   ptp_clock get <device>
