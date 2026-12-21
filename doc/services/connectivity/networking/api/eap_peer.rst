.. _eap_peer_interface:

EAP peer
########

.. contents::
    :local:
    :depth: 2

Overview
********

The EAP peer library implements the peer side of the Extensible Authentication Protocol
(:rfc:`3748`). It is enabled with :kconfig:option:`CONFIG_EAP_PEER`.

The library does not send or receive anything on its own. The layer that transports EAP hands
every received packet to :c:func:`net_eap_peer_input` and sends the response:

.. code-block:: c

   static const struct net_eap_peer_config config = {
           .identity = "device@example.com",
   };
   static struct net_eap_peer peer;

   static uint8_t resp[1024];
   static size_t resp_len;

   void transport_init(void)
   {
           net_eap_peer_init(&peer, &config);
   }

   void transport_receive(const uint8_t *pkt, size_t len)
   {
           switch (net_eap_peer_input(&peer, pkt, len, resp, sizeof(resp), &resp_len)) {
           case NET_EAP_PEER_RESPONSE:
           case NET_EAP_PEER_REPEAT:
                   transport_send(resp, resp_len);
                   break;
           case NET_EAP_PEER_SUCCESS:
                   /* Authenticated */
                   break;
           case NET_EAP_PEER_FAILURE:
                   /* Rejected */
                   break;
           default:
                   break;
           }
   }

The response is kept by the caller: :c:enumerator:`NET_EAP_PEER_REPEAT` asks for the last one to be
sent again.

Authentication methods are registered with :c:macro:`NET_EAP_PEER_METHOD_DEFINE`. An EAP Success is
only accepted after a method completed.

EAP-TLS
*******

:kconfig:option:`CONFIG_EAP_PEER_TLS` adds EAP-TLS (:rfc:`5216`) with TLS 1.2. The security tags
of the peer configuration refer to its
:ref:`TLS credentials <sockets_tls_credentials_subsys>`:

.. code-block:: c

   static const sec_tag_t sec_tags[] = { CA_TAG, DEVICE_TAG };

   static const struct net_eap_peer_config config = {
           .identity = "device@example.com",
           .sec_tags = sec_tags,
           .sec_tag_count = ARRAY_SIZE(sec_tags),
           .server_name = "radius.example.com",
   };

* A CA certificate is required, the certificate of the server has to chain to it.
* The certificate of the peer comes with its private key, as key data or as the identifier of a
  PSA key.
* Without ``server_name``, every server certificate issued by the CA is accepted.

The validity period of the server certificate is only checked with
:kconfig:option:`CONFIG_MBEDTLS_HAVE_TIME_DATE` and a clock that is set before the authentication.

API Reference
*************

.. doxygengroup:: eap_peer
