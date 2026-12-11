:orphan:

.. espressif-board-variants

PSRAM usage snippets
====================

The flash and PSRAM sizes of a board are part of its devicetree. On boards with PSRAM,
enable it with :kconfig:option:`CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM`. The snippets under
``snippets/espressif`` then select how the PSRAM is used:

==========================  =========================
Snippet name                Description
==========================  =========================
``espressif-psram-reloc``   Relocate flash to PSRAM
``espressif-psram-wifi``    Wi-Fi buffers in PSRAM
==========================  =========================

To apply a snippet, use the ``-S`` flag with west build:

.. zephyr-app-commands::
   :tool: west
   :zephyr-app: samples/hello_world
   :board: <board>
   :goals: build
   :snippets: espressif-psram-wifi
   :gen-args: -DCONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM=y
   :compact:
