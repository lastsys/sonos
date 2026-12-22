/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Sonos ZP120 (Wembley) amplifier executor: the hook the CPM2 audio DAI
 * calls as a playback stream is prepared and freed (wembley-amp-shim.c).
 */
#ifndef WEMBLEY_AMP_H
#define WEMBLEY_AMP_H

#include <linux/types.h>

#ifdef CONFIG_SND_SOC_WEMBLEY_AMP
/*
 * A stream was prepared (@active) or freed. Starting powers the amplifier
 * and unmutes it after the settle times; it never clears a latched fault.
 * Stopping mutes at once and powers off after the idle time. Process
 * context only (it takes a mutex and drives GPIOs that may sleep).
 */
void wembley_amp_stream(bool active);
#else
static inline void wembley_amp_stream(bool active) { }
#endif

#endif /* WEMBLEY_AMP_H */
