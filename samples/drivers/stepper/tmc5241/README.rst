.. zephyr:code-sample:: tmc5241
   :name: TMC5241 stepper
   :relevant-api: stepper_interface

   Move a stepper motor with the TMC5241 ramp generator and react to stall events.

Description
***********

This sample drives a stepper motor with the TMC5241 stepper controller and driver. It reads
back the microstep resolution and shows that an invalid value is rejected, configures and arms
StallGuard, briefly runs the motor in velocity mode, and then ping-pongs it with position-mode
moves of the chip's ramp generator. Every stepper event is logged. It also changes the maximum
velocity at runtime with ``tmc5241_stepper_ctrl_set_max_velocity()`` from
:zephyr_file:`include/zephyr/drivers/stepper/stepper_tmc5241.h`.

The TMC2241 has the same driver but no ramp generator, so this sample does not apply to it. Use
the :zephyr:code-sample:`stepper` sample with an ``adi,tmc2241`` node instead.

The board's devicetree must define the ``stepper-driver`` and ``stepper-ctrl`` aliases.

Requirements
************

A TMC5241-EVKIT wired to the board as described in
:zephyr_file:`samples/drivers/stepper/tmc5241/boards/nucleo_h563zi.overlay`, and a stepper motor
with a suitable power supply. The StallGuard threshold and the ramp values in that overlay were
tuned for one motor and supply and need adjusting for others.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/stepper/tmc5241
   :board: nucleo_h563zi
   :goals: build flash

Sample Output
=============

.. code-block:: console

   *** Booting Zephyr OS build v4.5.0-8647-gda8845bf15e1 ***
   [00:00:00.005,000] <inf> stepper_tmc5241: Starting tmc5241 stepper sample
   [00:00:00.005,000] <inf> stepper_tmc5241: Microstep resolution is 256
   [00:00:00.005,000] <inf> stepper_tmc5241: set_micro_step_res(3) [invalid] returned -22 (expect -EINVAL)
   [00:00:00.005,000] <inf> stepper_tmc5241: set_microstep_interval() returned -88 (expect -ENOSYS)
   [00:00:01.162,000] <inf> stepper_tmc5241: event: steps completed
   [00:00:01.163,000] <inf> stepper_tmc5241: is_moving right after the event: 1
   [00:00:01.263,000] <inf> stepper_tmc5241: is_moving 100 ms later: 0
   [00:00:01.263,000] <inf> stepper_tmc5241: Actual position: 85886
   [00:00:02.062,000] <inf> stepper_tmc5241: event: steps completed
   [00:00:02.062,000] <inf> stepper_tmc5241: is_moving right after the event: 1
   [00:00:02.162,000] <inf> stepper_tmc5241: is_moving 100 ms later: 0
   [00:00:02.163,000] <inf> stepper_tmc5241: Actual position: 34686

   <repeats every 0.9 s until the shaft is blocked, then the log ends with
   "event: stall detected" and the motor stops>
