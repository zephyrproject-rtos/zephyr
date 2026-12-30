.. zephyr:code-sample:: lvgl-gestures
   :name: LVGL gesture playground
   :relevant-api: display_interface input_interface

   Demonstrate multi-touch gestures with an LVGL pointer input device.

Overview
********

The Gesture Lab uses two-finger pinch to zoom the marker, rotation to turn it,
and two-finger swipes to move the card. The status line shows the recognized
gesture and its value. Use the Reset button to restore the initial layout.

Requirements
************

* A display and a multi-touch input device selected by ``zephyr,display`` and
  ``zephyr,touch``.
* Configure the touch driver for at least two contact points. For example, the
  GT911 driver defaults to one contact and needs
  ``CONFIG_INPUT_GT911_MAX_TOUCH_POINTS=2``.

Building and Running
********************

Build for the mimxrt1060_evk with the RK043FN66HS CTG shield:

.. code-block:: console

   west build -p always -d build -b mimxrt1060_evk/mimxrt1062/qspi \
     --shield rk043fn66hs_ctg samples/modules/lvgl/gestures -- \
     -DCONFIG_INPUT_GT911_MAX_TOUCH_POINTS=2

Gesture thresholds are sample Kconfig options. Override them in a board-specific
``.conf`` file or with ``-DCONFIG_...`` build arguments:

* ``CONFIG_LV_Z_DEMO_GESTURES_PINCH_UP_THRESHOLD`` is the pinch-out scale in percent.
* ``CONFIG_LV_Z_DEMO_GESTURES_PINCH_DOWN_THRESHOLD`` is the pinch-in scale in percent.
* ``CONFIG_LV_Z_DEMO_GESTURES_ROTATION_THRESHOLD`` is the rotation angle in milliradians.

Flash the resulting image to the board and use two fingers on the card.
