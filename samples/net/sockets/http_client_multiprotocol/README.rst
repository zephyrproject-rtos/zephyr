.. zephyr:code-sample:: sockets-http-client-multiprotocol
   :name: Multiprotocol HTTP Client
   :relevant-api: http_client_multiprotocol tls_credentials

   Fetch and upload resources over HTTP/2 or HTTP/1.1, with and without TLS.

Overview
********

This sample uses the :ref:`multiprotocol HTTP client <http_client_multiprotocol_interface>`
over HTTP/2 or HTTP/1.1, in two parts:

* A synchronous session, with a GET request and a PUT request whose body is
  streamed through the payload callback.
* An asynchronous session, with three GET requests and their responses
  delivered through the callback. Over HTTP/2 the requests are sent back to
  back and the responses are interleaved on one connection; over HTTP/1.1 each
  request waits for the response to the one before.

Built with the ``tls.conf`` Kconfig fragment, it does the same over HTTPS. The
server has to accept PUT requests for the upload to be answered with success.

The source code for this sample application can be found at:
:zephyr_file:`samples/net/sockets/http_client_multiprotocol`.

Requirements
************

- :ref:`networking_with_host`
- An HTTP server for the version in use. In the clear, the server listens on
  port 8080, and for HTTP/2 has to accept it with prior knowledge; over TLS,
  it listens on port 4443 with the ``https-server.pem`` certificate from the
  `net-tools`_ project, which the sample trusts for the host name
  ``localhost``, and for HTTP/2 has to offer ``h2`` through ALPN.

Building and Running
********************

Build and run the sample on a supported board, or on ``native_sim`` as
described in :ref:`networking_with_native_sim`:

.. zephyr-app-commands::
   :zephyr-app: samples/net/sockets/http_client_multiprotocol
   :board: native_sim
   :goals: run
   :compact:

Add the ``tls.conf`` Kconfig fragment for HTTPS:

.. zephyr-app-commands::
   :zephyr-app: samples/net/sockets/http_client_multiprotocol
   :board: native_sim
   :conf: "prj.conf tls.conf"
   :goals: run
   :compact:

The sample uses HTTP/2 by default. Add the ``http1.conf`` Kconfig fragment,
which builds the client without HTTP/2, for HTTP/1.1:

.. zephyr-app-commands::
   :zephyr-app: samples/net/sockets/http_client_multiprotocol
   :board: native_sim
   :conf: "prj.conf http1.conf"
   :goals: run
   :compact:

The server address is taken from the ``CONFIG_NET_CONFIG_PEER_IPV4_ADDR``
option in :file:`prj.conf`.

.. _`net-tools`: https://github.com/zephyrproject-rtos/net-tools
