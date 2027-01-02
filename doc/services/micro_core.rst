.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. _micro_core:

Micro Core communication
########################

Micro Core transfers one payload per H:5 packet over application-provided byte-stream callbacks.
:kconfig:option:`CONFIG_MC_COMM` uses H:5 SLIP framing, payload CRC, sequence numbers,
acknowledgments, duplicate suppression, link synchronization, and bounded retransmission.
The application supplies all persistent instance storage; the subsystem does not allocate
from a heap.

The callbacks exchange raw UART bytes. The shared H:5 codec adds delimiters, escaping, and
resynchronization. The :zephyr:code-sample:`micro-core-uart` sample passes UART bytes directly
to the communication core. The CRC detects damage within a received packet; it does not
authenticate a peer.

Memory and limits
*****************

Call :c:func:`mc_comm_req_size` with a completed configuration and provide at least that many
bytes of eight-byte-aligned storage to :c:func:`mc_comm_init`. Keep the storage and transport
context valid for the instance's lifetime. The send and receive sizes describe H:5 payloads,
which include a four-byte application payload-length prefix. A payload must fit in one packet.
Window capacities may be zero or one; both select one outstanding frame. The receive capacity
must fit inside the configured receive payload size.

The following shows the storage setup; the callback functions must be supplied by the
application::

   static uint8_t storage[512] __aligned(8);
   struct mc_comm *comm;
   struct mc_comm_cfg config = {
       .io.receive = read_frame,
       .io.transmit = write_frame,
       .io.context = transport_context,
       .recv.size = 64U,
       .send.size = 64U,
       .receive_capacity = 32U,
   };

   size_t required = mc_comm_req_size(&config);
   if (required == 0U || required > sizeof(storage)) {
       /* Increase storage or revise the configuration. */
   } else {
       int err = mc_comm_init(&comm, storage, sizeof(storage), &config);
       /* Check err before using comm. */
   }

Delivery
********

:c:func:`mc_comm_send` waits for an acknowledgment, retrying within its retry count and
timeout. If the call times out or a transport error occurs, the peer may have accepted the
payload. Retry the same payload; a different payload returns ``-EBUSY`` until the pending
payload is acknowledged. The receiver acknowledges duplicates without delivering them again.
An application must serialize calls that share an instance. Application packets use H:5 type
``0x0e`` and do not interoperate with a Bluetooth H:5 peer or the original Linux
``micro_core``. Both devices must use this version of the protocol.

Verification
************

The ``h5.codec`` and ``mc.comm`` Twister suites check malformed packets, CRC rejection,
loss and corruption recovery, retries, duplicate suppression, and storage bounds. Run them in a
west workspace::

   export ZEPHYR_BASE="$PWD"
   west twister -p native_sim/native/64 -s h5.codec -i
   west twister -p native_sim/native/64 -s mc.comm -i

The UART sample has build-only Twister metadata because it needs two wired
``nrf54l15dk/nrf54l15/cpuapp`` boards to execute.
