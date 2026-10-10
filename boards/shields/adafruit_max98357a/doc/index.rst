.. _adafruit_max98357a:

Adafruit MAX98357A Shield
#########################

Overview
********

The `Adafruit MAX98357A I2S Class-D Mono Amplifier Shield`_ breakout carries the
`Analog Devices MAX98357A`_, a PCM input class D mono amplifier with no control bus. It drives a
4 ohm or 8 ohm speaker from a 2.5 V to 5.5 V supply.

.. figure:: adafruit_max98357a.webp
   :align: center
   :alt: Adafruit MAX98357A Shield

   Adafruit MAX98357A I2S Class-D Mono Amplifier (Image courtesy of Adafruit, taken from the
   `Adafruit MAX98357A I2S Class-D Mono Amplifier Shield`_ guide)

Requirements
************

The breakout has no board connector; its pins are wired to the I2S signals of the host board.
The board must define a ``zephyr_i2s`` node label for the I2S controller it exposes, and the
controller must generate the bit and word clocks (controller mode). See :ref:`shields` for more
details.

Pin Assignments
===============

+------------+-----------------------------------------------+
| Shield Pin | Function                                      |
+============+===============================================+
| Vin        | Supply, 2.5 V to 5.5 V                        |
+------------+-----------------------------------------------+
| GND        | Ground                                        |
+------------+-----------------------------------------------+
| LRC        | I2S word select                               |
+------------+-----------------------------------------------+
| BCLK       | I2S bit clock                                 |
+------------+-----------------------------------------------+
| DIN        | I2S serial data                               |
+------------+-----------------------------------------------+
| SD         | Shutdown and channel select [1]_              |
+------------+-----------------------------------------------+
| GAIN       | Amplifier gain select [2]_                    |
+------------+-----------------------------------------------+

The speaker connects to the two screw terminals. The output is bridge tied, so neither
terminal may be connected to ground.

.. [1] Left unconnected with a 5 V supply, the amplifier plays the (left + right) / 2 mix.
       Connect SD to a GPIO and set ``sdmode-gpios`` to let the driver switch the amplifier
       on and off.

.. [2] Left unconnected, the gain is 9 dB. Connect GAIN to a GPIO and set ``gain-gpios`` to
       select the gain through the output volume property.

On :zephyr:board:`uedx32480035e_wb_a` the I2S signals are LRC on GPIO7, BCLK on GPIO6 and
DIN on GPIO5.

Programming
***********

Set ``--shield adafruit_max98357a`` when you invoke ``west build``. The shield sets the
``i2s-tx0`` alias and the ``audio_codec`` node label used by the
:zephyr:code-sample:`i2s_codec` sample, which plays a sine wave through the amplifier:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/i2s/i2s_codec
   :board: uedx32480035e_wb_a/esp32s3/procpu
   :shield: adafruit_max98357a
   :goals: build flash
   :compact:

See :dtcompatible:`maxim,max98357a` for the devicetree properties of the amplifier.

.. _Adafruit MAX98357A I2S Class-D Mono Amplifier Shield:
   https://learn.adafruit.com/adafruit-max98357-i2s-class-d-mono-amp

.. _Analog Devices MAX98357A:
   https://www.analog.com/en/products/max98357a.html
