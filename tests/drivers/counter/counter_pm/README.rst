.. SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
.. SPDX-License-Identifier: Apache-2.0

Counter Power Management Test
#############################

This test exercises counter devices across transitions into and out of each
enabled CPU idle power state (excluding ``PM_STATE_SOFT_OFF``), locking out
other states on each pass:

* ``counter-pm``: verifies the counter advances while active, stops counting
  while the CPU is in each enabled idle power state, and fires a channel alarm
  armed after wake.
* ``counter-pm-lp``: verifies a low power counter keeps counting across each
  idle power state, fires an alarm armed after wake, and delivers alarms armed
  to expire both during sleep and after wake (waking the CPU early when the
  device is wakeup capable).

Hardware Setup
**************

* At least one counter distinct from the system clock, exposed via devicetree
  alias ``counter-pm``, ``counter-pm-lp``, or both.
* CPU idle power states that gate ``counter-pm`` (if ``counter-pm`` is
  provided) and a wakeup source so ``k_msleep()`` returns from idle.
