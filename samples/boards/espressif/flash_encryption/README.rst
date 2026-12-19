.. zephyr:code-sample:: esp32-flash-encryption
   :name: Flash Encryption

   Encrypt/decrypt data stored in flash memory using ESP32 flash encryption feature.

Overview
********

Flash encryption is intended for encrypting the contents of the ESP32's off-chip flash memory.
Once this feature is enabled, firmware is flashed as plaintext and then the data is encrypted
in place on the first boot. As a result, physical readout of flash will not be sufficient to
recover most flash contents. This is a hardware feature that can be enabled in MCUboot build process
and is an additional security measure beyond MCUboot existent features.

The following flash encryption modes are available:

* Development Mode

   Recommended for use ONLY DURING DEVELOPMENT, as it does not prevent modification and
   readout of encrypted flash contents.

* Release Mode

   Recommended for manufacturing and production to prevent physical readout of encrypted flash
   contents. When release mode is selected..

With flash encryption enabled, the bootloader partition and every ``status = "okay"`` sibling
of ``boot_partition`` in the flash devicetree (image slots, scratch, storage, and any other
enabled flash partitions under the same parent) are encrypted by default.

For more details, check `ESP32 Flash Encryption`_ and the Hardware Flash
Encryption section of your board's documentation (:ref:`boards-espressif`).

What the sample does
********************

The sample exercises the Espressif flash driver under hardware flash encryption
using the ``storage_partition``. Board overlays set ``write-block-size = <32>``
(required for encrypted writes). Sysbuild applies the same overlay to MCUboot.

After a short aligned encrypt/decrypt demo, it runs unaligned write and erase
cases and verifies that data outside the operation window is preserved.

Write cases (sector-relative, including spans across a sector boundary):

* Head - write from sector start with a non-sector-aligned length
* Middle - write entirely inside a sector
* Tail - write ending at sector end from an unaligned start
* Cross-sector - write spanning the end of one sector into the next

Erase cases:

* Preserve tail - erase from sector start
* Preserve head - erase through sector end
* Preserve head and tail - erase a middle window
* Cross-sector - erase spanning two sectors
* Cross-sector with middle - erase that also covers a full interior sector
  (encrypted ``0xFF`` refill path)

For each unaligned case the log prints ``address`` / ``length``, then one
contiguous dump that includes a short preserved head and/or tail around the
operation window when present. The dump shows:

* plaintext (expected bytes)
* ciphertext (``esp_flash_read``, no decrypt)
* decrypted readback (``flash_read``)

Log lines label which dump bytes are the preserved head, the operation window,
and the preserved tail. Each case ends with ``PASS`` or an error; the sample
finishes with ``flash encryption sample: all tests passed`` on success.

Software Requirements
*********************

The following Python modules are required when building flash encryption sample:

* cryptography
* imgtool>=1.9.0

Setup
*****

This sample does not enable flash encryption by itself. Build with MCUboot and
Espressif flash-encryption sysbuild options as described in the Hardware Flash
Encryption section of your board's documentation (:ref:`boards-espressif`).

.. warning::
  When enabling the Flash Encryption, user can encrypt the content either using a device
  generated key (remains unknown and unreadable) or a host generated key (owner is responsible
  for keeping the key private and safe as .bin file). After the flash encryption gets enabled
  through eFuse burning on the device, all read and write operations are decrypted/encrypted
  in runtime.


Supported SoCs
**************

The following SoCs are supported by this sample code so far:

* All Espressif SoCs with Hardware Flash Encryption capability.

With flash encryption, the default configured MCUboot does not fit the default boot
partition on some SoCs (ESP32-C5, ESP32-S31, ESP32-P4 and ESP32-S2 with virtual eFuses).
To fit the boot partition, you can either enlarge the ``boot_partition`` in the board's
devicetree, or reduce the MCUboot size by configuring the bootloader with different signature
type and logging options.
For example, you can add ``-DSB_CONFIG_BOOT_SIGNATURE_TYPE_ECDSA_P256=y`` to the build, and
on ESP32-P4 and ESP32-S31 also add ``-Dmcuboot_CONFIG_LOG=n``,
``-Dmcuboot_CONFIG_PRINTK=n`` and ``-Dmcuboot_CONFIG_ESP_HAL_EARLY_LOG_LEVEL=1``.

Building and Running
********************

Make sure you have your board connected over USB port.

.. code-block:: console

   west build -b esp32_devkitc/esp32/procpu samples/boards/espressif/flash_encryption --sysbuild \
     -DSB_CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION=y \
     -DSB_CONFIG_SOC_FAMILY_ESPRESSIF_FLASH_ENCRYPTION_DEVELOPMENT=y
   west flash

MCUboot size and ``boot_partition``
===================================

Enabling flash encryption and related options increases the MCUboot image.
Depending on that configuration, the binary can exceed the board's default
``boot_partition``. Prefer enlarging ``boot_partition`` (and adjusting later
partitions) so production builds keep a full-featured bootloader. Alternatively,
reduce MCUboot size (for example signature type or logging) until it fits.
Sysbuild rejects an oversized MCUboot binary at build time.

Twister configurations in :file:`tests.yaml` cover release and virtual eFuse
builds. Virtual eFuse scenarios set
``SB_CONFIG_SOC_FAMILY_ESPRESSIF_EFUSE_VIRTUAL`` and
``SB_CONFIG_SOC_FAMILY_ESPRESSIF_EFUSE_VIRTUAL_KEEP_IN_FLASH`` so hardware
runs do not burn eFuses. On boards where the default partition map is kept,
the suite trims MCUboot instead of growing partitions - for example:

* ESP32-C5 (and ESP32-S2 for virtual):
  ``sample.boards.espressif.flash_encryption.sysbuild.release.ecdsa`` /
  ``...sysbuild.virtual.ecdsa`` select ECDSA-P256 so MCUboot fits.
* ESP32-P4 and ESP32-S31: ``...sysbuild.virtual.ecdsa.trim`` selects
  ECDSA-P256 and trims MCUboot logging (``mcuboot_CONFIG_LOG=n``,
  ``mcuboot_CONFIG_PRINTK=n``, and
  ``mcuboot_CONFIG_ESP_HAL_EARLY_LOG_LEVEL=1``).

Sample Output
=============

To check the output of this sample, run ``west espressif monitor`` or any other serial
console program (e.g., minicom, putty, screen, etc).
This example uses ``west espressif monitor``, which automatically detects the serial
port at ``/dev/ttyUSB0``:

.. code-block:: console

   $ west espressif monitor

The first case programs 32 aligned bytes in ``storage_partition`` and prints
plaintext, ciphertext, and decrypted readback so ciphertext does not match the
plaintext pattern while ``flash_read`` restores it (with virtual eFuses flash
stays plaintext, so both dumps match). Later cases log unaligned
write/erase windows (with surrounding bytes) and ``PASS`` when verification
succeeds.

.. code-block:: console

   *** Booting Zephyr OS ***
   [00:00:00.000,000] <inf> flash_encryption: --------
   [00:00:00.000,000] <inf> flash_encryption: aligned write: program 32 aligned bytes, show encrypt vs decrypt
   [00:00:00.000,000] <inf> flash_encryption: aligned write: address=0x3b0000 length=32
   [00:00:00.000,000] <inf> flash_encryption: aligned write: plaintext
                                            00 01 02 03 04 05 06 07  08 09 0a 0b 0c 0d 0e 0f |........ ........
                                            10 11 12 13 14 15 16 17  18 19 1a 1b 1c 1d 1e 1f |........ ........
   [00:00:00.000,000] <inf> flash_encryption: aligned write: ciphertext (raw flash)
                                            9a 06 93 76 12 cb 0f 7e  ec c5 12 6f 64 db d1 ff |...v...~ ...od...
                                            08 e6 be 0c cd 06 6d ad  7d 55 3d 57 bf b7 be 0a |......m. }U=W....
   [00:00:00.000,000] <inf> flash_encryption: aligned write: decrypted readback
                                            00 01 02 03 04 05 06 07  08 09 0a 0b 0c 0d 0e 0f |........ ........
                                            10 11 12 13 14 15 16 17  18 19 1a 1b 1c 1d 1e 1f |........ ........
   ...
   [00:00:00.000,000] <inf> flash_encryption: write unaligned middle: PASS
   ...
   [00:00:00.000,000] <inf> flash_encryption: erase preserve head and tail: PASS
   ...
   [00:00:00.000,000] <inf> flash_encryption: flash encryption sample: all tests passed


.. _ESP32 Flash Encryption:
   https://docs.espressif.com/projects/esp-idf/en/latest/esp32/security/flash-encryption.html
