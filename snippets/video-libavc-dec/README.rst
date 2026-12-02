.. _snippet-video-libavc-dec:

libavc Video Decoder Snippet (video-libavc-dec)
###############################################

.. code-block:: console

   west build -S video-libavc-dec [...]

Overview
********

This snippet instantiates a software H.264 decoder based on the libavc
library, and selects it as the ``zephyr,videodec`` :ref:`devicetree` chosen
node. It allows applications and tests using a video decoder to run on any
platform with enough memory, including :ref:`native_sim <native_sim>`.

Requirements
************

The libavc module must be present in the west workspace. The decoder memory is
allocated when the stream starts, by default with ``malloc()``, so
:kconfig:option:`CONFIG_COMMON_LIBC_MALLOC_ARENA_SIZE` must be large enough:
see :kconfig:option:`CONFIG_VIDEO_LIBAVC_DEC` for the amount needed.
:kconfig:option:`CONFIG_VIDEO_LIBAVC_MEM_ALLOC` selects another source, such as
a dedicated heap.
