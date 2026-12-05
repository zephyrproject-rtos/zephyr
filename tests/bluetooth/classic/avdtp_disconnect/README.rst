AVDTP signalling disconnect regression
#####################################

This suite exercises the real AVDTP request, buffer and disconnect paths.
Test replacements provide the L2CAP transport and route Bluetooth work to the
system workqueue, so no controller or peer is required. Source-local compile
definitions rename the real functions to ``real_*``, while the test implements
their original names. This avoids relying on the linker's ``--wrap`` behavior.
The PDU allocator replacement still calls the real allocator to exercise the
actual signalling buffer pool.

The buffer-wait test exhausts the actual signalling PDU pool, disconnects the
session while discovery is blocked, and then releases the buffers. Discovery
must return ``-ENOTCONN`` without installing a request, transmitting a PDU,
starting a timeout or invoking a request callback.

The remaining cases verify pending-request cleanup, serialization of disconnect
with timeout startup, rejection of requests from the disconnect callback before
L2CAP clears its connection pointer, and preservation of ``-EBUSY`` for an
already-pending request on a connected session.

Queued-packet cases hold the AVDTP TX worker until disconnect has completed.
They verify that commands and responses are discarded before the request
callback, responses are discarded even without a pending request, and another
session's queued response remains available for transmission.

A2DP lifecycle cases use a real connection-pool slot and the public A2DP APIs.
They attempt both outgoing reconnect and incoming accept while discovery waits
for a PDU, and retry reconnect while its synchronous error callback is blocked.
Neither path may clear the old request storage until the entire A2DP call has
unwound. Afterward the slot must be reusable and the signalling pool intact.
Additional cases cover accept/connect reservation cleanup, requests from the
connected callback before connect returns, discovery continuation before its
original submission returns, and retry from a synchronous discovery error
callback. Lifecycle references must not act as a session-wide request busy flag.

New signalling sessions remain reserved until connected or disconnected,
including an accept failure before channel initialization. The outgoing connect
call retains its own reference until it returns, even if a signalling callback
has already run. For an incoming media channel, A2DP requires a pending SEP in
the existing signalling session. Unsolicited or duplicate media connections are
rejected without a signalling disconnect notification or an additional
initialization reference.
