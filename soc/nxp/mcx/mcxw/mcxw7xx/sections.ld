/*
 * Copyright 2024, 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#if DT_NODE_HAS_STATUS(DT_NODELABEL(smu2), okay)
#define SHARED_MEM_LABEL smu2
#define SHARED_MEM_REGION SMU2
#elif DT_NODE_HAS_STATUS(DT_NODELABEL(stcm_shared), okay)
#define SHARED_MEM_LABEL stcm_shared
#define SHARED_MEM_REGION STCM_SHARED
#endif

#if defined(SHARED_MEM_LABEL)
/* NOINIT section for shared memory */
.noinit_shared_mem (NOLOAD) : ALIGN(4)
{
#if DT_NODE_HAS_STATUS(DT_NODELABEL(shmem_nbu_dbg), okay)
    /* NBU debug structure filled by the NBU, read by the host nbu_dbg service */
    . = DT_REG_ADDR(DT_NODELABEL(shmem_nbu_dbg)) - DT_REG_ADDR(DT_NODELABEL(SHARED_MEM_LABEL));
    PROVIDE(m_sqram_debug_start = .);
    . += DT_REG_SIZE(DT_NODELABEL(shmem_nbu_dbg));
    /* External RAM log is not supported: empty region */
    PROVIDE(dbg_ext_logging_start = .);
    PROVIDE(dbg_ext_logging_end = .);
#endif
#if DT_NODE_HAS_STATUS(DT_NODELABEL(shmem_fwk), okay)
    . = DT_REG_ADDR(DT_NODELABEL(shmem_fwk)) - DT_REG_ADDR(DT_NODELABEL(SHARED_MEM_LABEL));
    PROVIDE(m_sfc_log_start = .);
    . +=(0x4);
    PROVIDE(m_lowpower_flag_start = .);
    . +=(0x4);
    *(.m_shared_data)
    . = ALIGN(4) ;
#endif
#if DT_NODE_HAS_STATUS(DT_NODELABEL(shmem_rpmsg), okay)
    . = DT_REG_ADDR(DT_NODELABEL(shmem_rpmsg)) - DT_REG_ADDR(DT_NODELABEL(SHARED_MEM_LABEL));
    PROVIDE(rpmsg_sh_mem_start = .);
    *(.noinit.$rpmsg_sh_mem*)
    PROVIDE(rpmsg_sh_mem_end = .);
#endif
    . = DT_REG_SIZE(DT_NODELABEL(SHARED_MEM_LABEL));
} > SHARED_MEM_REGION
#endif

#ifdef CONFIG_SOC_MCXW70AC
/* For MCXW70 the bootrom doesn't accept images that don't have the main stack in the main RAM bank.
 * Since the image for the shell (openthread) app is larger the 64K (first bank) it pushes the stack
 * in the second bank. We therefore force the stack at the beginning.
 */
.main_stack (NOLOAD) : ALIGN(4)
{
    *(".noinit.*zephyr/kernel/init.c*")
} > RAM
#endif
