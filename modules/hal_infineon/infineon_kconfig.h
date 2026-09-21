/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef INFINEON_KCONFIG_H__
#define INFINEON_KCONFIG_H__

/*
 * Mappings from general Zephyr Kconfig options to ModusToolbox PDL options
 */

/*
 * Map CONFIG_ASSERT to PDL Assert Level or ASSERT disable
 */
#ifdef CONFIG_ASSERT
#define CY_ASSERT_LEVEL CY_ASSERT_CLASS_3
#else
#define CY_NO_ASSERT
#endif

/*
 * These are mappings of Kconfig options enabling Infineon SOCs and particular
 * peripheral instances to the corresponding symbols used inside of Infineon code.
 */

#if defined(CONFIG_SOC_PSE846GPS2DBZC4A)

#ifndef PSE846GPS2DBZC4A
#define PSE846GPS2DBZC4A
#endif /* PSE846GPS2DBZC4A */

#if defined(CONFIG_CPU_CORTEX_M33)

#if defined(CONFIG_TRUSTED_EXECUTION_SECURE)
#ifndef COMPONENT_SECURE_DEVICE
#define COMPONENT_SECURE_DEVICE
#endif /* COMPONENT_SECURE_DEVICE */
#endif /* CONFIG_TRUSTED_EXECUTION_SECURE* */

#if defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
#ifndef COMPONENT_NON_SECURE_DEVICE
#define COMPONENT_NON_SECURE_DEVICE
#endif /* COMPONENT_NON_SECURE_DEVICE */
#endif /* CONFIG_TRUSTED_EXECUTION_NONSECURE* */

#ifndef COMPONENT_CM33
#define COMPONENT_CM33
#endif /* COMPONENT_CM33 */
#ifndef CORE_NAME_CM33_0
#define CORE_NAME_CM33_0
#endif /* CORE_NAME_CM33_0 */

#elif defined(CONFIG_CPU_CORTEX_M55)

#ifndef COMPONENT_CM55
#define COMPONENT_CM55
#endif /* COMPONENT_CM55 */
#ifndef CORE_NAME_CM55_0
#define CORE_NAME_CM55_0
#endif /* CORE_NAME_CM55_0 */

#endif /* CONFIG_CPU_CORTEXT_M33* */
#endif /* CONFIG_SOC_PSE846GPS2DBZC4A* */

#if defined(CONFIG_SOC_SERIES_PSC3)

/* mtb-hal-cat1 is not built for the PSC3M6 DSL target. */
#if !defined(CONFIG_SOC_DIE_PSC3M6) && !defined(CONFIG_SOC_DIE_PSC3M8)
#ifndef CY_USING_HAL
#define CY_USING_HAL
#endif
#endif
#ifndef COMPONENT_CAT1B
#define COMPONENT_CAT1B
#endif
#ifndef COMPONENT_CM33
#define COMPONENT_CM33
#endif
#ifndef CORE_NAME_CM33_0
#define CORE_NAME_CM33_0
#endif

#if defined(CONFIG_TRUSTED_EXECUTION_SECURE)
#ifndef COMPONENT_SECURE_DEVICE
#define COMPONENT_SECURE_DEVICE
#endif
#endif

#endif /* CONFIG_SOC_SERIES_PSC3 */

#if defined(CONFIG_SOC_DIE_PSC3M6)

/* cy_device_headers_s.h picks the device header off the bare part number. */
#if defined(CONFIG_SOC_PSC3M6FDS2ACQ1)
#ifndef PSC3M6FDS2ACQ1
#define PSC3M6FDS2ACQ1
#endif
#elif defined(CONFIG_SOC_PSC3M6FDS2AFQ1)
#ifndef PSC3M6FDS2AFQ1
#define PSC3M6FDS2AFQ1
#endif
#elif defined(CONFIG_SOC_PSC3M6FDS2AHQ1)
#ifndef PSC3M6FDS2AHQ1
#define PSC3M6FDS2AHQ1
#endif
#elif defined(CONFIG_SOC_PSC3M6GES3ACQ1)
#ifndef PSC3M6GES3ACQ1
#define PSC3M6GES3ACQ1
#endif
#elif defined(CONFIG_SOC_PSC3M6GES3AFQ1)
#ifndef PSC3M6GES3AFQ1
#define PSC3M6GES3AFQ1
#endif
#elif defined(CONFIG_SOC_PSC3M6GES3AHQ1)
#ifndef PSC3M6GES3AHQ1
#define PSC3M6GES3AHQ1
#endif
#endif

/* SRF needs the mtb-srf middleware, which is not built for this target. */
#ifndef CY_SRF_DISABLE
#define CY_SRF_DISABLE
#endif

#endif /* CONFIG_SOC_DIE_PSC3M6 */

#if defined(CONFIG_SOC_DIE_PSC3M8)

/* cy_device_headers.h picks the device header off the bare part number. */
#if defined(CONFIG_SOC_PSC3M8FES2PLGQ1)
#ifndef PSC3M8FES2PLGQ1
#define PSC3M8FES2PLGQ1
#endif
#elif defined(CONFIG_SOC_PSC3M8FES2PLHQ1)
#ifndef PSC3M8FES2PLHQ1
#define PSC3M8FES2PLHQ1
#endif
#elif defined(CONFIG_SOC_PSC3M8GFS3PABQ1)
#ifndef PSC3M8GFS3PABQ1
#define PSC3M8GFS3PABQ1
#endif
#elif defined(CONFIG_SOC_PSC3M8GFS3PACQ1)
#ifndef PSC3M8GFS3PACQ1
#define PSC3M8GFS3PACQ1
#endif
#elif defined(CONFIG_SOC_PSC3M8GFS3PAFQ1)
#ifndef PSC3M8GFS3PAFQ1
#define PSC3M8GFS3PAFQ1
#endif
#elif defined(CONFIG_SOC_PSC3M8GFS3PAHQ1)
#ifndef PSC3M8GFS3PAHQ1
#define PSC3M8GFS3PAHQ1
#endif
#elif defined(CONFIG_SOC_PSC3M8GFS3PLGQ1)
#ifndef PSC3M8GFS3PLGQ1
#define PSC3M8GFS3PLGQ1
#endif
#elif defined(CONFIG_SOC_PSC3M8GFS3PLHQ1)
#ifndef PSC3M8GFS3PLHQ1
#define PSC3M8GFS3PLHQ1
#endif
#endif

/* SRF needs the mtb-srf middleware, which is not built for this target. */
#ifndef CY_SRF_DISABLE
#define CY_SRF_DISABLE
#endif

#endif /* CONFIG_SOC_DIE_PSC3M8 */

#if defined(CONFIG_SOC_SERIES_PSB3)

#ifndef COMPONENT_CM33
#define COMPONENT_CM33
#endif
#ifndef CORE_NAME_CM33_0
#define CORE_NAME_CM33_0
#endif

#if defined(CONFIG_TRUSTED_EXECUTION_SECURE)
#ifndef COMPONENT_SECURE_DEVICE
#define COMPONENT_SECURE_DEVICE
#endif
#endif

#if defined(CONFIG_SOC_PSB3014)
#ifndef PSB3014
#define PSB3014
#endif
#endif

/* SRF needs the mtb-srf middleware, which is not built for this target. */
#ifndef CY_SRF_DISABLE
#define CY_SRF_DISABLE
#endif

#endif /* CONFIG_SOC_SERIES_PSB3 */

#if defined(CONFIG_SOC_SERIES_PSOC4100TP)

/*
 * Map Zephyr Kconfig selections for PSOC4 SoCs to the macros expected by the
 * ModusToolbox PDL headers. We define both the bare part macro and the variant
 * with a trailing underscore to retain compatibility with existing build logic.
 */

#if defined(CONFIG_SOC_CY8C4146LQI_T403)
#ifndef CY8C4146LQI_T403
#define CY8C4146LQI_T403
#endif
#ifndef CY8C4146LQI_T403_
#define CY8C4146LQI_T403_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AXI_T403)
#ifndef CY8C4146AXI_T403
#define CY8C4146AXI_T403
#endif
#ifndef CY8C4146AXI_T403_
#define CY8C4146AXI_T403_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZI_T403)
#ifndef CY8C4146AZI_T403
#define CY8C4146AZI_T403
#endif
#ifndef CY8C4146AZI_T403_
#define CY8C4146AZI_T403_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZI_T405)
#ifndef CY8C4146AZI_T405
#define CY8C4146AZI_T405
#endif
#ifndef CY8C4146AZI_T405_
#define CY8C4146AZI_T405_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146LQI_T413)
#ifndef CY8C4146LQI_T413
#define CY8C4146LQI_T413
#endif
#ifndef CY8C4146LQI_T413_
#define CY8C4146LQI_T413_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AXI_T413)
#ifndef CY8C4146AXI_T413
#define CY8C4146AXI_T413
#endif
#ifndef CY8C4146AXI_T413_
#define CY8C4146AXI_T413_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZI_T413)
#ifndef CY8C4146AZI_T413
#define CY8C4146AZI_T413
#endif
#ifndef CY8C4146AZI_T413_
#define CY8C4146AZI_T413_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZI_T415)
#ifndef CY8C4146AZI_T415
#define CY8C4146AZI_T415
#endif
#ifndef CY8C4146AZI_T415_
#define CY8C4146AZI_T415_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146LQI_T453)
#ifndef CY8C4146LQI_T453
#define CY8C4146LQI_T453
#endif
#ifndef CY8C4146LQI_T453_
#define CY8C4146LQI_T453_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AXI_T453)
#ifndef CY8C4146AXI_T453
#define CY8C4146AXI_T453
#endif
#ifndef CY8C4146AXI_T453_
#define CY8C4146AXI_T453_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZI_T453)
#ifndef CY8C4146AZI_T453
#define CY8C4146AZI_T453
#endif
#ifndef CY8C4146AZI_T453_
#define CY8C4146AZI_T453_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZI_T455)
#ifndef CY8C4146AZI_T455
#define CY8C4146AZI_T455
#endif
#ifndef CY8C4146AZI_T455_
#define CY8C4146AZI_T455_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147LQI_T403)
#ifndef CY8C4147LQI_T403
#define CY8C4147LQI_T403
#endif
#ifndef CY8C4147LQI_T403_
#define CY8C4147LQI_T403_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AXI_T403)
#ifndef CY8C4147AXI_T403
#define CY8C4147AXI_T403
#endif
#ifndef CY8C4147AXI_T403_
#define CY8C4147AXI_T403_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T403)
#ifndef CY8C4147AZI_T403
#define CY8C4147AZI_T403
#endif
#ifndef CY8C4147AZI_T403_
#define CY8C4147AZI_T403_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T405)
#ifndef CY8C4147AZI_T405
#define CY8C4147AZI_T405
#endif
#ifndef CY8C4147AZI_T405_
#define CY8C4147AZI_T405_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147LQI_T413)
#ifndef CY8C4147LQI_T413
#define CY8C4147LQI_T413
#endif
#ifndef CY8C4147LQI_T413_
#define CY8C4147LQI_T413_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AXI_T413)
#ifndef CY8C4147AXI_T413
#define CY8C4147AXI_T413
#endif
#ifndef CY8C4147AXI_T413_
#define CY8C4147AXI_T413_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T413)
#ifndef CY8C4147AZI_T413
#define CY8C4147AZI_T413
#endif
#ifndef CY8C4147AZI_T413_
#define CY8C4147AZI_T413_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T415)
#ifndef CY8C4147AZI_T415
#define CY8C4147AZI_T415
#endif
#ifndef CY8C4147AZI_T415_
#define CY8C4147AZI_T415_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147LQI_T453)
#ifndef CY8C4147LQI_T453
#define CY8C4147LQI_T453
#endif
#ifndef CY8C4147LQI_T453_
#define CY8C4147LQI_T453_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AXI_T453)
#ifndef CY8C4147AXI_T453
#define CY8C4147AXI_T453
#endif
#ifndef CY8C4147AXI_T453_
#define CY8C4147AXI_T453_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T453)
#ifndef CY8C4147AZI_T453
#define CY8C4147AZI_T453
#endif
#ifndef CY8C4147AZI_T453_
#define CY8C4147AZI_T453_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T455)
#ifndef CY8C4147AZI_T455
#define CY8C4147AZI_T455
#endif
#ifndef CY8C4147AZI_T455_
#define CY8C4147AZI_T455_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147LQI_T463)
#ifndef CY8C4147LQI_T463
#define CY8C4147LQI_T463
#endif
#ifndef CY8C4147LQI_T463_
#define CY8C4147LQI_T463_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AXI_T463)
#ifndef CY8C4147AXI_T463
#define CY8C4147AXI_T463
#endif
#ifndef CY8C4147AXI_T463_
#define CY8C4147AXI_T463_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T463)
#ifndef CY8C4147AZI_T463
#define CY8C4147AZI_T463
#endif
#ifndef CY8C4147AZI_T463_
#define CY8C4147AZI_T463_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T465)
#ifndef CY8C4147AZI_T465
#define CY8C4147AZI_T465
#endif
#ifndef CY8C4147AZI_T465_
#define CY8C4147AZI_T465_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147LQI_T473)
#ifndef CY8C4147LQI_T473
#define CY8C4147LQI_T473
#endif
#ifndef CY8C4147LQI_T473_
#define CY8C4147LQI_T473_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AXI_T473)
#ifndef CY8C4147AXI_T473
#define CY8C4147AXI_T473
#endif
#ifndef CY8C4147AXI_T473_
#define CY8C4147AXI_T473_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T473)
#ifndef CY8C4147AZI_T473
#define CY8C4147AZI_T473
#endif
#ifndef CY8C4147AZI_T473_
#define CY8C4147AZI_T473_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZI_T475)
#ifndef CY8C4147AZI_T475
#define CY8C4147AZI_T475
#endif
#ifndef CY8C4147AZI_T475_
#define CY8C4147AZI_T475_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147LQQ_T493)
#ifndef CY8C4147LQQ_T493
#define CY8C4147LQQ_T493
#endif
#ifndef CY8C4147LQQ_T493_
#define CY8C4147LQQ_T493_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AXQ_T493)
#ifndef CY8C4147AXQ_T493
#define CY8C4147AXQ_T493
#endif
#ifndef CY8C4147AXQ_T493_
#define CY8C4147AXQ_T493_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZQ_T493)
#ifndef CY8C4147AZQ_T493
#define CY8C4147AZQ_T493
#endif
#ifndef CY8C4147AZQ_T493_
#define CY8C4147AZQ_T493_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZQ_T495)
#ifndef CY8C4147AZQ_T495
#define CY8C4147AZQ_T495
#endif
#ifndef CY8C4147AZQ_T495_
#define CY8C4147AZQ_T495_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZQ_T413)
#ifndef CY8C4146AZQ_T413
#define CY8C4146AZQ_T413
#endif
#ifndef CY8C4146AZQ_T413_
#define CY8C4146AZQ_T413_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4146AZQ_T453)
#ifndef CY8C4146AZQ_T453
#define CY8C4146AZQ_T453
#endif
#ifndef CY8C4146AZQ_T453_
#define CY8C4146AZQ_T453_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZQ_T415)
#ifndef CY8C4147AZQ_T415
#define CY8C4147AZQ_T415
#endif
#ifndef CY8C4147AZQ_T415_
#define CY8C4147AZQ_T415_
#endif
#endif
#if defined(CONFIG_SOC_CY8C4147AZQ_T455)
#ifndef CY8C4147AZQ_T455
#define CY8C4147AZQ_T455
#endif
#ifndef CY8C4147AZQ_T455_
#define CY8C4147AZQ_T455_
#endif
#endif

#endif /* CONFIG_SOC_SERIES_PSOC4100TP */

#if defined(CONFIG_SOC_SERIES_PSOC4100SMAX)

#if defined(CONFIG_SOC_CY8C4149AZI_S598)
#ifndef CY8C4149AZI_S598
#define CY8C4149AZI_S598
#endif
#ifndef CY8C4149AZI_S598_
#define CY8C4149AZI_S598_
#endif
#endif

#endif /* CONFIG_SOC_SERIES_PSOC4100SMAX */

#if defined(CONFIG_SOC_FAMILY_INFINEON_CAT1C)
#ifndef COMPONENT_CAT1C
#define COMPONENT_CAT1C
#endif
#endif /* CONFIG_SOC_FAMILY_INFINEON_CAT1C */

#endif /* INFINEON_KCONFIG_H__ */
