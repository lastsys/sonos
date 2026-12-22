/* SPDX-License-Identifier: GPL-2.0-only */
/* Host-only regression tests. Callback state is NOT electrical readback. */
#include "amp_state.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fake {
	bool muted, power, rail, fault, uv, psreset_clears;
	int mute_error, power_error, rail_error, read_error;
	unsigned int mute_calls, power_calls, rail_calls, uv_reads, pulses;
};
static int mute(void *ctx, bool on)
{
	struct fake *f = ctx;
	f->mute_calls++;
	if (f->mute_error) return f->mute_error;
	f->muted = on;
	return 0;
}
static int power(void *ctx, bool on)
{
	struct fake *f = ctx;
	f->power_calls++;
	if (f->power_error) return f->power_error;
	/* Power-up must follow rail-on under mute. */
	if (on) assert(f->muted && f->rail);
	f->power = on;
	return 0;
}
static int rail(void *ctx, bool on)
{
	struct fake *f = ctx;
	f->rail_calls++;
	if (f->rail_error) return f->rail_error;
	/* Rail-on needs mute, and never comes up under a powered stage. */
	if (on) assert(f->muted && (!f->power || f->rail));
	f->rail = on;
	return 0;
}
static int read_fault(void *ctx, unsigned int which, bool *value)
{
	struct fake *f = ctx;
	if (f->read_error) return f->read_error;
	if (which == AMP_IN_RAIL) {
		f->uv_reads++;
		*value = f->uv;
	} else {
		*value = f->fault;
	}
	return 0;
}
static int ps_reset(void *ctx)
{
	struct fake *f = ctx;
	f->pulses++;
	if (f->psreset_clears) f->fault = false;
	return 0;
}
static const struct amp_ops ops = { rail, power, mute, read_fault, NULL, NULL };
static const struct amp_ops ops_reset = { rail, power, mute, read_fault, ps_reset, NULL };
static void setup(struct amp_state *s, struct fake *f)
{
	memset(f, 0, sizeof(*f));
	amp_init(s);
	s->inputs_verified = true; /* simulated board verification */
}
/* Second fault step, after the executor's mute propagation wait. */
static int shutdown(struct amp_state *s, struct fake *f)
{
	assert(s->phase == AMP_FAULT && s->shutdown_pending && f->muted);
	return amp_fault_shutdown(s, &ops, f, s->generation);
}
static unsigned int start(struct amp_state *s, struct fake *f)
{
	unsigned int t, next;
	assert(amp_start(s, &ops, f, &t) == 0);
	assert(f->muted && f->rail && !f->power);
	assert(amp_settle(s, &ops, f, t) < 0);
	/* The test executor models two distinct externally scheduled waits. */
	assert(amp_power_ready(s, &ops, f, t, &next) == 0);
	assert(f->power && f->muted && next != t);
	assert(amp_settle(s, &ops, f, t) < 0);
	return next;
}
/* A restart from IDLE_WAIT: rail and stage are still on, so only the waits remain. */
static unsigned int restart(struct amp_state *s, struct fake *f)
{
	unsigned int t, next;
	assert(s->phase == AMP_IDLE_WAIT);
	assert(amp_start(s, &ops, f, &t) == 0);
	assert(f->muted && f->rail && f->power);
	assert(amp_power_ready(s, &ops, f, t, &next) == 0);
	return next;
}
int main(void)
{
	struct amp_state s;
	struct fake f;
	struct amp_ops missing = ops;
	unsigned int t, idle, repeated;
	int error;

	setup(&s, &f);
	assert(!s.mute_known && !s.power_off_confirmed && !s.rail_off_confirmed);
	missing.fault_read = NULL;
	assert(amp_start(&s, &missing, &f, &t) < 0);
	assert(!f.rail_calls && !f.power_calls);
	t = start(&s, &f);
	assert(f.mute_calls == 1); /* first start physically requests mute */
	assert(f.power_calls == 2); /* stage commanded off before rail, then on */
	assert(amp_start(&s, &ops, &f, &repeated) == 0 && repeated == t);
	assert(amp_settle(&s, &ops, &f, t) == 0 && !f.muted);
	assert(amp_stop(&s, &ops, &f, &idle) == 0 && f.muted);
	assert(amp_idle_expired(&s, &ops, &f, idle) == 1);
	assert(s.phase == AMP_OFF && !f.power && !f.rail);

	/* Stale stage and idle decisions cannot act after stop/restart. */
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_stop(&s, &ops, &f, &idle) == 0);
	assert(amp_settle(&s, &ops, &f, t) < 0);
	assert(amp_start(&s, &ops, &f, &t) == 0);
	assert(amp_idle_expired(&s, &ops, &f, idle) == 0);
	assert(amp_fault(&s, &ops, &f) == 0);
	assert(amp_reset_fault(&s, true) < 0); /* shutdown still pending */
	assert(shutdown(&s, &f) == 0 && !f.power && !f.rail);
	assert(amp_reset_fault(&s, false) < 0);
	assert(amp_reset_fault(&s, true) == 0);

	/* A stage left powered (unknown state at boot) is switched off before
	 * the rail comes on; the fake's rail() asserts the ordering. */
	setup(&s, &f);
	f.power = true;
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0);

	/* Fault entry mutes at once and leaves power and rail on until the
	 * second step; a later fault supersedes the first step's token. */
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0 && !f.muted);
	assert(amp_fault(&s, &ops, &f) == 0);
	assert(f.muted && f.power && f.rail && s.shutdown_pending);
	idle = s.generation;
	assert(amp_fault(&s, &ops, &f) == 0);
	assert(amp_fault_shutdown(&s, &ops, &f, idle) == 0 && f.power && f.rail);
	assert(shutdown(&s, &f) == 0 && !f.power && !f.rail && !s.shutdown_pending);
	assert(amp_fault_shutdown(&s, &ops, &f, s.generation) == 0);
	assert(amp_start(&s, &ops, &f, &t) < 0);

	/* Each failed shutdown operation must still attempt the other two.
	 * Reset cannot report OFF following any unacknowledged shutdown. */
	for (error = 0; error < 3; error++) {
		setup(&s, &f);
		t = start(&s, &f);
		assert(amp_settle(&s, &ops, &f, t) == 0);
		f.mute_calls = f.power_calls = f.rail_calls = 0;
		if (error == 0) f.mute_error = -5;
		if (error == 1) f.power_error = -6;
		if (error == 2) f.rail_error = -7;
		if (error == 0) {
			/* Unacknowledged mute: power and rail removed at once. */
			assert(amp_fault(&s, &ops, &f) == -5 && !s.shutdown_pending);
		} else {
			assert(amp_fault(&s, &ops, &f) == 0);
			assert(f.power_calls == 0 && f.rail_calls == 0);
			assert(shutdown(&s, &f) < 0);
		}
		assert(f.mute_calls == 1 && f.power_calls == 1 && f.rail_calls == 1);
		assert(s.phase == AMP_FAULT && amp_reset_fault(&s, true) < 0);
		f.mute_error = f.power_error = f.rail_error = 0;
		assert(amp_fault(&s, &ops, &f) == 0);
		assert(shutdown(&s, &f) == 0);
		assert(amp_reset_fault(&s, true) == 0);
	}

	/* Failed final unmute must not publish RUNNING. */
	setup(&s, &f);
	t = start(&s, &f);
	f.mute_error = -8;
	assert(amp_settle(&s, &ops, &f, t) == -8);
	assert(s.phase == AMP_FAULT && !f.power && !f.rail);

	/* Fault read failure is latched; missing reads are not silently skipped. */
	setup(&s, &f);
	t = start(&s, &f);
	f.read_error = -9;
	assert(amp_settle(&s, &ops, &f, t) == -9);
	assert(s.fault_latched && !s.inputs_verified && f.muted && f.power);
	assert(shutdown(&s, &f) == 0 && !f.power && !f.rail);
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_settle(&s, &missing, &f, t) < 0 && s.fault_latched);
	assert(shutdown(&s, &f) == 0 && !f.power && !f.rail);

	/* User mute survives startup, and user unmute rechecks faults. */
	setup(&s, &f);
	assert(amp_set_user_mute(&s, &ops, &f, true) == 0);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 1 && f.muted);
	f.fault = true;
	assert(amp_set_user_mute(&s, &ops, &f, false) < 0);
	assert(s.fault_latched && f.muted);
	assert(shutdown(&s, &f) == 0 && !f.power && !f.rail);

	/* Startup errors never reach RUNNING or release mute. */
	setup(&s, &f);
	f.mute_error = -10;
	assert(amp_start(&s, &ops, &f, &t) == -10);
	assert(s.fault_latched && !f.power && !f.rail);
	setup(&s, &f);
	f.rail_error = -11;
	assert(amp_start(&s, &ops, &f, &t) == -11);
	assert(s.fault_latched && f.muted && !f.power);
	assert(shutdown(&s, &f) == -11 && !f.power); /* rail-off also fails */
	setup(&s, &f);
	assert(amp_start(&s, &ops, &f, &t) == 0);
	f.power_error = -12;
	assert(amp_power_ready(&s, &ops, &f, t, &repeated) == -12);
	assert(s.fault_latched && f.muted && f.rail);
	assert(shutdown(&s, &f) == -12 && !f.rail); /* rail still attempted */

	/* STOP mute failure latches and still attempts shutdown. */
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0);
	f.mute_error = -13;
	assert(amp_stop(&s, &ops, &f, &idle) == -13);
	assert(s.fault_latched && !f.power && !f.rail);

	/* Idle power-off failure cannot hide a rail-off attempt or allow reset. */
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0);
	assert(amp_stop(&s, &ops, &f, &idle) == 0);
	f.power_error = -14;
	assert(amp_idle_expired(&s, &ops, &f, idle) == -14);
	assert(s.phase == AMP_FAULT && !f.rail);
	assert(amp_reset_fault(&s, true) < 0);
	/* uv36 is read only once the rail checks are armed, and a rail-off or
	 * fresh start disarms them; arming does nothing with the rail off. */
	setup(&s, &f);
	amp_arm_rail_checks(&s);
	assert(!s.rail_armed);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0);
	f.uv = true;
	assert(amp_poll(&s, &ops, &f) == 0 && f.uv_reads == 0);
	amp_arm_rail_checks(&s);
	assert(amp_poll(&s, &ops, &f) < 0 && f.uv_reads == 1);
	assert(s.phase == AMP_FAULT && f.muted && shutdown(&s, &f) == 0);
	assert(!s.rail_armed && amp_poll(&s, &ops, &f) == 0);

	/* The always-valid inputs are polled whenever the rail is on. */
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0);
	assert(amp_poll(&s, &ops, &f) == 0);
	f.fault = true;
	assert(amp_poll(&s, &ops, &f) < 0 && s.phase == AMP_FAULT);

	/* A user's clear: refused while the power-down is pending or the input
	 * is asserted; one psreset pulse on request, then cleared if inactive. */
	assert(amp_user_clear(&s, &ops_reset, &f) < 0);	/* shutdown pending */
	assert(f.pulses == 0);	/* no pulse until the power-down is done */
	assert(shutdown(&s, &f) == 0);
	assert(amp_user_clear(&s, &ops, &f) < 0 && s.phase == AMP_FAULT);
	assert(amp_user_clear(&s, &ops_reset, &f) < 0 && f.pulses == 1);
	f.psreset_clears = true;
	assert(amp_user_clear(&s, &ops_reset, &f) == 0 && f.pulses == 2);
	assert(s.phase == AMP_OFF && !s.fault_latched);
	assert(amp_user_clear(&s, &ops_reset, &f) == 0 && f.pulses == 2);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0 && !f.muted);
	/* A read error during a clear leaves the fault and the inputs unverified. */
	assert(amp_fault(&s, &ops, &f) == 0 && shutdown(&s, &f) == 0);
	f.read_error = -3;
	assert(amp_user_clear(&s, &ops, &f) == -3 && !s.inputs_verified);
	f.read_error = 0;
	assert(amp_user_clear(&s, &ops, &f) == 0 && s.inputs_verified);

	/* The rest come from the offline lifecycle model's tests,
	 * run here against the real state machine. */

	/* An old idle deadline cannot end a later idle period. */
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_stop(&s, &ops, &f, &idle) == 0);
	t = restart(&s, &f);
	assert(amp_stop(&s, &ops, &f, &repeated) == 0);
	assert(amp_idle_expired(&s, &ops, &f, idle) == 0 && s.phase == AMP_IDLE_WAIT && f.power);
	assert(amp_idle_expired(&s, &ops, &f, repeated) == 1 && s.phase == AMP_OFF);

	/* User mute survives a stop and a restart. */
	setup(&s, &f);
	assert(amp_set_user_mute(&s, &ops, &f, true) == 0);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 1 && f.muted);
	assert(amp_stop(&s, &ops, &f, &idle) == 0);
	assert(amp_idle_expired(&s, &ops, &f, idle) == 1);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 1 && f.muted && s.user_mute);

	/* A fault during the idle wait cancels the idle decision. */
	setup(&s, &f);
	t = start(&s, &f);
	assert(amp_settle(&s, &ops, &f, t) == 0);
	assert(amp_stop(&s, &ops, &f, &idle) == 0);
	assert(amp_fault(&s, &ops, &f) == 0);
	assert(amp_idle_expired(&s, &ops, &f, idle) == 0 && s.phase == AMP_FAULT);

	/* A latched fault refuses a start, and a user unmute does not clear it. */
	assert(shutdown(&s, &f) == 0);
	assert(amp_start(&s, &ops, &f, &t) < 0 && !f.rail && !f.power);
	(void)amp_set_user_mute(&s, &ops, &f, false);
	assert(s.fault_latched && s.phase == AMP_FAULT && f.muted);
	assert(amp_start(&s, &ops, &f, &t) < 0);

	puts("amp_state: regression tests passed (host model only)");
	return 0;
}
