/* SPDX-License-Identifier: GPL-2.0-only */
/**
 * @file amp_state.c
 * @brief Implementation of the amplifier lifecycle decision core.
 *
 * Callbacks acknowledge commands, not physical states. Errors latch a fault;
 * shutdown is best effort and its errors remain visible. All entry
 * points assume the executor's state lock is held; see amp_state.h.
 */
#include "amp_state.h"

void amp_init(struct amp_state *s)
{
	s->phase = AMP_OFF;
	s->generation = 0;
	s->user_mute = false;
	s->fault_latched = false;
	s->fault_thermal = false;
	s->inputs_verified = false;
	s->hw_muted = false;
	s->mute_known = false;
	s->power_off_confirmed = false;
	s->rail_off_confirmed = false;
	s->shutdown_pending = false;
	s->rail_armed = false;
}

/**
 * @brief Apply a mute write and remember the last successful level.
 *
 * @param s       state whose @c hw_muted tracks the applied level.
 * @param ops     physical operations.
 * @param ctx     executor context passed to @p ops.
 * @param assert  true to assert mute, false to release it.
 *
 * @return 0 on success, negative when the write failed (level unknown).
 */
static int do_mute(struct amp_state *s, const struct amp_ops *ops,
		   void *ctx, bool assert)
{
	int ret;

	if (!ops->mute) {
		s->mute_known = false;
		return -1;
	}
	ret = ops->mute(ctx, assert);
	if (ret < 0) {
		s->mute_known = false;
		return ret;
	}
	s->hw_muted = assert;
	s->mute_known = true;
	return 0;
}

/**
 * @brief Apply a stage-power write and track its off acknowledgement.
 *
 * @param s   state whose @c power_off_confirmed tracks the result.
 * @param ops physical operations.
 * @param ctx executor context passed to @p ops.
 * @param on  true to switch the stage on, false to remove power.
 *
 * @return the ops result: 0 on success, negative on failure.
 */
static int do_power(struct amp_state *s, const struct amp_ops *ops,
		    void *ctx, bool on)
{
	int ret;

	s->power_off_confirmed = false;
	if (!ops->power)
		return -1;
	ret = ops->power(ctx, on);
	s->power_off_confirmed = ret == 0 && !on;
	return ret;
}

/**
 * @brief Apply a rail-gate write and track its off acknowledgement.
 *
 * @param s   state whose @c rail_off_confirmed tracks the result.
 * @param ops physical operations.
 * @param ctx executor context passed to @p ops.
 * @param on  true to gate the rail on, false to remove it.
 *
 * @return the ops result: 0 on success, negative on failure.
 */
static int do_rail(struct amp_state *s, const struct amp_ops *ops,
		   void *ctx, bool on)
{
	int ret;

	s->rail_off_confirmed = false;
	if (!on)
		s->rail_armed = false;
	if (!ops->rail)
		return -1;
	ret = ops->rail(ctx, on);
	s->rail_off_confirmed = ret == 0 && !on;
	return ret;
}

/**
 * @brief Read the required fault inputs; a failed read or asserted fault
 *        enters FAULT (and a failed read also clears inputs_verified).
 *
 * The temperatures come last, so a fault counts as thermal only if every
 * other input read inactive.
 *
 * @param s    state.
 * @param ops  physical operations.
 * @param ctx  executor context passed to @p ops.
 *
 * @return 0 when inactive, negative otherwise.
 */
static int check_fault(struct amp_state *s, const struct amp_ops *ops, void *ctx)
{
	bool asserted = true, hot = false;
	int ret = ops->fault_read ? ops->fault_read(ctx, AMP_IN_ALWAYS, &asserted) : -1;

	if (ret == 0 && !asserted && s->rail_armed)
		ret = ops->fault_read(ctx, AMP_IN_RAIL, &asserted);
	if (ret == 0 && !asserted && ops->temp_read) {
		enum amp_temp temp = AMP_TEMP_HOT;

		ret = ops->temp_read(ctx, &temp);
		hot = ret == 0 && temp == AMP_TEMP_HOT;
	}

	if (ret < 0 || asserted || hot) {
		if (ret < 0)
			s->inputs_verified = false;
		/* An unacknowledged mute makes it an ordinary latched fault. */
		if (amp_fault(s, ops, ctx) == 0)
			s->fault_thermal = hot;
		return ret < 0 ? ret : -1;
	}
	return 0;
}

int amp_start(struct amp_state *s, const struct amp_ops *ops, void *ctx,
	      unsigned int *token)
{
	int ret;

	if (s->fault_latched || !s->inputs_verified)
		return -1;
	if (!ops->mute || !ops->rail || !ops->power || !ops->fault_read)
		return -1;
	if (s->phase == AMP_STARTING || s->phase == AMP_POWER_SETTLING ||
	    s->phase == AMP_RUNNING) {
		if (token)
			*token = s->generation;
		return 0;
	}
	/* Mute must be acknowledged as asserted before any power-up step. */
	if (!s->mute_known || !s->hw_muted) {
		ret = do_mute(s, ops, ctx, true);
		if (ret < 0) {
			(void)amp_fault(s, ops, ctx);
			return ret;
		}
	}
	ret = check_fault(s, ops, ctx);
	if (ret < 0)
		return ret;
	/* Rail before stage power. From OFF the stage may be in an unknown
	 * (first start) or unacknowledged state, so command it off before the
	 * rail comes on. From IDLE_WAIT both are still on, in that order. */
	if (s->phase == AMP_OFF && !s->power_off_confirmed) {
		ret = do_power(s, ops, ctx, false);
		if (ret < 0) {
			(void)amp_fault(s, ops, ctx);
			return ret;
		}
	}
	ret = do_rail(s, ops, ctx, true);
	if (ret < 0) {
		(void)amp_fault(s, ops, ctx);
		return ret;
	}
	s->generation++;
	s->phase = AMP_STARTING;
	if (token)
		*token = s->generation;
	return 0;
}

int amp_power_ready(struct amp_state *s, const struct amp_ops *ops, void *ctx,
		    unsigned int token, unsigned int *settle_token)
{
	int ret;

	if (token != s->generation || s->phase != AMP_STARTING)
		return -1;
	if (s->fault_latched || !s->inputs_verified)
		return -1;
	ret = check_fault(s, ops, ctx);
	if (ret < 0)
		return ret;
	ret = do_power(s, ops, ctx, true);
	if (ret < 0) {
		(void)amp_fault(s, ops, ctx);
		return ret;
	}
	s->phase = AMP_POWER_SETTLING;
	s->generation++;
	if (settle_token)
		*settle_token = s->generation;
	return 0;
}

int amp_settle(struct amp_state *s, const struct amp_ops *ops, void *ctx,
	       unsigned int token)
{
	int ret;

	if (token != s->generation || s->phase != AMP_POWER_SETTLING ||
	    s->fault_latched || !s->inputs_verified)
		return -1;
	ret = check_fault(s, ops, ctx);
	if (ret < 0)
		return ret;
	if (!s->user_mute) {
		ret = do_mute(s, ops, ctx, false);
		if (ret < 0) {
			(void)amp_fault(s, ops, ctx);
			return ret;
		}
	}
	s->phase = AMP_RUNNING;
	return s->user_mute ? 1 : 0;
}

int amp_stop(struct amp_state *s, const struct amp_ops *ops, void *ctx,
	     unsigned int *token)
{
	int ret;

	if (s->phase != AMP_STARTING && s->phase != AMP_POWER_SETTLING &&
	    s->phase != AMP_RUNNING)
		return -1;
	/* Mute first (pop suppression), then arm the idle deadline; power
	 * removal happens at amp_idle_expired, token-gated. */
	if (!s->mute_known || !s->hw_muted) {
		ret = do_mute(s, ops, ctx, true);
		if (ret < 0) {
			(void)amp_fault(s, ops, ctx);
			return ret;
		}
	}
	s->generation++;
	s->phase = AMP_IDLE_WAIT;
	if (token)
		*token = s->generation;
	return 0;
}

int amp_idle_expired(struct amp_state *s, const struct amp_ops *ops,
		     void *ctx, unsigned int token)
{
	int mret, pret, rret;

	if (token != s->generation || s->phase != AMP_IDLE_WAIT)
		return 0; /* stale deadline: a restart superseded it */
	/* Mute has been asserted since amp_stop(), so no further wait is due. */
	mret = do_mute(s, ops, ctx, true);
	pret = do_power(s, ops, ctx, false);
	rret = do_rail(s, ops, ctx, false);
	s->generation++;
	if (mret < 0 || pret < 0 || rret < 0) {
		/* Every step was attempted; latch without retrying. */
		s->fault_latched = true;
		s->fault_thermal = false;
		s->phase = AMP_FAULT;
		s->shutdown_pending = false;
		return mret < 0 ? mret : pret < 0 ? pret : rret;
	}
	s->phase = AMP_OFF;
	return 1;
}

int amp_fault(struct amp_state *s, const struct amp_ops *ops, void *ctx)
{
	int ret;

	s->generation++; /* invalidate any pending settle/idle decision */
	s->fault_latched = true;
	s->fault_thermal = false; /* check_fault() sets it for a trip */
	s->phase = AMP_FAULT;
	ret = do_mute(s, ops, ctx, true);
	if (ret == 0) {
		/* Power and rail come off once the mute has propagated: the
		 * executor waits, then calls amp_fault_shutdown(generation). */
		s->shutdown_pending = true;
		return 0;
	}
	/* Mute unacknowledged: waiting gains nothing, so remove both now.
	 * Their errors stay visible in the off acknowledgements. */
	s->shutdown_pending = false;
	(void)do_power(s, ops, ctx, false);
	(void)do_rail(s, ops, ctx, false);
	return ret;
}

int amp_fault_shutdown(struct amp_state *s, const struct amp_ops *ops,
		       void *ctx, unsigned int token)
{
	int power_ret, rail_ret;

	if (s->phase != AMP_FAULT || !s->shutdown_pending ||
	    token != s->generation)
		return 0; /* stale: a later fault armed its own shutdown */
	s->shutdown_pending = false;
	power_ret = do_power(s, ops, ctx, false);
	rail_ret = do_rail(s, ops, ctx, false);
	return power_ret < 0 ? power_ret : rail_ret;
}

int amp_set_user_mute(struct amp_state *s, const struct amp_ops *ops,
		      void *ctx, bool mute)
{
	int ret;

	s->user_mute = mute;
	if (s->phase != AMP_RUNNING || s->fault_latched)
		return 0;
	if (!mute && check_fault(s, ops, ctx) < 0)
		return -1;
	/* Hardware mute = user_mute || any other mute reason. */
	if (s->mute_known && mute == s->hw_muted)
		return 0;
	ret = do_mute(s, ops, ctx, mute);
	if (ret < 0)
		(void)amp_fault(s, ops, ctx);
	return ret;
}

int amp_reset_fault(struct amp_state *s, bool inputs_verified_and_inactive)
{
	if (s->phase != AMP_FAULT || !inputs_verified_and_inactive ||
	    s->shutdown_pending || !s->mute_known || !s->hw_muted ||
	    !s->power_off_confirmed || !s->rail_off_confirmed)
		return -1;
	s->generation++;
	s->inputs_verified = true;
	s->fault_latched = false;
	s->fault_thermal = false;
	s->phase = AMP_OFF;
	return 0;
}

/**
 * @brief Whether the rail is on by design in the current phase.
 *
 * @param s  state.
 *
 * @return true from STARTING to IDLE_WAIT.
 */
static bool rail_phase(const struct amp_state *s)
{
	return s->phase == AMP_STARTING || s->phase == AMP_POWER_SETTLING ||
	       s->phase == AMP_RUNNING || s->phase == AMP_IDLE_WAIT;
}

void amp_arm_rail_checks(struct amp_state *s)
{
	if (rail_phase(s))
		s->rail_armed = true;
}

int amp_poll(struct amp_state *s, const struct amp_ops *ops, void *ctx)
{
	if (!rail_phase(s))
		return 0;
	return check_fault(s, ops, ctx);
}

int amp_thermal_recover(struct amp_state *s, const struct amp_ops *ops,
			void *ctx)
{
	enum amp_temp temp = AMP_TEMP_HOT;
	bool asserted = true;
	int ret;

	if (s->phase != AMP_FAULT || !s->fault_thermal || s->shutdown_pending)
		return 0;
	ret = ops->fault_read(ctx, AMP_IN_ALWAYS, &asserted);
	if (ret == 0 && !asserted)
		ret = ops->temp_read(ctx, &temp);
	if (ret < 0)
		s->inputs_verified = false;
	if (ret < 0 || asserted) {
		s->fault_thermal = false;
		return ret < 0 ? ret : -1;
	}
	if (temp != AMP_TEMP_COOL)
		return 0;
	if (amp_reset_fault(s, true) < 0) {
		s->fault_thermal = false;	/* an output is unacknowledged */
		return -1;
	}
	return 1;
}

int amp_user_clear(struct amp_state *s, const struct amp_ops *ops, void *ctx)
{
	bool asserted = true;
	int ret;

	if (s->phase != AMP_FAULT)
		return 0;
	if (s->shutdown_pending || !ops->fault_read)
		return -1;
	if (ops->temp_read) {
		enum amp_temp temp = AMP_TEMP_HOT;

		ret = ops->temp_read(ctx, &temp);
		if (ret < 0) {
			s->inputs_verified = false;
			return ret;
		}
		if (temp == AMP_TEMP_HOT)
			return -1;	/* no psreset pulse can help */
	}
	ret = ops->fault_read(ctx, AMP_IN_ALWAYS, &asserted);
	if (ret == 0 && asserted && ops->ps_reset && ops->ps_reset(ctx) == 0)
		ret = ops->fault_read(ctx, AMP_IN_ALWAYS, &asserted);
	if (ret < 0) {
		s->inputs_verified = false;
		return ret;
	}
	if (asserted)
		return -1;
	return amp_reset_fault(s, true);
}

void amp_inputs_lost(struct amp_state *s, const struct amp_ops *ops,
		     void *ctx)
{
	(void)amp_fault(s, ops, ctx);
	s->inputs_verified = false;
}
