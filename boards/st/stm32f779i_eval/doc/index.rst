.. zephyr:board:: stm32f779i_eval

Overview
********

The STM32F779I-EVAL board is an evaluation platform for the STM32F779NIH6
microcontroller.

The ST B-LCD40-DSI1 shield can be connected to the board's MIPI DSI interface.
Build an application with the shield using:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/display
   :board: stm32f779i_eval
   :shield: st_b_lcd40_dsi1_mb1166
   :goals: build

Hardware
********

- STM32F779NIH6 Arm® Cortex®‑M7 microcontroller, up to 216 MHz
- 2 MiB flash, 512 KiB SRAM, 16 KiB instruction TCM, and 4 KiB backup SRAM
- Hardware cryptographic acceleration for AES, DES/TDES, HASH, and HMAC
- 32 MiB external SDRAM
- USART1 console
- 8-bit DCMI camera interface
- LTDC and MIPI DSI display interfaces

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The board can be flashed with STM32CubeProgrammer. For
example, build and flash the :zephyr:code-sample:`hello_world` application:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: stm32f779i_eval
   :goals: build flash

.. _stm32f779i-eval website:
   https://www.st.com/en/evaluation-tools/stm32f779i-eval.html

.. _stm32f779i-eval board User Manual:
   https://www.st.com/resource/en/user_manual/dm00276570.pdf

.. _STM32F779NIH6 on www.st.com:
   https://www.st.com/en/microcontrollers-microprocessors/stm32f779ni.html

.. _STM32F76xxx reference manual:
   https://www.st.com/resource/en/reference_manual/rm0410-stm32f76xxx-and-stm32f77xxx-advanced-armbased-32bit-mcus-stmicroelectronics.pdf
