/*
 * Copyright (c) 2025 Andes Technology Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_RISCV_CUSTOM_ANDES_CSR_H_
#define ZEPHYR_ARCH_RISCV_CUSTOM_ANDES_CSR_H_

#ifdef __cplusplus
extern "C" {
#endif

/* Control and Status Registers (CSRs) available for Andes V5 SoCs */
#define NDS_MMISC_CTL                0x7D0
#define NDS_MILMB                    0x7C0
#define NDS_MDLMB                    0x7C1
#define NDS_MSAVESTATUS              0x7D6
#define NDS_MCACHE_CTL               0x7CA
#define NDS_MXSTATUS                 0x7C4
#define NDS_MCCTLBEGINADDR           0x7CB
#define NDS_MCCTLCOMMAND             0x7CC
#define NDS_MCCTLDATA                0x7CD
#define NDS_UITB                     0x800
#define NDS_UCODE                    0x801
#define NDS_UCCTLBEGINADDR           0x80B
#define NDS_UCCTLCOMMAND             0x80C
#define NDS_MICM_CFG                 0xFC0
#define NDS_MDCM_CFG                 0xFC1
#define NDS_MMSC_CFG                 0xFC2
#define NDS_MMSC_CFG2                0xFC3
#define NDS_MRVARCH_CFG              0xFCA

/* Fields of the ILM and DLM CSRs */
#define NDS_MILMB_IEN                0x1
#define NDS_MILMB_ECCEN              0x6
#define NDS_MDLMB_DEN                0x1
#define NDS_MDLMB_ECCEN              0x6
#define NDS_MICM_CFG_ILMSZ           0xF8000
#define NDS_MDCM_CFG_DLMSZ           0xF8000

/* Fields of the mcache_ctl CSR */
#define NDS_MCACHE_CTL_IC_EN         0x1
#define NDS_MCACHE_CTL_DC_EN         0x2
#define NDS_MCACHE_CTL_IPREF_EN      0x200
#define NDS_MCACHE_CTL_DPREF_EN      0x400
#define NDS_MCACHE_CTL_DC_WAROUND    0x6000
#define NDS_MCACHE_CTL_DC_WAROUND_4  0x2000
#define NDS_MCACHE_CTL_DC_COHEN      0x80000
#define NDS_MCACHE_CTL_DC_COHSTA     0x100000

/* Fields of the mxstatus CSR */
#define NDS_MXSTATUS_TYP             0xC0
#define NDS_MXSTATUS_TYP_INTERRUPT   0x40

/* Fields of the msavestatus CSR */
#define MSAVESTATUS_MPP1_MASK        (0x3 << 1)

/* Control and Status Registers (CSRs) available for Andes V5 PMA */
#define NDS_PMACFG0                  0xBC0
#define NDS_PMACFG1                  0xBC1
#define NDS_PMACFG2                  0xBC2
#define NDS_PMACFG3                  0xBC3
#define NDS_PMAADDR0                 0xBD0
#define NDS_PMAADDR1                 0xBD1
#define NDS_PMAADDR2                 0xBD2
#define NDS_PMAADDR3                 0xBD3
#define NDS_PMAADDR4                 0xBD4
#define NDS_PMAADDR5                 0xBD5
#define NDS_PMAADDR6                 0xBD6
#define NDS_PMAADDR7                 0xBD7
#define NDS_PMAADDR8                 0xBD8
#define NDS_PMAADDR9                 0xBD9
#define NDS_PMAADDR10                0xBDA
#define NDS_PMAADDR11                0xBDB
#define NDS_PMAADDR12                0xBDC
#define NDS_PMAADDR13                0xBDD
#define NDS_PMAADDR14                0xBDE
#define NDS_PMAADDR15                0xBDF

/* Control and Status Registers (CSRs) available for Andes V5 StackSafe extension */
#define NDS_MHSP_CTL                 0x7C6
#define NDS_MSP_BOUND                0x7C7
#define NDS_MSP_BASE                 0x7C8

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_RISCV_CUSTOM_ANDES_CSR_H_ */
