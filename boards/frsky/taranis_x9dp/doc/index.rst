.. zephyr:board:: taranis_x9dp

Overview
********

The FrSky Taranis X9D Plus is an open-source friendly RC transmitter powered by
an STMicroelectronics STM32F205VET6 ARM Cortex-M3 microcontroller.

Hardware
********

- STMicroelectronics STM32F205VET6 (ARM Cortex-M3 @ 120 MHz, 512 KB Flash, 128 KB SRAM)
- 12 MHz external crystal (HSE)
- Dual-color PWM LCD backlight (blue and white)
- 7 user push buttons (Menu, Exit, Page, Plus, Minus, Enter, Power)
- Soft-power latch circuit controlled via GPIO
- USB 2.0 Full-Speed Device interface (Mini-USB)

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Flashing via USB DFU
====================

The STM32F205VET6 features a built-in USB DFU bootloader. To flash an application
using ``dfu-util``:

1. Power off the transmitter completely.
2. Connect the Mini-USB port on the back of the transmitter to your host computer.
3. Flash the built binary using ``dfu-util``:

   .. code-block:: console

      dfu-util -a 0 -s 0x08000000:leave -D build/zephyr/zephyr.bin


References
**********

- `STM32F205VE Datasheet <https://st.com>`_
