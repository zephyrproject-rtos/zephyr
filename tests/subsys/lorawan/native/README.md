<!--
SPDX-FileCopyrightText: Copyright (c) 2026 Embeint Inc
SPDX-License-Identifier: Apache-2.0
-->

# Native LoRaWAN Tests

## Overview

This test suite exercises the native LoRaWAN MAC implementation on
`native_sim`.  It uses the fake LoRa radio and a small, protocol-aware network
server fixture.  The fixture validates radio configuration and transmitted
frames, including encryption and MICs, and supplies join accepts and
downlinks in the configured Class A receive windows.

The scenarios target the AS923 and EU868 regional parameters, each with and
without regional duty cycle enforcement.

## Tested features

- **Stack lifecycle and API state checks**: starting and stopping the stack,
  setting the region, and errors returned when APIs are used before the stack
  is started or before a network has been joined.
- **OTAA joins**: join accepts in RX1 and RX2, join receive-delay handling,
  no-response timeouts, CFList channel addition and use, and rejection of
  malformed or unauthenticated join accepts.  Rejoining resets session state:
  pending acknowledgments, CFList channels, the RX1DROffset used for the join
  accept and TxParamSetupReq settings do not carry over, and a failed rejoin
  leaves the network.  A LoRaWAN 1.0.x test vector also verifies
  join-request construction and session-key derivation.  The reported
  join-request airtime uses the join datarate, whatever the uplink datarate,
  including while duty cycle blocks every join channel.
- **Class A radio operation**: transmit and receive radio settings, default
  channel selection, the region's join datarate, RX1 datarate mapping and
  RX2 parameters, configured uplink data rates, and RX1/RX2 timing.
- **Uplinks**: unconfirmed and confirmed application uplinks, frame-counter
  progression, payload encryption and MIC generation, invalid message-type
  handling, and confirmed-uplink acknowledgment, retry, and timeout paths.
  Downlinks without an acknowledgment close RX2 without ending the
  confirmed uplink, and RETRANSMIT_TIMEOUT is applied after every
  unacknowledged attempt, including the final one.
- **Application downlinks**: delivery through a registered port callback in
  RX1 and RX2, RSSI/SNR and the data-pending flag propagation, acknowledgment
  of confirmed downlinks on the next uplink (including when the downlink
  arrives during confirmed-uplink retries), and rejection of malformed,
  incorrectly addressed, or unauthenticated data frames.  Callbacks on the
  downlink's port and on the wildcard port all run, in registration order;
  ACKs and FPending without payload are reported on port 0.  Port 0
  FRMPayload MAC commands are decrypted with the network session key and
  processed without reaching the application, and a frame carrying MAC
  commands in both FOpts and port 0 FRMPayload is rejected.  Replayed and
  older frame counters are rejected without advancing the counter, and the
  16 bit counter is extended across its rollover.
- **TxParamSetupReq**: in AS923, the answer repeats on every uplink until a
  downlink arrives, the uplink dwell time limit raises the minimum and
  current datarate and lowers the payload limit, the downlink dwell time
  limit raises the RX1 datarate, and MaxEIRP lowers the TX power but never
  raises it above the band's maximum.  EU868 neither applies nor answers it.

## Future work

The following coverage should be added as the native implementation grows:

- Regional test configurations beyond AS923 and EU868, including their
  channel plans, data rates, RX parameters, and multi-word channel masks.
- ABP activation and rejoin/reset behaviour, including persistence and
  monotonic DevNonce handling where non-volatile state is supported.
- Processing of the remaining MAC commands and their API-visible effects,
  particularly LinkADR, RX parameter, duty-cycle, link-check, device-time,
  and channel-management commands.
- ADR behaviour and callbacks across server-requested data-rate/channel
  changes, plus payload-size limits at each data rate.
- The LORAWAN_TIME_UPDATED callback flag, once the native stack handles
  DeviceTimeAns.
- Input-validation and recovery cases: invalid join/send configuration,
  maximum payloads, radio errors, and interruption or cancellation while
  waiting for receive windows.
- LoRaWAN interoperability vectors and coverage for supported protocol
  versions beyond the existing LoRaWAN 1.0.x vector.
