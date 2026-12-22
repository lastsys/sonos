/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host-only tests for the executor, on a virtual clock with one timer.
 * Fake GPIO state is NOT electrical readback, and the timings are
 * placeholders, not board values.
 */
#include "amp_exec.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

enum { RAIL_MS = 50, STAGE_MS = 200, MUTE_MS = 30, IDLE_MS = 1000, ARM_MS = 500,
       POLL_MS = 100 };

struct world {
	unsigned long now;
	bool armed;
	unsigned long fire_at;
	bool locked;
	/* fake GPIOs */
	bool muted, power, rail, fault, uv, psreset_clears;
	int mute_error, power_error, rail_error, read_error, temp_error;
	enum amp_temp temp;
	unsigned int calls, unmutes, power_offs, power_ons, pulses;
	unsigned long muted_since;
	unsigned long min_mute_gap;	/* shortest mute-to-power-off interval */
	struct amp_exec e;
};

static void lock(void *p) { struct world *w = p; assert(!w->locked); w->locked = true; }
static void unlock(void *p) { struct world *w = p; assert(w->locked); w->locked = false; }
static unsigned long now_ms(void *p) { return ((struct world *)p)->now; }
static void arm(void *p, unsigned int ms)
{
	struct world *w = p;
	assert(w->locked);
	w->armed = true;
	w->fire_at = w->now + ms;
}
static void sleep_ms(void *p, unsigned int ms)
{
	struct world *w = p;
	assert(w->locked);
	w->now += ms;	/* a timer due meanwhile fires after unlock, in advance() */
}
static const struct amp_exec_platform plat = { lock, unlock, now_ms, arm, sleep_ms };

static int g_mute(void *ctx, bool on)
{
	struct world *w = ctx;
	assert(w->locked);	/* every physical write is serialized */
	w->calls++;
	if (w->mute_error) return w->mute_error;
	if (on && !w->muted) w->muted_since = w->now;
	if (!on && w->muted) w->unmutes++;
	w->muted = on;
	return 0;
}
static int g_power(void *ctx, bool on)
{
	struct world *w = ctx;
	assert(w->locked);
	w->calls++;
	if (w->power_error) return w->power_error;
	if (on) {
		assert(w->muted && w->rail);
		w->power_ons++;
	}
	if (!on && w->power) {
		w->power_offs++;
		if (w->muted && w->now - w->muted_since < w->min_mute_gap)
			w->min_mute_gap = w->now - w->muted_since;
	}
	w->power = on;
	return 0;
}
static int g_rail(void *ctx, bool on)
{
	struct world *w = ctx;
	assert(w->locked);
	w->calls++;
	if (w->rail_error) return w->rail_error;
	if (on) assert(w->muted && (!w->power || w->rail));
	if (!on) assert(!w->power || w->power_error); /* stage off first */
	w->rail = on;
	return 0;
}
static int g_read(void *ctx, unsigned int which, bool *asserted)
{
	struct world *w = ctx;
	assert(w->locked);
	if (w->read_error) return w->read_error;
	*asserted = which == AMP_IN_RAIL ? w->uv : w->fault;
	return 0;
}
static int g_psreset(void *ctx)
{
	struct world *w = ctx;
	assert(w->locked);
	w->pulses++;
	if (w->psreset_clears) w->fault = false;
	return 0;
}
static int g_temp(void *ctx, enum amp_temp *temp)
{
	struct world *w = ctx;
	assert(w->locked);
	if (w->temp_error) return w->temp_error;
	*temp = w->temp;
	return 0;
}
static const struct amp_ops gpio = { g_rail, g_power, g_mute, g_read, g_psreset, g_temp };

static void setup(struct world *w)
{
	static const struct amp_exec_timings t = { RAIL_MS, STAGE_MS, MUTE_MS, IDLE_MS,
						   ARM_MS };

	memset(w, 0, sizeof(*w));
	w->now = 1000;
	w->min_mute_gap = ULONG_MAX;
	assert(amp_exec_init(&w->e, &gpio, w, &plat, w, &t) == 0);
	amp_exec_inputs_verified(&w->e);
}

/* Advance virtual time, firing the timer whenever it falls due. */
static void advance(struct world *w, unsigned long ms)
{
	unsigned long end = w->now + ms;

	while (w->armed && w->fire_at <= end) {
		if (w->fire_at > w->now)
			w->now = w->fire_at;
		w->armed = false;
		amp_exec_timer(&w->e);
	}
	w->now = end;
}

static enum amp_phase phase(struct world *w) { return amp_exec_phase(&w->e); }

static void run(struct world *w)
{
	assert(amp_exec_play(&w->e) == 0);
	advance(w, RAIL_MS + STAGE_MS);
	assert(phase(w) == AMP_RUNNING && !w->muted && w->power && w->rail);
}

/* Over temperature while playing: muted and powered down, polling goes on. */
static void trip(struct world *w)
{
	setup(w);
	assert(amp_exec_stream(&w->e, true) == 0);
	advance(w, RAIL_MS + STAGE_MS);
	assert(phase(w) == AMP_RUNNING && !w->muted && amp_exec_wants_poll(&w->e));
	w->temp = AMP_TEMP_HOT;
	assert(amp_exec_poll(&w->e) < 0 && w->muted && w->power);
	assert(amp_exec_poll(&w->e) == 0);	/* power-down still pending */
	advance(w, MUTE_MS);
	assert(phase(w) == AMP_FAULT && !w->power && !w->rail);
	assert(w->min_mute_gap >= MUTE_MS && amp_exec_wants_poll(&w->e));
}

/* No recovery, ever, without a user: cool, with the stream wanting sound. */
static void stays_off(struct world *w)
{
	w->temp = AMP_TEMP_COOL;
	w->fault = false;
	w->read_error = w->temp_error = w->power_error = 0;
	assert(!amp_exec_wants_poll(&w->e));
	for (int i = 0; i < 5; i++) {
		(void)amp_exec_poll(&w->e);
		assert(amp_exec_stream(&w->e, true) < 0);
		advance(w, IDLE_MS);
	}
	assert(phase(w) == AMP_FAULT && !w->rail && w->pulses == 0 && w->unmutes == 1);
}

static void test_thermal(void)
{
	struct world w, *p = &w;

	/* Warm isn't enough, nor is the player retrying; cool restarts with
	 * the whole power-up sequence and no psreset pulse. */
	trip(p);
	assert(amp_exec_poll(&w.e) == 0 && phase(p) == AMP_FAULT);
	w.temp = AMP_TEMP_WARM;
	advance(p, 10 * IDLE_MS);
	assert(amp_exec_poll(&w.e) == 0 && phase(p) == AMP_FAULT && !w.rail);
	assert(amp_exec_stream(&w.e, true) < 0 && !w.rail);
	w.temp = AMP_TEMP_COOL;
	assert(amp_exec_poll(&w.e) == 0 && phase(p) == AMP_STARTING);
	assert(w.rail && w.muted && !w.power);
	advance(p, RAIL_MS + STAGE_MS);
	assert(phase(p) == AMP_RUNNING && !w.muted && w.pulses == 0);
	/* And trips again. */
	w.temp = AMP_TEMP_HOT;
	assert(amp_exec_poll(&w.e) < 0 && w.muted);

	/* The stream ended while cooling: cleared, but left off. */
	trip(p);
	assert(amp_exec_stream(&w.e, false) == 0);
	w.temp = AMP_TEMP_COOL;
	assert(amp_exec_poll(&w.e) == 0 && phase(p) == AMP_OFF && !w.rail);
	assert(!amp_exec_wants_poll(&w.e));
	assert(amp_exec_stream(&w.e, true) == 0);

	/* A stream that begins while cooling plays once cool. */
	trip(p);
	assert(amp_exec_stream(&w.e, false) == 0);
	assert(amp_exec_stream(&w.e, true) < 0);
	w.temp = AMP_TEMP_COOL;
	assert(amp_exec_poll(&w.e) == 0 && phase(p) == AMP_STARTING);

	/* User mute survives the recovery. */
	trip(p);
	assert(amp_exec_set_user_mute(&w.e, true) == 0);
	w.temp = AMP_TEMP_COOL;
	assert(amp_exec_poll(&w.e) == 0);
	advance(p, RAIL_MS + STAGE_MS);
	assert(phase(p) == AMP_RUNNING && w.muted);

	/* Any other fault while cooling latches for good: an input, a lost
	 * sensor, a failed read, an explicit fault, a failed power-off. */
	trip(p);
	w.fault = true;
	assert(amp_exec_poll(&w.e) < 0);
	stays_off(p);
	trip(p);
	w.temp_error = -5;
	assert(amp_exec_poll(&w.e) == -5);
	stays_off(p);
	trip(p);
	w.read_error = -9;
	assert(amp_exec_poll(&w.e) == -9);
	stays_off(p);
	trip(p);
	assert(amp_exec_fault(&w.e) == 0);
	advance(p, MUTE_MS);
	stays_off(p);
	setup(p);
	run(p);
	w.temp = AMP_TEMP_HOT;
	w.power_error = -6;
	assert(amp_exec_poll(&w.e) < 0);
	advance(p, MUTE_MS);
	w.temp = AMP_TEMP_COOL;
	assert(amp_exec_poll(&w.e) < 0);
	stays_off(p);

	/* Another input asserted at the same moment as the trip: latched. */
	setup(p);
	run(p);
	w.temp = AMP_TEMP_HOT;
	w.fault = true;
	assert(amp_exec_poll(&w.e) < 0);
	advance(p, MUTE_MS);
	stays_off(p);

	/* Unreadable sensors while playing fail closed and stay latched. */
	setup(p);
	run(p);
	w.temp_error = -5;
	assert(amp_exec_poll(&w.e) < 0 && w.muted);
	advance(p, MUTE_MS);
	stays_off(p);

	/* A user's play: refused without a pulse while hot, accepted when warm. */
	trip(p);
	assert(amp_exec_play(&w.e) < 0 && w.pulses == 0 && !w.rail);
	w.temp = AMP_TEMP_WARM;
	assert(amp_exec_play(&w.e) == 0 && w.rail);

	/* Suspend and remove while cooling. */
	trip(p);
	assert(amp_exec_shutdown(&w.e, false) == 0);
	w.temp = AMP_TEMP_COOL;
	assert(amp_exec_poll(&w.e) == 0 && phase(p) == AMP_OFF);
	trip(p);
	assert(amp_exec_shutdown(&w.e, true) == 0);
	w.temp = AMP_TEMP_COOL;
	assert(amp_exec_poll(&w.e) < 0 && !w.rail && !amp_exec_wants_poll(&w.e));
}

int main(void)
{
	static const struct amp_exec_timings zero = { RAIL_MS, STAGE_MS, MUTE_MS, IDLE_MS, 0 };
	struct world w, *p = &w;
	unsigned int calls, i;

	/* Refuses a zero interval: the executor does not invent timings. */
	memset(p, 0, sizeof(*p));
	assert(amp_exec_init(&w.e, &gpio, p, &plat, p, &zero) < 0);

	/* Start: mute and rail at once, stage power after the rail wait,
	 * unmute only after the stage wait. Unknown power is commanded off. */
	setup(p);
	w.power = true;
	assert(amp_exec_play(&w.e) == 0);
	assert(w.muted && w.rail && !w.power && phase(p) == AMP_STARTING);
	assert(amp_exec_play(&w.e) == 0);	/* repeat keeps the armed step */
	advance(p, RAIL_MS - 1);
	assert(!w.power);
	advance(p, 1);
	assert(w.power && w.muted && phase(p) == AMP_POWER_SETTLING);
	advance(p, STAGE_MS - 1);
	assert(w.muted);
	advance(p, 1);
	assert(!w.muted && phase(p) == AMP_RUNNING);

	/* Stop: mute now, power then rail after the idle interval. */
	assert(amp_exec_stop(&w.e) == 0 && w.muted && w.power);
	advance(p, IDLE_MS - 1);
	assert(w.power && w.rail && phase(p) == AMP_IDLE_WAIT);
	advance(p, 1);
	assert(!w.power && !w.rail && phase(p) == AMP_OFF);
	assert(amp_exec_stop(&w.e) == 0);	/* nothing to stop */

	/* Replay during the idle wait cancels the power-down. */
	setup(p);
	run(p);
	assert(amp_exec_stop(&w.e) == 0);
	advance(p, IDLE_MS / 2);
	assert(amp_exec_play(&w.e) == 0 && phase(p) == AMP_STARTING);
	advance(p, IDLE_MS * 2);
	assert(w.power_offs == 0 && phase(p) == AMP_RUNNING && !w.muted);

	/* A changed idle interval restarts a pending deadline from now. */
	setup(p);
	run(p);
	assert(amp_exec_stop(&w.e) == 0);
	advance(p, IDLE_MS / 2);
	amp_exec_set_idle_ms(&w.e, 2 * IDLE_MS);
	advance(p, IDLE_MS);
	assert(w.power && phase(p) == AMP_IDLE_WAIT);
	advance(p, IDLE_MS);
	assert(!w.power && phase(p) == AMP_OFF);

	/* An early or spurious firing does nothing and re-arms. */
	setup(p);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, 10);
	amp_exec_timer(&w.e);
	assert(!w.power && w.armed && w.fire_at == w.now + RAIL_MS - 10);
	advance(p, RAIL_MS - 10);
	assert(w.power);

	/* Fault during the rail wait: mute at once, power-down after the mute
	 * delay, the stale power-up step never runs, play is refused. */
	setup(p);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, 20);
	assert(amp_exec_fault(&w.e) == 0 && w.muted && w.rail);
	advance(p, MUTE_MS - 1);
	assert(w.rail);
	advance(p, 1);
	assert(!w.rail && !w.power && phase(p) == AMP_FAULT);
	advance(p, 10 * IDLE_MS);
	assert(!w.power && w.unmutes == 0);
	/* Play is the user's clear: refused while the input stays asserted
	 * after one psreset pulse, accepted once it reads inactive. */
	w.fault = true;
	assert(amp_exec_play(&w.e) < 0 && !w.rail && w.pulses == 1);
	assert(phase(p) == AMP_FAULT && !w.armed);
	w.psreset_clears = true;
	assert(amp_exec_play(&w.e) == 0 && w.pulses == 2 && w.rail);
	advance(p, RAIL_MS + STAGE_MS);
	assert(phase(p) == AMP_RUNNING && !w.muted);

	/* Fault input asserted at the power-up check: stage never powered. */
	setup(p);
	assert(amp_exec_play(&w.e) == 0);
	w.fault = true;
	advance(p, RAIL_MS);
	assert(phase(p) == AMP_FAULT && !w.power && w.rail && w.muted);
	advance(p, MUTE_MS);
	assert(!w.rail);

	/* Fault during the stage wait: power comes off only after the mute
	 * delay, and the stale settle step never unmutes. */
	setup(p);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, RAIL_MS + 10);
	assert(w.power);
	assert(amp_exec_fault(&w.e) == 0 && w.power);
	advance(p, 10 * STAGE_MS);
	assert(!w.power && !w.rail && w.unmutes == 0 && w.min_mute_gap >= MUTE_MS);

	/* Fault while running: same mute-first ordering and delay. */
	setup(p);
	run(p);
	assert(amp_exec_fault(&w.e) == 0 && w.muted && w.power);
	assert(amp_exec_reset_fault(&w.e, true) < 0);	/* shutdown pending */
	advance(p, MUTE_MS);
	assert(!w.power && !w.rail && w.min_mute_gap == MUTE_MS);
	assert(amp_exec_reset_fault(&w.e, false) < 0);
	assert(amp_exec_reset_fault(&w.e, true) == 0 && phase(p) == AMP_OFF);
	run(p);

	/* Mute write fails in a fault: no point waiting, power-down at once. */
	setup(p);
	run(p);
	w.mute_error = -5;
	assert(amp_exec_fault(&w.e) == -5);
	assert(!w.power && !w.rail && phase(p) == AMP_FAULT && !w.armed);

	/* Read error at the settle check: fault, inputs no longer verified. */
	setup(p);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, RAIL_MS);
	w.read_error = -9;
	advance(p, STAGE_MS);
	assert(phase(p) == AMP_FAULT && w.muted && w.unmutes == 0);
	advance(p, MUTE_MS);
	assert(!w.power && !w.rail && !w.e.s.inputs_verified);

	/* Power-off failure in the idle power-down: rail-off is still
	 * attempted, FAULT latches, nothing is retried, reset is refused. */
	setup(p);
	run(p);
	assert(amp_exec_stop(&w.e) == 0);
	w.power_error = -6;
	advance(p, IDLE_MS);
	assert(phase(p) == AMP_FAULT && !w.rail && !w.armed);
	assert(amp_exec_reset_fault(&w.e, true) < 0);

	/* User mute holds across start and restart; unmute rechecks faults. */
	setup(p);
	assert(amp_exec_set_user_mute(&w.e, true) == 0);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, RAIL_MS + STAGE_MS);
	assert(phase(p) == AMP_RUNNING && w.muted);
	assert(amp_exec_set_user_mute(&w.e, false) == 0 && !w.muted);
	assert(amp_exec_set_user_mute(&w.e, true) == 0 && w.muted);
	assert(amp_exec_stop(&w.e) == 0);
	advance(p, IDLE_MS);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, RAIL_MS + STAGE_MS);
	assert(phase(p) == AMP_RUNNING && w.muted);
	w.fault = true;
	assert(amp_exec_set_user_mute(&w.e, false) < 0 && w.muted);
	advance(p, MUTE_MS);
	assert(!w.power && !w.rail && phase(p) == AMP_FAULT);

	/* Suspend while running, then play again from OFF. */
	setup(p);
	run(p);
	assert(amp_exec_shutdown(&w.e, false) == 0);
	assert(phase(p) == AMP_OFF && w.muted && !w.power && !w.rail);
	assert(w.min_mute_gap >= MUTE_MS);
	run(p);

	/* Remove from every phase: muted, powered down, then inert. */
	for (i = 0; i < 7; i++) {
		setup(p);
		switch (i) {
		case 0: break;					/* OFF, never started */
		case 1: assert(amp_exec_play(&w.e) == 0); break;	/* STARTING */
		case 2: assert(amp_exec_play(&w.e) == 0);
			advance(p, RAIL_MS); break;		/* POWER_SETTLING */
		case 3: run(p); break;				/* RUNNING */
		case 4: run(p); assert(amp_exec_stop(&w.e) == 0); break; /* IDLE_WAIT */
		case 5: run(p); assert(amp_exec_fault(&w.e) == 0); break; /* FAULT, pending */
		case 6: run(p); assert(amp_exec_fault(&w.e) == 0);
			advance(p, MUTE_MS); break;		/* FAULT, done */
		}
		assert(amp_exec_shutdown(&w.e, true) == 0);
		assert(!w.power && !w.rail && w.unmutes == (i >= 3));
		if (i >= 3)
			assert(w.muted && w.min_mute_gap >= MUTE_MS);
		calls = w.calls;
		advance(p, 10 * IDLE_MS);
		amp_exec_timer(&w.e);
		assert(amp_exec_play(&w.e) < 0 && amp_exec_stop(&w.e) < 0);
		assert(amp_exec_fault(&w.e) < 0 && amp_exec_set_user_mute(&w.e, false) < 0);
		assert(amp_exec_shutdown(&w.e, true) == 0 && w.calls == calls);
	}

	/* Remove with the stop's mute write failing: fault, immediate off. */
	setup(p);
	run(p);
	w.mute_error = -7;
	assert(amp_exec_shutdown(&w.e, true) == -7);
	assert(!w.power && !w.rail && phase(p) == AMP_FAULT);

	/* uv36 counts only after the rail has been on for ARM_MS, as in stock,
	 * and a replay during the idle wait keeps the rail's original time. */
	setup(p);
	assert(amp_exec_play(&w.e) == 0);
	w.uv = true;	/* reads low before the rail is up: expected, ignored */
	for (i = 0; i < ARM_MS / POLL_MS - 1; i++) {
		advance(p, POLL_MS);
		assert(amp_exec_poll(&w.e) == 0);
	}
	assert(phase(p) == AMP_RUNNING);
	w.uv = false;
	advance(p, POLL_MS);
	assert(amp_exec_poll(&w.e) == 0 && w.e.s.rail_armed);
	assert(amp_exec_stop(&w.e) == 0);
	advance(p, POLL_MS);
	assert(amp_exec_play(&w.e) == 0 && w.e.s.rail_armed);
	w.uv = true;
	assert(amp_exec_poll(&w.e) < 0 && w.muted && w.power);
	advance(p, MUTE_MS);
	assert(!w.power && !w.rail && !w.e.s.rail_armed);
	/* The uv36 input can't be read with the rail off, so it doesn't
	 * block the clear; the next start re-arms it after ARM_MS again. */
	assert(amp_exec_play(&w.e) == 0 && !w.e.s.rail_armed);
	assert(amp_exec_poll(&w.e) == 0);

	/* A stop and replay before arming keeps the first rail-on time. */
	setup(p);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, POLL_MS);
	assert(amp_exec_stop(&w.e) == 0);
	advance(p, POLL_MS);
	assert(amp_exec_play(&w.e) == 0);
	advance(p, ARM_MS - 2 * POLL_MS);
	assert(amp_exec_poll(&w.e) == 0 && w.e.s.rail_armed);

	/* With rail_settle_ms == rail_arm_ms the
	 * power-up step and the arming fall due together. The step must arm
	 * and check uv36 itself, so a low uv36 never powers the stage. */
	{
		static const struct amp_exec_timings same = { ARM_MS, STAGE_MS,
			MUTE_MS, IDLE_MS, ARM_MS };

		setup(p);
		assert(amp_exec_init(&w.e, &gpio, p, &plat, p, &same) == 0);
		amp_exec_inputs_verified(&w.e);
		assert(amp_exec_play(&w.e) == 0);
		w.uv = true;
		advance(p, ARM_MS);	/* no poll ran: the step alone decides */
		assert(phase(p) == AMP_FAULT && w.power_ons == 0 && w.muted);
		advance(p, MUTE_MS);
		assert(!w.rail);
	}

	/* An always-valid input asserting while running: fault from the poll. */
	setup(p);
	run(p);
	w.fault = true;
	assert(amp_exec_poll(&w.e) < 0 && w.muted);
	advance(p, MUTE_MS);
	assert(!w.power && !w.rail && phase(p) == AMP_FAULT);

	/* The stream drives the amp like play/stop: up from OFF, idle after
	 * the stream ends, resumed by the next stream within the idle time. */
	setup(p);
	assert(amp_exec_stream(&w.e, true) == 0 && w.rail && w.muted);
	assert(amp_exec_stream(&w.e, true) == 0);	/* prepare again: no-op */
	advance(p, RAIL_MS + STAGE_MS);
	assert(phase(p) == AMP_RUNNING && !w.muted && w.power);
	assert(amp_exec_stream(&w.e, false) == 0 && w.muted);
	assert(phase(p) == AMP_IDLE_WAIT && w.power);
	advance(p, IDLE_MS / 2);
	assert(amp_exec_stream(&w.e, true) == 0);	/* the full start, powered */
	advance(p, RAIL_MS + STAGE_MS);
	assert(phase(p) == AMP_RUNNING && !w.muted && w.power_offs == 0);
	assert(amp_exec_stream(&w.e, false) == 0);
	advance(p, IDLE_MS + MUTE_MS);
	assert(phase(p) == AMP_OFF && !w.power && !w.rail);

	/* A stream never clears a fault, even once the input reads inactive:
	 * no psreset pulse, no power-up, until a user's play clears it. */
	setup(p);
	run(p);
	w.fault = true;
	assert(amp_exec_poll(&w.e) < 0);
	advance(p, MUTE_MS);
	assert(phase(p) == AMP_FAULT);
	w.fault = false;
	assert(amp_exec_stream(&w.e, true) < 0);
	assert(w.pulses == 0 && !w.rail && !w.power && phase(p) == AMP_FAULT);
	assert(amp_exec_stream(&w.e, false) == 0 && phase(p) == AMP_FAULT);
	assert(amp_exec_play(&w.e) == 0 && w.rail);	/* the user's clear */

	test_thermal();

	puts("amp_exec: executor tests passed (host model, virtual clock)");
	return 0;
}
