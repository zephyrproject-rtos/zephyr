/*
 * Copyright (C) 2026 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __SAM9X6_SOC__H_
#define __SAM9X6_SOC__H_

#ifndef _ASMLANGUAGE

#include <zephyr/types.h>

#if defined(CONFIG_SOC_SAM9X60)
  #include <sam9x60.h>
#elif defined(CONFIG_SOC_SAM9X60D1G)
  #include <sam9x60d1g.h>
#elif defined(CONFIG_SOC_SAM9X60D1G_SOM)
  #include <sam9x60d1g_som.h>
#elif defined(CONFIG_SOC_SAM9X60D5M)
  #include <sam9x60d5m.h>
#elif defined(CONFIG_SOC_SAM9X60D6k)
  #include <sam9x60d6k.h>
#else
  #error Library does not support the specified device
#endif

#endif /* _ASMLANGUAGE */

#endif /* __SAM9X6_SOC__H_ */
