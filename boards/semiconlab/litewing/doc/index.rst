.. zephyr:board:: litewing

Overview
********

LiteWing is a compact, WiFi-controlled drone based on the ESP32-S3 microcontroller. Designed for hobbyists, makers, and engineers, LiteWing offers a simple yet powerful platform for drone experimentation and development. It is an open-hardware project, making it easy to modify and expand.

See the `LiteWing`_ wiki, the `Schematics`_ and the `Kicad Board Design Files`_ for details.

Hardware
********

- 4x Coreless 720 DC Rotors
- MPU6050 IMU
- 1S 1000-mAh LiPo Cell
- Expansion Interface

   - 1x I2C
   - 1x SPI
   - 2x GPIO

The motors 1-4 are attached to pwm channel 0-3 of ```mcpwm0``` and can be configured in dt overlay:

.. code-block:: dts

   #include <zephyr/dt-bindings/pwm/pwm.h>

   / {
       zephyr,user {
           pwms = <&mcpwm0 0 PWM_HZ(25000) PWM_POLARITY_NORMAL>,
                <&mcpwm0 1 PWM_HZ(25000) PWM_POLARITY_NORMAL>,
                <&mcpwm0 2 PWM_HZ(25000) PWM_POLARITY_NORMAL>,
                <&mcpwm0 3 PWM_HZ(25000) PWM_POLARITY_NORMAL>;
            pwm-names = "motor1", "motor2", "motor3", "motor4";
       };
   };

.. include:: ../../../espressif/common/soc-esp32s3-features.rst
   :start-after: espressif-soc-esp32s3-features

Supported Features
==================

.. zephyr:board-supported-hw::

System Requirements
*******************

.. include:: ../../../espressif/common/system-requirements.rst
   :start-after: espressif-system-requirements

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

.. include:: ../../../espressif/common/building-flashing.rst
   :start-after: espressif-building-flashing

.. include:: ../../../espressif/common/board-variants.rst
   :start-after: espressif-board-variants

Debugging
=========

The USB-C connector goes to the on-board USB-UART bridge. To use the ESP32-S3 built-in
USB-JTAG for debugging, connect a USB cable to the D- (IO19) and D+ (IO20) pins of the
J3 header.

.. include:: ../../../espressif/common/openocd-debugging.rst
   :start-after: espressif-openocd-debugging

References
**********

.. target-notes::

.. _`LiteWing`: https://circuitdigest.com/wiki/litewing/
.. _`Schematics`: https://github.com/Circuit-Digest/LiteWing/blob/main/hardware/LiteWingV2.5C/DroneV2.5C_Schematics.pdf
.. _`Kicad Board Design Files`: https://github.com/Circuit-Digest/LiteWing/tree/be00f916ec33d5a4a76cdd4e53558e346165428c/hardware/LiteWingV2.5C
