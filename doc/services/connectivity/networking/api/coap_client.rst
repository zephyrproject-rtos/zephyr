.. _coap_client_interface:

CoAP client
###########

.. contents::
    :local:
    :depth: 2

Overview
********

The CoAP client library allows application to send CoAP requests and parse CoAP responses.
The library can be enabled with :kconfig:option:`CONFIG_COAP_CLIENT` Kconfig option.
The application is notified about the response via a callback that is provided to the API
in the request. The CoAP client handles the communication over sockets.
As the CoAP client doesn't create socket it is using, the application is responsible for creating
the socket. Plain UDP or DTLS sockets are supported.

CoAP over TCP
=============

CoAP over reliable transports (TCP/TLS) is also supported as specified in :rfc:`8323`.
Enable it with :kconfig:option:`CONFIG_COAP_CLIENT_TCP`. The TCP client manages
connection setup, CSM (Capabilities and Settings Message) exchange, and signaling
(Ping/Pong, Release, Abort) internally. Unlike the UDP client, the application does not
create the socket — instead it calls :c:func:`coap_client_tcp_connect` with the server
address. See :zephyr:code-sample:`coap-client-tcp` for a usage example.

Sample Usage
************

The following is an example of a CoAP client initialization and request sending:

.. code-block:: c

    static struct coap_client client;
    struct coap_client_request req = { 0 };

    coap_client_init(&client, NULL);

    req.method = COAP_METHOD_GET;
    req.confirmable = true;
    strcpy(req.path, "test");
    req.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN;
    req.cb = response_cb;
    req.payload = NULL;
    req.len = 0;

    /* Sock is a file descriptor referencing a socket, address is the net_sockaddr struct for the
     * destination address of the request or NULL if the socket is already connected.
     */
    ret = coap_client_req(&client, sock, &address, &req, -1);

Before any requests can be sent, the CoAP client needs to be initialized.
After initialization, the application can send a CoAP request and wait for the response.
Currently only one request can be sent for a single CoAP client at a time. There can be multiple
CoAP clients.

The callback provided in the callback will be called in following cases:

- There is a response for the request
- The request failed for some reason

The callback contains a flag ``last_block``, which indicates if there is more data to come in the
response and means that the current response is part of a blockwise transfer. When the
``last_block`` is set to true, the response is finished and the client is ready for the next request
after returning from the callback.

If the server responds to the request, the library provides the response to the
application through the response callback registered in the request structure.
As the response can be a blockwise transfer and the client calls the callback once per each
block, the application should be to process all of the blocks to be able to process the response.

During a blockwise transfer the client compares the ETag option of the received blocks, as
required by :rfc:`7959`. When the resource representation changes in the middle of the transfer,
the transfer is aborted and the callback is invoked with ``result_code`` set to ``-EBADMSG``.
Stricter than the RFC minimum, which only mandates comparing ETags the server provides, the
transfer is also aborted when the ETag option appears or disappears between blocks, as such a
mix of tagged and untagged blocks cannot be verified. The application should discard the partial
data it received and may retry the request.

A response with a critical option other than Block1 and Block2 is rejected, as :rfc:`7252`
requires for unrecognized critical options, and the callback is invoked with ``result_code`` set
to ``-EBADMSG``. This ends the request, and an observation as well: a rejected notification is
answered with a Reset, which removes the observation at the server. A rejected response to a
multicast request is dropped without calling the callback, and the request keeps collecting the
responses of the other servers until its timeout.

The CoAP over TCP client has no Reset to send, so there an observation continues: every rejected
notification is reported with ``-EBADMSG``, and later notifications are delivered as usual.

Resuming a Block2 transfer
==========================

For either UDP or TCP requests, set ``block2_start_offset`` to the byte offset to retrieve and
``block2_size`` to the requested block size in bytes. The size must be a power of two from 16 to
1024, and the offset must be a multiple of that size. The offset divided by the size must fit
the 20-bit Block2 block number. For example, to start at byte 1024 with 128-byte blocks:

.. code-block:: c

    req.block2_start_offset = 1024;
    req.block2_size = 128;

A zero size uses an application-supplied Block2 option, if present, or the client default.
With both fields zero and no Block2 option, the initial request remains unchanged.
An application-supplied Block2 option can also select the initial offset and size; nonzero fields
must agree with that option. Conflicting or invalid settings cause the request to fail with
``-EINVAL``. In TCP, a Block2 option can also request BERT when supported by the peer.
In TCP, the requested size, from ``block2_size`` or a Block2 option, must not exceed
:kconfig:option:`CONFIG_COAP_CLIENT_MESSAGE_SIZE`, so the response fits the receive buffer;
otherwise the request fails with ``-EINVAL``. BERT counts as 1024 bytes.
A starting offset, whether from ``block2_start_offset`` or from a Block2 option, cannot be
combined with a request payload, since a response that follows a Block1 upload is retrieved in
sequence from block 0; such a request fails with ``-EINVAL``.

The callback's ``offset`` identifies the position of each payload in the representation.
The server may negotiate a smaller block size, which the client uses for subsequent requests.
A response to the first request that uses a larger block size than requested fails the request
with ``-EBADMSG``, as does a block whose number does not match the offset the client expects.
In UDP, if a response of the requested size does not fit the receive buffer and is truncated,
the client continues with blocks of the default size. The TCP client has no such fallback.
The callback can inspect the response packet's Block2 option to record the negotiated size for
a later request.

ETags are compared across blocks received in the current exchange, starting with its first
response even when its block number is nonzero. This does not verify data saved by an earlier
exchange: an application resuming a partial download must check that the representation still
matches its saved data, for example by comparing a previously saved ETag.

The following is an example of a very simple response handling function:

.. code-block:: c

    void response_cb(const struct coap_client_response_data *data, void *user_data)
    {
        if (data->result_code >= 0) {
	        LOG_INF("CoAP response from server %d", data->result_code);
                if (data->last_block) {
                        LOG_INF("Last packet received");
                }
        } else {
                LOG_ERR("Error in sending request %d", data->result_code);
        }
    }

CoAP options may also be added to the request by the application. The following is an example of
the application adding a Block2 option to the initial request, to suggest a maximum block size to
the server for a resource that it expects to be large enough to require a blockwise transfer (see
:rfc:`7959` Figure 3: Block-Wise GET with Early Negotiation).

.. code-block:: c

    static struct coap_client client;
    struct coap_client_request req = { 0 };

    coap_client_init(&client, NULL);

    req.method = COAP_METHOD_GET;
    req.confirmable = true;
    strcpy(req.path, "test");
    req.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN;
    req.cb = response_cb;
    req.options[0] = coap_client_option_initial_block2();
    req.num_options = 1;
    req.payload = NULL;
    req.len = 0;

    ret = coap_client_req(&client, sock, &address, &req, -1);

Optionally, the application can register a payload callback instead of providing a payload pointer
for the CoAP upload. In such cases, the CoAP client library will call this callback when preparing
a PUT/POST request, so that the application can provide the payload in blocks, instead of having to
provide a single contiguous buffer with the entire payload. An example callback, providing the
content of the Lorem Ipsum string can look like this:

.. code-block:: c

    static int lorem_ipsum_cb(size_t offset, const uint8_t **payload, size_t *len,
                              bool *last_block, void *user_data)
    {
        size_t data_left;

        if (offset > LOREM_IPSUM_STRLEN) {
            return -EINVAL;
        }

        *payload = LOREM_IPSUM + offset;

        data_left = LOREM_IPSUM_STRLEN - offset;
        if (data_left <= *len) {
            *len = data_left;
            *last_block = true;
        } else {
            *last_block = false;
        }

        return 0;
    }

The callback can then be registered for the PUT/POST request instead of a payload pointer:

.. code-block:: c

    struct coap_client_request req = { 0 };

    req.method = COAP_METHOD_PUT;
    req.confirmable = true;
    strcpy(req.path, "lorem-ipsum");
    req.fmt = COAP_CONTENT_FORMAT_TEXT_PLAIN;
    req.cb = response_cb;
    req.payload_cb = lorem_ipsum_cb,

    ret = coap_client_req(&client, sock, &address, &req, -1);


API Reference
*************

.. doxygengroup:: coap_client

.. doxygengroup:: coap_client_tcp
