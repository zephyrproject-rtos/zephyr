.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. _servo_api:

Servo
#####

The servo API drives motors that take a position, a velocity or a torque
setpoint, such as PWM hobby servos, continuous rotation servos and smart servos.
It is experimental.

Positions are in millidegrees and velocities in millidegrees per second.
Torques are in per mille of the maximum torque of the servo: servos regulate a
current or a load rather than a torque, and give them in per mille of their
maximum. A setpoint applies to the current mode only; a setpoint given while
the servo is disabled is applied when it is enabled.

Each mode has its own limit attributes,
:c:enumerator:`SERVO_ATTR_MIN_POSITION`,
:c:enumerator:`SERVO_ATTR_MAX_POSITION`,
:c:enumerator:`SERVO_ATTR_MIN_VELOCITY` and
:c:enumerator:`SERVO_ATTR_MAX_VELOCITY`, as a servo may apply several of them
at once. :c:enumerator:`SERVO_ATTR_MAX_TORQUE` limits the torque in both
directions, whatever the mode. A servo whose limits are fixed lets them be read
only.

A servo may move along a profile instead of jumping to its setpoint:
:c:enumerator:`SERVO_ATTR_PROFILE_VELOCITY` sets the velocity of a move to a
position, and :c:enumerator:`SERVO_ATTR_PROFILE_ACCELERATION` the acceleration
that ramps up to it, in both modes. Like any attribute, they apply from the
next setpoint.

A servo with feedback can give what it measures with
:c:func:`servo_get_feedback`, whatever its mode: its position in millidegrees,
home offset included, its velocity in millidegrees per second, or its torque.
Its status, read with :c:func:`servo_get_status`, tells whether it reached its
position or is moving. It also reports faults, such as an overload or an
overheat, and whether a fault shut the servo down.

Modes, attributes and feedbacks from ``_PRIV_START`` on, and the status bits
of :c:macro:`SERVO_STATUS_PRIV_MASK`, are specific to a servo family, and
described in the header of its driver.

PWM servos
**********

The :dtcompatible:`pwm-servo` driver maps ``pulse-range`` linearly to
``position-range``. A continuous rotation servo sets ``velocity-range``
instead, and its stop pulse is the one mapped to zero velocity. A PWM servo has
no feedback, so it gives no measurement and no status. ``invert-direction``
reverses the direction of a servo mounted mirrored. Its limits come from the
devicetree: it gives those of its own mode only, and they cannot be set. It
has no motion profile.

.. code-block:: devicetree

   servo: servo {
       compatible = "pwm-servo";
       pwms = <&pwm0 0 PWM_MSEC(20) PWM_POLARITY_NORMAL>;
       pulse-range = <PWM_USEC(500) PWM_USEC(2500)>;
       position-range = <(-90000) 90000>;
   };

A positional PWM servo supports :c:enumerator:`SERVO_ATTR_HOME_OFFSET`,
which moves the origin of its positions by the home offset: a position setpoint
``p`` drives the servo to ``p - offset`` in its ``position-range``. The new
offset applies from the next position setpoint, and the position limits move
with it.

With :kconfig:option:`CONFIG_PM_DEVICE`, suspending the servo stops the pulse
and resuming it applies the setpoint again if the servo is enabled.

API Reference
*************

.. doxygengroup:: servo_interface
