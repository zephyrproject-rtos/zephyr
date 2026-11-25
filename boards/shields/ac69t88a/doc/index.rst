.. _ac69t88a:

Microchip AC69T88A 5" 4-Lane LVDS WVGA LCD Display Module
#########################################################

Overview
********

The AC69T88A is a Microchip 5-inch TFT display module with a resolution of
800 x 480 (WVGA) and a 4-lane LVDS interface, made for the Microchip MPU
Curiosity boards. It carries a Sitronix ST7262 panel driver, a MIC2289 white
LED backlight driver and an mXT336UD maXTouch capacitive touch controller.

.. figure:: ac69t88a.webp
   :align: center
   :alt: AC69T88A display module, control board side

   AC69T88A, control board side (Credit: Microchip Technology)

More information about the module can be found on the `AC69T88A product
page`_ and in the `AC69T88A user guide`_.

The shield configures the display only: the SoC's XLCDC LCD controller and
LVDSC LVDS controller, with the panel timings (60 Hz, 28.49 MHz pixel clock) and 24-bit
JEIDA mapping, the module power and the backlight. The touch controller is not
configured. The backlight is switched on or off (full brightness):
:c:func:`display_set_brightness` has no effect, as the backlight driver's
control pin is not driven by the XLCDC's PWM.

Connector
*********

The module plugs into the board's 30-pin LVDS FPC connector, described by a
:dtcompatible:`microchip,mpu-lvds-connector` node labeled
``mchp_lvds_connector``. The shield uses these of its pins (connector pin
numbers and signal names from the `AC69T88A user guide`_, Table 3-1):

+-----+-------------------+-------------------------------------------------+
| Pin | Signal            | Use in the shield                               |
+=====+===================+=================================================+
| 6   | LCD_MODULE_EN     | Module 3.3 V regulator enable: a                |
|     |                   | ``regulator-fixed``, on at boot                 |
+-----+-------------------+-------------------------------------------------+
| 14  | LCD_BACKLIGHT_PWM | Backlight driver enable, ``backlight-gpios`` of |
|     |                   | the XLCDC: on when the display is unblanked     |
+-----+-------------------+-------------------------------------------------+

LCD_DISP (pin 7) and LCD_MODULE_NRST (pin 8) are not driven by the shield.
The touch controller's MXT_IRQ (pin 13) and I2C bus (pins 10 and 11) are not
used.

Pin Assignments on the SAMA7D65 Curiosity
=========================================

+-------------------+------------------------+
| Signal            | PIO                    |
+===================+========================+
| LCD_MODULE_EN     | PB18                   |
+-------------------+------------------------+
| MXT_IRQ           | PB16                   |
+-------------------+------------------------+
| LCD_BACKLIGHT_PWM | PB14                   |
+-------------------+------------------------+
| LCD_I2C_CLK, DATA | PC6, PC7 (FLEXCOM0)    |
+-------------------+------------------------+

Pin Assignments on the SAM9X75 Curiosity
========================================

Connector J28, from the `SAM9X75 Curiosity user guide`_, Table 3-18:

+-------------------+------------------------+
| Signal            | PIO                    |
+===================+========================+
| LCD_MODULE_EN     | PC30                   |
+-------------------+------------------------+
| MXT_IRQ           | PA20                   |
+-------------------+------------------------+
| LCD_BACKLIGHT_PWM | PC18                   |
+-------------------+------------------------+
| LCD_I2C_CLK, DATA | PA25, PA24 (FLEXCOM6)  |
+-------------------+------------------------+

Requirements
************

This shield can be used with a board that defines the
``mchp_lvds_connector`` node and the SoC's ``xlcdc`` and ``lvdsc`` nodes.
Supported: ``sama7d65_curiosity`` and ``sam9x75_curiosity``.

Programming
***********

Set ``--shield ac69t88a`` when you invoke ``west build``. For example:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/display
   :board: sama7d65_curiosity/sama7d65
   :shield: ac69t88a
   :goals: build

References
**********

.. target-notes::

.. _AC69T88A product page:
   https://www.microchip.com/en-us/development-tool/ac69t88a

.. _AC69T88A user guide:
   https://ww1.microchip.com/downloads/aemDocuments/documents/MPU32/ProductDocuments/UserGuides/AC69T88A-5-inch-LVDS-LCD-Module-Users-Guide-DS50003586.pdf

.. _SAM9X75 Curiosity user guide:
   https://ww1.microchip.com/downloads/aemDocuments/documents/MPU32/ProductDocuments/UserGuides/SAM9X75-Curiosity-User-Guide-DS60001859.pdf
