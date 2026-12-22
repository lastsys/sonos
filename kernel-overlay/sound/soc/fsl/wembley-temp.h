/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Sonos ZP120 (Wembley) temperature sensors, read by the CPM2 audio DAI.
 *
 * Each sensor is a comparator on PD19/PD18/PD17 against a PWM made by an SI2
 * time-slot strobe; the DAI tracks the balance point every 100 ms, as stock
 * does (docs/hardware.md).
 */
#ifndef WEMBLEY_TEMP_H
#define WEMBLEY_TEMP_H

#include <linux/types.h>

#define WEMBLEY_NTEMP		3	/* 0 CPU, 1 CPU2, 2 AUDIO (stock names) */
#define WEMBLEY_TEMP_FAULT_MC	80000	/* stock: mute and drop the 36 V rail */
#define WEMBLEY_TEMP_COOL_MC	65000	/* ours: restart after a trip below this */
#define WEMBLEY_TEMP_WARN_MC	75000	/* stock: warning bit only */

/*
 * Latest reading of one sensor, in millidegrees C. @valid is false until the
 * tracker has stepped both up and down (stock's rule), so a cold start reads
 * as unknown rather than as a temperature.
 *
 * Returns 0, -ENODEV before the DAI has probed, or -EIO if the SI2 shadow-RAM
 * switch stopped responding (the reference PWM is then stale).
 */
int wembley_temp_get(unsigned int sensor, int *mc, bool *valid);

const char *wembley_temp_name(unsigned int sensor);

#endif /* WEMBLEY_TEMP_H */
