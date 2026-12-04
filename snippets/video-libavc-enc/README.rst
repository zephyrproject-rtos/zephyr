.. _snippet-video-libavc-enc:

libavc Video Encoder Snippet (video-libavc-enc)
###############################################

.. code-block:: console

   west build -S video-libavc-enc [...]

Overview
********

This snippet instantiates a software H.264 encoder based on the libavc
library, and selects it as the ``zephyr,videoenc`` :ref:`devicetree` chosen
node. It allows applications and tests using a video encoder to run on any
platform, including :ref:`native_sim <native_sim>` and QEMU.

Requirements
************

The libavc module must be present in the west workspace. The encoder memory is
allocated when the stream starts, by default with ``malloc()``, so
:kconfig:option:`CONFIG_COMMON_LIBC_MALLOC_ARENA_SIZE` must be large enough
for the resolution used, for example about 1.4 MiB for 320x240.
:kconfig:option:`CONFIG_VIDEO_LIBAVC_MEM_ALLOC` selects another source, such as
a dedicated heap.
