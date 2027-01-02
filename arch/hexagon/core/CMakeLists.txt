# SPDX-License-Identifier: Apache-2.0
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.

zephyr_library()

zephyr_library_sources(
  hvm_event_vectors.S
  event_handlers.S
  switch.S
  prep_c.c
  reboot.c
  thread.c
  cpu_idle.c
  fatal.c
  irq_manage.c
  intc.c
  mem_manage.c
)

zephyr_library_sources_ifdef(CONFIG_THREAD_LOCAL_STORAGE tls.c)
zephyr_library_sources_ifdef(CONFIG_IRQ_OFFLOAD irq_offload.c)
if(CONFIG_SMP OR CONFIG_MP_MAX_NUM_CPUS GREATER 1)
  zephyr_library_sources(smp.c smp_start.S)
endif()

zephyr_library_sources_ifdef(CONFIG_HW_STACK_PROTECTION stack_protect.c)
zephyr_library_sources_ifdef(CONFIG_PM power.c)
zephyr_library_sources_ifdef(CONFIG_ARCH_STACKWALK stacktrace.c)
zephyr_library_sources_ifdef(CONFIG_DEBUG_COREDUMP coredump.c)
zephyr_library_sources_ifdef(CONFIG_TIMING_FUNCTIONS timing.c)
zephyr_library_sources_ifdef(CONFIG_LLEXT elf.c)
zephyr_library_sources_ifdef(CONFIG_CACHE_MANAGEMENT cache.c)

zephyr_library_sources_ifdef(CONFIG_HEXAGON_HVX hvx.c hvx_context.S)
set_source_files_properties(hvx_context.S PROPERTIES
  COMPILE_OPTIONS $<TARGET_PROPERTY:compiler,hexagon_hvx>
)

zephyr_library_sources_ifdef(CONFIG_MMU mmu.c)
zephyr_library_sources_ifdef(CONFIG_DEMAND_PAGING mmu_paging.c)
zephyr_library_sources_ifdef(CONFIG_USERSPACE mem_domain.c)
zephyr_library_sources_ifdef(CONFIG_USERSPACE userspace.c user_mode_state.c)

if(CONFIG_GEN_SW_ISR_TABLE)
  if(CONFIG_DYNAMIC_INTERRUPTS)
    zephyr_linker_sources(RWDATA swi_tables.ld)
  else()
    zephyr_linker_sources(RODATA swi_tables.ld)
  endif()
endif()
