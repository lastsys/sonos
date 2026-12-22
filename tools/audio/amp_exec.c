/* SPDX-License-Identifier: GPL-2.0-only */
/**
 * @file amp_exec.c
 * @brief Serialized executor for the amplifier decision core.
 *
 * Every entry point holds the platform lock for its whole duration, so the
 * core and every physical operation are serialized. At most one deferred
 * step is pending; it carries the core generation it belongs to and an
 * absolute deadline, so a stale or early timer firing does nothing.
 */
#include "amp_exec.h"

/** errno value returned (negated) once the executor has been removed. */
#define AMP_EXEC_ENODEV 19

/**
 * @brief Arm @p step for @p token, due @p ms from now.
 *
 * @param e      executor.
 * @param step   step to run.
 * @param token  core generation the step belongs to.
 * @param ms     delay.
 */
static void schedule(struct amp_exec *e, enum amp_exec_step step,
		     unsigned int token, unsigned int ms)
{
	e->step = step;
	e->token = token;
	e->due = e->plat->now_ms(e->pctx) + ms;
	e->plat->arm(e->pctx, ms);
}

/**
 * @brief Keep the pending step consistent with the core after a core call.
 *
 * A fault from any path (including reads and writes inside other entry
 * points) leaves its power-down pending: arm it once per fault generation.
 *
 * @param e  executor.
 */
static void reconcile(struct amp_exec *e)
{
	struct amp_state *s = &e->s;

	switch (s->phase) {
	case AMP_FAULT:
		if (!s->shutdown_pending)
			e->step = AMP_STEP_NONE;
		else if (e->step != AMP_STEP_FAULT_OFF || e->token != s->generation)
			schedule(e, AMP_STEP_FAULT_OFF, s->generation,
				 e->t.mute_delay_ms);
		break;
	case AMP_OFF:
	case AMP_RUNNING:
		e->step = AMP_STEP_NONE;
		break;
	default:
		break; /* STARTING, POWER_SETTLING, IDLE_WAIT: set by the caller */
	}
}

int amp_exec_init(struct amp_exec *e, const struct amp_ops *ops, void *ctx,
		  const struct amp_exec_platform *plat, void *pctx,
		  const struct amp_exec_timings *t)
{
	if (!ops || !plat || !t || !plat->lock || !plat->unlock ||
	    !plat->now_ms || !plat->arm || !plat->sleep_ms)
		return -1;
	if (!t->rail_settle_ms || !t->stage_settle_ms || !t->mute_delay_ms ||
	    !t->idle_ms || !t->rail_arm_ms)
		return -1;
	amp_init(&e->s);
	e->ops = ops;
	e->ctx = ctx;
	e->plat = plat;
	e->pctx = pctx;
	e->t = *t;
	e->step = AMP_STEP_NONE;
	e->token = 0;
	e->due = 0;
	e->dead = false;
	e->rail_on_at = 0;
	e->wanted = false;
	return 0;
}

void amp_exec_inputs_verified(struct amp_exec *e)
{
	e->plat->lock(e->pctx);
	e->s.inputs_verified = true;
	e->plat->unlock(e->pctx);
}

/* Start or resume; never clears a fault (amp_start refuses while latched). */
static int start_locked(struct amp_exec *e)
{
	bool was_off = e->s.phase == AMP_OFF;
	unsigned int tok;
	int ret;

	ret = amp_start(&e->s, e->ops, e->ctx, &tok);
	if (ret == 0 && was_off)
		e->rail_on_at = e->plat->now_ms(e->pctx);
	/* A repeated start while starting keeps the step already armed. */
	if (ret == 0 && e->s.phase == AMP_STARTING &&
	    !(e->step == AMP_STEP_POWER_READY && e->token == tok))
		schedule(e, AMP_STEP_POWER_READY, tok, e->t.rail_settle_ms);
	return ret;
}

int amp_exec_play(struct amp_exec *e)
{
	int ret = -AMP_EXEC_ENODEV;

	e->plat->lock(e->pctx);
	if (!e->dead) {
		e->wanted = true;
		ret = amp_user_clear(&e->s, e->ops, e->ctx);
		if (ret >= 0)
			ret = start_locked(e);
	}
	reconcile(e);
	e->plat->unlock(e->pctx);
	return ret;
}

int amp_exec_stream(struct amp_exec *e, bool active)
{
	int ret = -AMP_EXEC_ENODEV;

	if (!active)
		return amp_exec_stop(e);
	e->plat->lock(e->pctx);
	if (!e->dead) {
		e->wanted = true;
		ret = start_locked(e);
	}
	reconcile(e);
	e->plat->unlock(e->pctx);
	return ret;
}

int amp_exec_stop(struct amp_exec *e)
{
	unsigned int tok;
	int ret = -AMP_EXEC_ENODEV;

	e->plat->lock(e->pctx);
	if (!e->dead) {
		ret = 0;
		e->wanted = false;
		if (e->s.phase == AMP_STARTING || e->s.phase == AMP_POWER_SETTLING ||
		    e->s.phase == AMP_RUNNING) {
			ret = amp_stop(&e->s, e->ops, e->ctx, &tok);
			if (ret == 0)
				schedule(e, AMP_STEP_IDLE_OFF, tok, e->t.idle_ms);
		}
		reconcile(e);
	}
	e->plat->unlock(e->pctx);
	return ret;
}

void amp_exec_set_idle_ms(struct amp_exec *e, unsigned int ms)
{
	e->plat->lock(e->pctx);
	if (ms) {
		e->t.idle_ms = ms;
		if (!e->dead && e->step == AMP_STEP_IDLE_OFF)
			schedule(e, AMP_STEP_IDLE_OFF, e->token, ms);
	}
	e->plat->unlock(e->pctx);
}

int amp_exec_set_user_mute(struct amp_exec *e, bool mute)
{
	int ret = -AMP_EXEC_ENODEV;

	e->plat->lock(e->pctx);
	if (!e->dead) {
		ret = amp_set_user_mute(&e->s, e->ops, e->ctx, mute);
		reconcile(e);
	}
	e->plat->unlock(e->pctx);
	return ret;
}

int amp_exec_fault(struct amp_exec *e)
{
	int ret = -AMP_EXEC_ENODEV;

	e->plat->lock(e->pctx);
	if (!e->dead) {
		ret = amp_fault(&e->s, e->ops, e->ctx);
		reconcile(e);
	}
	e->plat->unlock(e->pctx);
	return ret;
}

int amp_exec_reset_fault(struct amp_exec *e, bool inputs_inactive)
{
	int ret = -AMP_EXEC_ENODEV;

	e->plat->lock(e->pctx);
	if (!e->dead) {
		ret = amp_reset_fault(&e->s, inputs_inactive);
		reconcile(e);
	}
	e->plat->unlock(e->pctx);
	return ret;
}

/**
 * @brief Arm the uv36 check once the rail has been on long enough.
 *
 * Called by the poll and before every timed step, so a step falling due
 * together with the arming (rail_settle_ms == rail_arm_ms) checks uv36.
 *
 * @param e  executor.
 */
static void maybe_arm(struct amp_exec *e)
{
	if ((long)(e->plat->now_ms(e->pctx) - e->rail_on_at) >=
	    (long)e->t.rail_arm_ms)
		amp_arm_rail_checks(&e->s);	/* no-op with the rail off */
}

int amp_exec_poll(struct amp_exec *e)
{
	int ret = -AMP_EXEC_ENODEV;

	e->plat->lock(e->pctx);
	if (!e->dead) {
		ret = amp_thermal_recover(&e->s, e->ops, e->ctx);
		if (ret > 0)
			ret = e->wanted ? start_locked(e) : 0;
		if (ret == 0) {
			maybe_arm(e);
			ret = amp_poll(&e->s, e->ops, e->ctx);
		}
		reconcile(e);
	}
	e->plat->unlock(e->pctx);
	return ret;
}

bool amp_exec_wants_poll(struct amp_exec *e)
{
	bool ret;

	e->plat->lock(e->pctx);
	switch (e->s.phase) {
	case AMP_STARTING:
	case AMP_POWER_SETTLING:
	case AMP_RUNNING:
	case AMP_IDLE_WAIT:
		ret = !e->dead;
		break;
	case AMP_FAULT:
		ret = !e->dead && e->s.fault_thermal;
		break;
	default:
		ret = false;
		break;
	}
	e->plat->unlock(e->pctx);
	return ret;
}

void amp_exec_timer(struct amp_exec *e)
{
	unsigned long now;
	enum amp_exec_step step;
	unsigned int tok, next;

	e->plat->lock(e->pctx);
	if (e->dead || e->step == AMP_STEP_NONE)
		goto out;
	now = e->plat->now_ms(e->pctx);
	if ((long)(now - e->due) < 0) {
		/* Early or spurious: the step was re-armed after this firing
		 * was queued. Wait for the remainder. */
		e->plat->arm(e->pctx, (unsigned int)(e->due - now));
		goto out;
	}
	step = e->step;
	tok = e->token;
	e->step = AMP_STEP_NONE;
	maybe_arm(e);
	switch (step) {
	case AMP_STEP_POWER_READY:
		if (amp_power_ready(&e->s, e->ops, e->ctx, tok, &next) == 0)
			schedule(e, AMP_STEP_SETTLE, next, e->t.stage_settle_ms);
		break;
	case AMP_STEP_SETTLE:
		(void)amp_settle(&e->s, e->ops, e->ctx, tok);
		break;
	case AMP_STEP_IDLE_OFF:
		(void)amp_idle_expired(&e->s, e->ops, e->ctx, tok);
		break;
	case AMP_STEP_FAULT_OFF:
		(void)amp_fault_shutdown(&e->s, e->ops, e->ctx, tok);
		break;
	case AMP_STEP_NONE:
		break;
	}
	reconcile(e);
out:
	e->plat->unlock(e->pctx);
}

int amp_exec_shutdown(struct amp_exec *e, bool final)
{
	struct amp_state *s = &e->s;
	unsigned int tok;
	int ret = 0, r;

	e->plat->lock(e->pctx);
	if (e->dead)
		goto out;
	e->step = AMP_STEP_NONE;
	e->wanted = false;
	switch (s->phase) {
	case AMP_STARTING:
	case AMP_POWER_SETTLING:
	case AMP_RUNNING:
		ret = amp_stop(s, e->ops, e->ctx, &tok);
		if (ret == 0) {
			e->plat->sleep_ms(e->pctx, e->t.mute_delay_ms);
			r = amp_idle_expired(s, e->ops, e->ctx, tok);
			ret = r < 0 ? r : 0;
		}
		break;
	case AMP_IDLE_WAIT:
		/* Muted since the stop, which may have been just now. */
		e->plat->sleep_ms(e->pctx, e->t.mute_delay_ms);
		r = amp_idle_expired(s, e->ops, e->ctx, s->generation);
		ret = r < 0 ? r : 0;
		break;
	case AMP_OFF:
	case AMP_FAULT:
		break;
	}
	/* A fault, already latched or raised above, finishes its power-down. */
	if (s->phase == AMP_FAULT && s->shutdown_pending) {
		e->plat->sleep_ms(e->pctx, e->t.mute_delay_ms);
		r = amp_fault_shutdown(s, e->ops, e->ctx, s->generation);
		if (!ret)
			ret = r;
	}
	e->step = AMP_STEP_NONE;
	if (final)
		e->dead = true;
out:
	e->plat->unlock(e->pctx);
	return ret;
}

enum amp_phase amp_exec_phase(struct amp_exec *e)
{
	enum amp_phase p;

	e->plat->lock(e->pctx);
	p = e->s.phase;
	e->plat->unlock(e->pctx);
	return p;
}
