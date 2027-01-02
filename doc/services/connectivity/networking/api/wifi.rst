.. _wifi_mgmt:

Wi-Fi Management
################

Overview
========

The Wi-Fi management API is used to manage Wi-Fi networks. It supports below modes:

* IEEE802.11 Station (STA)
* IEEE802.11 Access Point (AP)
* IEEE802.11 P2P (Wi-Fi Direct)

Only personal mode security is supported with below types:

* Open
* OWE
* WEP
* WPA2-PSK
* WPA2-PSK-256
* WPA3-SAE

The Wi-Fi management API is implemented in the ``wifi_mgmt`` module as a part of the networking L2
stack.
Currently, two types of Wi-Fi drivers are supported:

* Networking or socket offloaded drivers
* Native L2 Ethernet drivers

Compiled Features
*****************

To support applications that only require a certain subset of Wi-Fi features, :kconfig:option:`CONFIG_WIFI_USAGE_MODE` can be used
as a hint for drivers to limit the functionality that needs to be compiled in. The following usage hints are available:

 * :kconfig:option:`CONFIG_WIFI_USAGE_MODE_STA` (Connecting to an access point)
 * :kconfig:option:`CONFIG_WIFI_USAGE_MODE_AP` (Being an access point)
 * :kconfig:option:`CONFIG_WIFI_USAGE_MODE_STA_AP` (Both being and connecting to an access point)
 * :kconfig:option:`CONFIG_WIFI_USAGE_MODE_SCAN_ONLY` (Access point SSID scanning only)

.. note::

    Support for a requested usage mode is hardware dependent.

Wi-Fi shell
***********

The Wi-Fi shell provides commands for testing and exploring the Wi-Fi management API through an
interactive interface, without requiring a dedicated application.
Enable the :kconfig:option:`CONFIG_NET_L2_WIFI_SHELL` option to add the ``wifi`` command.

The main Wi-Fi shell subcommands include:

.. list-table:: Wi-Fi shell subcommands
   :header-rows: 1

   * - Subcommand
     - Description
   * - ``scan``
     - Scan for Wi-Fi networks.
   * - ``connect``
     - Connect to a Wi-Fi network.
   * - ``disconnect``
     - Disconnect from a Wi-Fi network.
   * - ``status``
     - Show the Wi-Fi interface status.
   * - ``ranging``
     - Start or cancel FTM ranging and show ranging capabilities, see :ref:`wifi_mgmt_ranging`.
   * - ``location``
     - Get or set the advertised location, see :ref:`wifi_mgmt_ranging`.

Use ``wifi --help`` to list all available subcommands and ``wifi <subcommand> --help`` for
command-specific help.
See :zephyr:code-sample:`wifi-shell` for a sample application that enables the Wi-Fi shell.

.. warning::

   By default, the Wi-Fi shell scan command does not limit scan results. Due to the UART shell
   backend being slow, printing all scan results may cause network management events to be dropped.
   To avoid the warning, adjust :kconfig:option:`CONFIG_NET_MGMT_EVENT_QUEUE_TIMEOUT` or
   :kconfig:option:`CONFIG_NET_MGMT_EVENT_QUEUE_SIZE` if needed.

Wi-Fi PSA crypto supported build
********************************

To enable PSA crypto API supported Wi-Fi build, the :kconfig:option:`CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ALT` and the :kconfig:option:`CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_MBEDTLS_PSA` need to be set.

Wi-Fi feature to crypto mapping
*******************************

For a mapping of Wi-Fi features (WPA3-SAE, DPP, SAE-PK, WPA2-PSK, Enterprise EAP, etc.) to
crypto primitives (bignum, ECDH, TLS, hashes, AES) and which use **Legacy crypto** vs **PSA
crypto**, see the dedicated sub-page:

.. toctree::
   :maxdepth: 1

   wifi_crypto

Wi-Fi Enterprise test: X.509 Certificate management
***************************************************

Wi-Fi enterprise security requires use of X.509 certificates, two methods of installing certificates are supported:

Compile time certificates
-------------------------

Test certificates in PEM format are committed to the repo at :zephyr_file:`samples/net/wifi/test_certs` and the during the
build process the certificates are converted to a C header file that is included by the Wi-Fi shell
module.

If you want to use your own certificates, you can replace the existing certificates with your own certificates in the same directory.

.. code-block:: bash

    $ export WIFI_TEST_CERTS_DIR=samples/net/wifi/test_certs/rsa3k
    $ cp client.pem $WIFI_TEST_CERTS_DIR
    $ cp client-key.pem $WIFI_TEST_CERTS_DIR
    $ cp ca.pem $WIFI_TEST_CERTS_DIR
    $ cp client2.pem $WIFI_TEST_CERTS_DIR
    $ cp client-key2.pem $WIFI_TEST_CERTS_DIR
    $ cp ca2.pem $WIFI_TEST_CERTS_DIR
    $ west build -p -b <board> samples/net/wifi -S wifi-enterprise

For RSA 2048-bit certificates, use ``rsa2k_no_des``.

.. code-block:: bash

    $ export WIFI_TEST_CERTS_DIR=samples/net/wifi/test_certs/rsa2k_no_des

or you can set the :envvar:`WIFI_TEST_CERTS_DIR` environment variable to point to the directory containing your certificates.

.. code-block:: bash

    $ west build -p -b <board> samples/net/wifi -S wifi-enterprise -- -DWIFI_TEST_CERTS_DIR=<path_to_your_certificates>

Run time certificates
---------------------

The Wi-Fi shell module uses TLS credentials subsystem to store and manage the certificates. The certificates can be added at runtime using the shell commands, see :ref:`tls_credentials_shell` for more details.
The sample or application need to enable the :kconfig:option:`CONFIG_WIFI_SHELL_RUNTIME_CERTIFICATES` option to use this feature.

To facilitate installation of the certificates, a helper script is provided, see below for usage.

.. code-block:: bash

    $ ./scripts/utils/wifi_ent_cert_installer.py -p samples/net/wifi/test_certs/rsa2k_no_des

The script will install the certificates to the TLS credentials store in the device over UART and using TLS credentials shell commands.


To initiate a Wi-Fi connection using enterprise security, use one of the following commands depending on the EAP method:

* EAP-TLS

  .. code-block:: console

     uart:~$ wifi connect -s <SSID> -c <channel> -k 7 -w 2 -a <Anonymous identity> --key1-pwd <Password EAP phase1> --key2-pwd <Password EAP phase2>

* EAP-TTLS-MSCHAPV2

  .. code-block:: console

     uart:~$ wifi connect -s <SSID> -c <channel> -k 14 -K <Private key Password> --eap-id1 <Client Identity> --eap-pwd1 <Client Password> -a <Anonymous identity>

* EAP-PEAP-MSCHAPV2

  .. code-block:: console

     uart:~$ wifi connect -s <SSID> -c <channel> -k 12 -K <Private key Password> --eap-id1 <Client Identity> --eap-pwd1 <Client Password> -a <Anonymous identity>

Server certificate is also provided in the same directory for testing purposes.
Any AAA server can be used for testing purposes, for example, ``FreeRADIUS`` or ``hostapd``.

Server certificate domain name verification
-------------------------------------------

The authentication server’s identity is verified by validating the domain name in the X.509 certificate received from the server, using the ``Common Name`` (CN) field.

* Exact domain match — Verifies that the certificate’s CN exactly matches the specified domain.

* Domain suffix match — Allows a certificate whose CN ends with the specified domain suffix.

To initiate a Wi-Fi connection using enterprise security with server certificate validation, use one of the following commands, depending on the desired validation mode:

* Exact domain match

  .. code-block:: console

     wifi connect -s <SSID> -c <channel> -k 12 -K <Private key Password> -e <Domain match>

* Domain suffix match

  .. code-block:: console

     wifi connect -s <SSID> -c <channel> -k 12 -K <Private key Password> -x <Domain suffix name>

Certificate requirements for EAP methods
----------------------------------------

Different EAP methods have varying client-side certificate requirements, as outlined below:

* EAP-TLS - Requires both a client certificate (and its private key) and a CA certificate on the client.
            The client authenticates itself to the server using its certificate.

* EAP-TTLS-MSCHAPV2 - Requires only the CA certificate on the client.
                      The client authenticates to the server using a username and password <MSCHAPV2> inside the TLS tunnel.
                      No client certificate is needed.

* EAP-PEAP-MSCHAPV2 - Requires only the CA certificate on the client.
                      Like TTLS, the client uses a username and password <MSCHAPV2> inside the TLS tunnel and does not require a client certificate.

.. note::

    The certificates are for testing purposes only and should not be used in production.
    They are generated using `FreeRADIUS raddb <https://github.com/FreeRADIUS/freeradius-server/tree/master/raddb/certs>`_ scripts.

.. note::

    When using TLS credentials subsystem, by default the volatile backend i.e., :kconfig:option:`CONFIG_TLS_CREDENTIALS_BACKEND_VOLATILE` is chosen. When using the volatile backend, the certificates are stored in RAM and are lost on reboot, so the certificates need to be installed again after reboot. As an alternative, the PS (protected storage) backend i.e., :kconfig:option:`CONFIG_TLS_CREDENTIALS_BACKEND_PROTECTED_STORAGE` can be used to store the certificates in the non-volatile storage.

How to Generate Test Certificates Using FreeRADIUS
--------------------------------------------------

The test certificates in ``samples/net/wifi/test_certs/rsa2k_no_des`` are generated using the `FreeRADIUS raddb/certs scripts <https://github.com/FreeRADIUS/freeradius-server/tree/master/raddb/certs>`_. You can generate your own certificates for testing as follows:

1. **Prerequisites**
   - Install OpenSSL and GNU Make.
   - Download the `FreeRADIUS raddb/certs directory <https://github.com/FreeRADIUS/freeradius-server/tree/master/raddb/certs>`_.

2. **Edit the Makefile**
   In the ``raddb/certs`` directory, edit the ``Makefile`` to add ``-nodes`` to the OpenSSL commands for server and client keys. This ensures the private keys are not password-protected (Zephyr Wi-Fi shell does not support private key passwords):

   ::

     $(OPENSSL) req -new -out server.csr -keyout server.key -nodes -config ./server.cnf
     $(OPENSSL) req -new -out client.csr -keyout client.key -nodes -config ./client.cnf

3. **(Optional) Edit the .cnf files**
   Customize ``server.cnf`` and ``client.cnf`` as needed for your environment.

4. **Generate Certificates**
   Run the following commands in the ``raddb/certs`` directory:

   ::

     make destroycerts
     make server
     make client

5. **Rename Files for Zephyr**
   Match the filenames used in Zephyr samples:

   +-------------------+---------------------+
   | FreeRADIUS Output | Zephyr Sample Name  |
   +===================+=====================+
   | ca.pem            | ca.pem              |
   | server.key        | server-key.pem      |
   | server.pem        | server.pem          |
   | client.key        | client-key.pem      |
   | client.pem        | client.pem          |
   +-------------------+---------------------+

6. **Copy the files**
   Place the renamed files in your Zephyr project's certificate directory (e.g., ``samples/net/wifi/test_certs/rsa2k_no_des``).
   Encrypt private keys with AES (PBES2), not DES; see the existing ``rsa2k_no_des`` keys for reference.

.. note::
   These certificates are for testing only and should not be used in production.

.. _wifi_mgmt_p2p:

Wi-Fi P2P (Wi-Fi Direct)
************************

Wi-Fi P2P or Wi-Fi Direct enables devices to communicate directly with each other without requiring
a traditional access point. This feature is particularly useful for device-to-device communication
scenarios.

To enable and build with Wi-Fi P2P support:

.. code-block:: bash

    $ west build -p -b <board> samples/net/wifi/shell -- -DCONFIG_WIFI_NM_WPA_SUPPLICANT_P2P=y

Wi-Fi NAN (Neighbor Awareness Networking)
*****************************************

Wi-Fi NAN (Neighbor Awareness Networking), also known as Wi-Fi Aware, enables devices to discover
services and communicate with nearby devices without requiring a traditional access point or Internet
connection. This feature uses a publish-subscribe model where devices can publish services or
subscribe to discover services from nearby peers.

To enable and build with Wi-Fi NAN support:

.. code-block:: bash

    $ west build -p -b <board> samples/net/wifi/shell -- -DCONFIG_WIFI_NM_WPA_SUPPLICANT_NAN=y

External PMKSA cache
********************

The PMKSA cache API has independent import and export controls.
:kconfig:option:`CONFIG_WIFI_MGMT_PMKSA_IMPORT` enables capable backends to
consume entries supplied in :c:struct:`wifi_connect_req_params`.
:kconfig:option:`CONFIG_WIFI_MGMT_PMKSA_EXPORT` enables indexed enumeration
with :c:macro:`NET_REQUEST_WIFI_PMKSA_GET`.

Supplying entries when import is disabled makes ``CONNECT`` return
``-ENOTSUP`` without invoking the backend. When import is enabled, entries are
best-effort hints. A backend skips invalid, expired, or unsupported entries,
including entries whose supplicant address does not match
the interface. Import failure does not prevent normal association. A backend
that cannot determine cache usage reports ``UNKNOWN``; ``MISS`` means that
cache use was attempted but full authentication was required.

The intended lifecycle is:

* :c:macro:`NET_EVENT_WIFI_PMKSA_CACHE_ADDED` -> mark the identified SSID and
  BSSID dirty.
* Successful ``CONNECT`` -> enumerate the backend cache and copy entries to
  protected storage.
* Power removal -> deduct trusted elapsed time or discard the records.
* Next ``CONNECT`` -> supply the aged array in
  :c:struct:`wifi_connect_req_params`.
* :c:macro:`NET_EVENT_WIFI_PMKSA_CACHE_REMOVED` -> delete the stored entry
  identified by SSID and BSSID.
* Credential, station-MAC, or policy change -> issue
  :c:macro:`NET_REQUEST_WIFI_PMKSA_FLUSH_EXTERNAL` and delete stored records.

A cache event can have an ``ssid_length`` of zero if the backend can no longer
resolve the profile. The BSSID remains available to identify the cache entry.

A GET before a connected station profile exists returns ``-ENOTCONN``. On
``-ENOENT``, ``entry_count`` contains the current cache size. Enumeration is
best effort because the cache can change between requests; an event during
enumeration can cause duplicates or gaps, so applications that need a fresh
snapshot should restart enumeration.

Export exposes raw PMKs, which are credential-equivalent secrets. Applications
must use protected storage, avoid logging them, and promptly wipe temporary
copies. The transfer object is an API object, not a disk format. CONNECT
supplies profile identity, and the backend assigns its runtime network context,
so the public record contains neither SSID nor ``network_ctx``.

The :c:enum:`wifi_akm_suite` values are canonical 32-bit OUI-plus-suite-type
selectors. They are distinct from :c:enum:`wifi_security_type`, which does not
identify one negotiated AKM.

.. _wifi_mgmt_ranging:

Wi-Fi Ranging (FTM) and Location
********************************

The Wi-Fi management API can measure the distance to peers using Fine Timing Measurement (FTM,
IEEE 802.11mc) and, optionally, 802.11az ranging, and can exchange location information (LCI and
civic) with them. Ranging is requested with :c:macro:`NET_REQUEST_WIFI_RANGING_START`; per-peer
results are reported with :c:macro:`NET_EVENT_WIFI_RANGING_RESULT` and the end of a session with
:c:macro:`NET_EVENT_WIFI_RANGING_DONE`. The driver allocates the non-zero session id and
returns it in ``wifi_ranging_params.session_id``; it identifies the session in events and in
:c:macro:`NET_REQUEST_WIFI_RANGING_CANCEL`. Support for ranging is driver dependent.

The features are selected with the following options:

* :kconfig:option:`CONFIG_WIFI_MGMT_RANGING` enables ranging, with
  :kconfig:option:`CONFIG_WIFI_MGMT_RANGING_INITIATOR` and
  :kconfig:option:`CONFIG_WIFI_MGMT_RANGING_RESPONDER` selecting the roles.
* :kconfig:option:`CONFIG_WIFI_MGMT_LOCATION` enables location, with
  :kconfig:option:`CONFIG_WIFI_MGMT_LOCATION_LCI` and
  :kconfig:option:`CONFIG_WIFI_MGMT_LOCATION_CIVIC` selecting the report formats. It is
  independent of ranging.

With the Wi-Fi shell, ranging and location are used as follows:

.. code-block:: console

   wifi ranging caps
   wifi ranging responder enable
   wifi ranging start --peer 00:11:22:33:44:55 --band 5 --channel 36 --bandwidth 80
   wifi ranging cancel <session id>
   wifi location self get

API Reference
*************

.. doxygengroup:: wifi_mgmt
