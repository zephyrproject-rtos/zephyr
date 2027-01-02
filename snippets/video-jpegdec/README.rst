.. _snippet-video-jpegdec:

JPEGDEC Video Decoder Snippet (video-jpegdec)
#############################################

.. code-block:: console

   west build -S video-jpegdec [...]

Overview
********

This snippet instantiates a software JPEG decoder based on the jpegdec
module, and selects it as the ``zephyr,videodec`` :ref:`devicetree` chosen
node. It allows applications and tests using a JPEG decoder to run on any
platform, including :zephyr:board:`native_sim <native_sim>` and QEMU.

Requirements
************

The jpegdec module must be present in the west workspace.
