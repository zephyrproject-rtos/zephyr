.. zephyr:code-sample:: mchp-xlcdc-layers
   :name: Microchip XLCDC layers
   :relevant-api: mchp_xlcdc_g1_interface display_interface

   Move, fade and scale the hardware layers of the Microchip XLCDC LCD controller.

Overview
********

The XLCDC composes up to four hardware layers into the panel image. This sample
uses three, through the :ref:`display API <display_api>` and the XLCDC's
extended API (:zephyr_file:`include/zephyr/drivers/display/mchp_xlcdc_g1.h`):

- the base layer shows a full-screen gradient, written once;
- OVR1 shows a translucent orange square that moves around and fades in and
  out (:c:func:`mchp_xlcdc_g1_set_position`, :c:func:`mchp_xlcdc_g1_set_alpha`);
- HEO shows a 160 x 120 YCbCr 4:2:2 image of eight color bars, converted to
  RGB and scaled up to three times its size in a window that zooms in and out
  (:c:func:`mchp_xlcdc_g1_heo_display_yuv`,
  :c:func:`mchp_xlcdc_g1_heo_set_window`). Each zoom cycle it goes above or
  below the square (:c:func:`mchp_xlcdc_g1_heo_set_above`).

Each frame waits for the first active row (:c:func:`mchp_xlcdc_g1_wait_row`)
and commits all its changes in one transaction
(:c:func:`mchp_xlcdc_g1_commit_begin`, :c:func:`mchp_xlcdc_g1_commit_end`), so
they are taken at the same start of frame. Every 600 frames the sample logs the
output FIFO underflow and LCDC_ATTRE write counters
(:c:func:`mchp_xlcdc_g1_get_error_counters`): the underflow count should stay
0 and the write count advance once per frame.

Requirements
************

A board with the XLCDC and a supported panel: the :ref:`ac69t88a` on the
SAMA7D65 Curiosity or the SAM9X75 Curiosity.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/boards/microchip/xlcdc_layers
   :board: sama7d65_curiosity/sama7d65
   :shield: ac69t88a
   :goals: build flash

Once the layers are set up, the console shows:

.. code-block:: console

   <inf> xlcdc_layers: XLCDC layers running
