# Copyright (c) Zephyr Project contributors
# SPDX-License-Identifier: Apache-2.0

target_sources(kernel PRIVATE
  smp.c
  ipi.c
  sched_smp.c
  fatal_smp.c
  )

target_sources_ifdef(CONFIG_SCHED_CPU_MASK kernel PRIVATE
  cpu_mask.c
  )

target_sources_ifdef(CONFIG_SMP_CPU_OWNED_RUNQ kernel PRIVATE
  cpu_owned/dispatch.c
  cpu_owned/transport.c
  )
