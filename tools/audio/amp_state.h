/* SPDX-License-Identifier: GPL-2.0-only */
/**
 * @file amp_state.h
 * @brief Wembley amplifier lifecycle state machine — host-testable decision core.
 *
 * Experimental model, not a hardware executor. Callback acknowledgements
 * are not physical readback or proof of safety. Start now requires two
 * separate executor waits: rail -> amp_power_ready -> amp_settle.
 * Design: docs/hardware.md. This file contains NO GPIO, ALSA or
 * kernel code paths: all physical operations go through @ref amp_ops
 * callbacks so tests can inject errors and faults. It does not prove
 * electrical safety; hardware pin/polarity verification is a separate gate.
 *
 * Concurrency contract: every entry point must be called while the
 * executor holds its state lock; all physical operations run inside the
 * call. Timings (settle delay, idle deadline) are executor decisions —
 * this core only validates tokens when they expire.
 *
 * @see docs/hardware.md for the rationale and the hardware-verification
 *      gates that must pass before an executor may drive real GPIOs.
 */
#ifndef AMP_STATE_H
#define AMP_STATE_H

#ifdef __KERNEL__
#include <linux/types.h>	/* built into the kernel by the shim, see amp_exec.h */
#else
#include <stdbool.h>
#include <stddef.h>
#endif

/**
 * @brief Amplifier lifecycle phases (decision-level, not electrical proof).
 */
enum amp_phase {
	/** Idle phase; acknowledgement flags must be checked separately. */
	AMP_OFF = 0,
	/** Power-up begun: mute asserted, rail/power sequencing pending. */
	AMP_STARTING,
	/** Stage powered; executor must wait again before amp_settle(). */
	AMP_POWER_SETTLING,
	/** Streaming: transport active, mute follows user/stream policy. */
	AMP_RUNNING,
	/** Playback stopped: muted, shutdown armed, deadline pending. */
	AMP_IDLE_WAIT,
	/** Fault latched: shutdown attempted, success not assumed, no restart. */
	AMP_FAULT,
};

/**
 * @brief Fault input classes passed to amp_ops::fault_read.
 *
 * As the stock firmware reads them (docs/hardware.md).
 */
enum amp_input {
	/** psfault (PC11 low): valid any time. */
	AMP_IN_ALWAYS = 0,
	/** uv36 (PA25 low): valid only once the rail has been on for the
	 *  arming interval (stock 500 ms), see @ref amp_arm_rail_checks. */
	AMP_IN_RAIL = 1,
};

/** The temperature sensors together, as amp_ops::temp_read reports them. */
enum amp_temp {
	AMP_TEMP_COOL = 0,	/**< every sensor known and below the restart limit */
	AMP_TEMP_WARM,		/**< not tripped, but not known to be cool either */
	AMP_TEMP_HOT,		/**< a sensor is above the trip limit */
};

/**
 * @brief Physical operation callbacks injected by the executor.
 *
 * All write callbacks return 0 on success or a negative errno-style value
 * on failure. All callbacks are required for startup. Negative errors
 * latch faults and shutdown attempts retain errors. The executor must
 * aggregate every required board input in fault_read; this model cannot
 * verify electrical state, deadlines, or safe fallback sequencing.
 */
struct amp_ops {
	/** Set or clear the 36 V rail gate (stock en36v, PC20). */
	int (*rail)(void *ctx, bool on);
	/** Set or clear amplifier stage power (stock amp power, PC26). */
	int (*power)(void *ctx, bool on);
	/** Assert (true) or release (false) the hardware mute line. */
	int (*mute)(void *ctx, bool assert);
	/**
	 * Read one fault input.
	 *
	 * On success stores the fault level in @p asserted and returns 0;
	 * a negative return means "state unknown" and every caller treats
	 * that as a failure (fail closed), never as "inactive".
	 *
	 * @param which  an @ref amp_input class; the board layer aggregates
	 *               every input of that class.
	 */
	int (*fault_read)(void *ctx, unsigned int which, bool *asserted);
	/**
	 * Optional: one psreset pulse (stock: PC21 high for 500 µs). Used only
	 * on a user's request to clear a fault, never automatically.
	 */
	int (*ps_reset)(void *ctx);
	/**
	 * Optional: the temperatures. HOT is a fault like an asserted input; a
	 * negative return is "unknown" and treated the same way. Kept apart from
	 * fault_read because only an over-temperature trip clears by itself,
	 * see @ref amp_thermal_recover.
	 */
	int (*temp_read)(void *ctx, enum amp_temp *temp);
};

/**
 * @brief Amplifier lifecycle state (decision core only).
 *
 * Serialized by the caller: every entry point must be called while holding
 * the executor's state lock, and every physical operation runs inside the
 * call. Not a proof of electrical safety.
 */
struct amp_state {
	/** Current lifecycle phase. */
	enum amp_phase phase;
	/** Increments on every transition; invalidates stale decisions. */
	unsigned int generation;
	/** User-requested mute; survives stop/restart, never clears faults. */
	bool user_mute;
	/** Latched fault; cleared explicitly by @ref amp_reset_fault, or by
	 *  @ref amp_thermal_recover when @c fault_thermal is set. */
	bool fault_latched;
	/** The latched fault is an over-temperature trip and nothing else. Any
	 *  other fault, at the trip or while cooling, clears this for good. */
	bool fault_thermal;
	/** False when fault inputs are unknown; start is refused. */
	bool inputs_verified;
	/** Last acknowledged mute level; valid only when mute_known is true. */
	bool hw_muted;
	/** Last mute write acknowledged (command ack, not physical readback). */
	bool mute_known;
	/** Last stage-power write was an acknowledged off. */
	bool power_off_confirmed;
	/** Last rail write was an acknowledged off. */
	bool rail_off_confirmed;
	/** FAULT with mute acknowledged: power and rail still to be removed
	 *  by @ref amp_fault_shutdown after the mute propagation wait. */
	bool shutdown_pending;
	/** The rail has been on for the arming interval: uv36 is checked. */
	bool rail_armed;
};

/**
 * @brief Initialise an idle decision phase with unknown output states.
 *
 * inputs_verified and every output acknowledgement flag start false.
 * No physical operation occurs. First start must issue mute before rail-on.
 *
 * @param s  state to initialise.
 */
void amp_init(struct amp_state *s);

/**
 * @brief Begin a power-up: OFF/IDLE_WAIT -> STARTING.
 *
 * Requests mute if unknown or released, checks required faults, commands
 * stage power off when starting from OFF without an acknowledged power-off
 * (so the rail never comes on under a powered stage), and requests rail-on. After a verified rail-settle wait,
 * the executor calls amp_power_ready, then waits again before amp_settle.
 * Refused while fault-latched or inputs are unverified. GPIO errors latch
 * a fault and attempt shutdown; this does not establish physical safety.
 *
 * @param s      state.
 * @param ops    physical operations.
 * @param ctx    executor context passed to @p ops.
 * @param token  optional; receives the new generation on success.
 *
 * @return 0 on success (including "already starting/running"), negative on
 *         refusal or mute-write failure.
 */
int amp_start(struct amp_state *s, const struct amp_ops *ops, void *ctx,
	      unsigned int *token);

/**
 * @brief Complete POWER_SETTLING: fault recheck, then mute release.
 *
 * Rejected when @p token is not the current generation (a STOP, restart
 * or fault superseded it), when fault inputs are unverified, or when the
 * fault recheck read fails. Missing/failed reads and asserted faults latch
 * FAULT and return negative. RUNNING is set only after successful completion.
 *
 * @param s      state.
 * @param ops    physical operations.
 * @param ctx    executor context passed to @p ops.
 * @param token  generation issued by the matching amp_power_ready.
 *
 * @return 0 running unmuted,
 *         1 running with user mute held, negative on stale token or failure.
 */
int amp_settle(struct amp_state *s, const struct amp_ops *ops, void *ctx,
	       unsigned int token);

/**
 * @brief After the rail-settle wait: fault recheck, then stage power on.
 *
 * The executor must then wait the verified stage-settle interval before
 * amp_settle(). Host model only; no board timing is supplied here.
 *
 * @param s             state.
 * @param ops           physical operations.
 * @param ctx           executor context passed to @p ops.
 * @param token         generation issued by the matching amp_start.
 * @param settle_token  optional; receives the token for amp_settle.
 *
 * @return 0 on success, negative on stale token, refusal or failure.
 */
int amp_power_ready(struct amp_state *s, const struct amp_ops *ops, void *ctx,
		    unsigned int token, unsigned int *settle_token);

/**
 * @brief Begin a power-down: RUNNING/STARTING/POWER_SETTLING -> IDLE_WAIT.
 *
 * Asserts mute immediately (pop suppression); power and rail removal are
 * deferred to @ref amp_idle_expired so a restart can supersede shutdown.
 * These callbacks are not guaranteed atomic-safe; a kernel trigger must
 * defer to a suitable executor rather than call this model directly.
 *
 * @param s      state.
 * @param ops    physical operations.
 * @param ctx    executor context passed to @p ops.
 * @param token  optional; receives the new generation on success.
 *
 * @return 0 on success, negative on mute-write failure or wrong phase.
 */
int amp_stop(struct amp_state *s, const struct amp_ops *ops, void *ctx,
	     unsigned int *token);

/**
 * @brief Expire the idle deadline belonging to @p token.
 *
 * Only the deadline issued by the latest @ref amp_stop acts; older tokens
 * return 0 without side effects (a restart superseded them). On expiry,
 * power then rail are turned off and the phase becomes OFF.
 *
 * @param s      state.
 * @param ops    physical operations.
 * @param ctx    executor context passed to @p ops.
 * @param token  generation issued by the matching @ref amp_stop.
 *
 * @return 1 if the amplifier was powered off now, 0 if the token was
 *         stale or the phase was not IDLE_WAIT, negative on failure. On
 *         failure every step was still attempted and FAULT is latched,
 *         with no shutdown pending (nothing is retried).
 */
int amp_idle_expired(struct amp_state *s, const struct amp_ops *ops,
		     void *ctx, unsigned int token);

/**
 * @brief Enter the latched FAULT phase from any phase.
 *
 * Increments the generation (invalidating every pending decision) and
 * asserts mute. If the mute is acknowledged, power and rail stay as they are
 * and @c shutdown_pending is set: the executor waits the mute propagation
 * interval and then calls @ref amp_fault_shutdown with the current
 * generation. If the mute write fails, waiting gains nothing, so power and
 * rail are removed at once. Remains latched until an explicit
 * @ref amp_reset_fault; user mute changes never clear it. Internal fault
 * paths (failed reads or writes in other entry points) behave the same.
 *
 * @param s    state.
 * @param ops  physical operations.
 * @param ctx  executor context passed to @p ops.
 *
 * @return 0 when mute was acknowledged (shutdown pending), otherwise the
 *         mute error after attempting both power-off and rail-off.
 */
int amp_fault(struct amp_state *s, const struct amp_ops *ops, void *ctx);

/**
 * @brief Second step of fault entry: remove stage power, then the rail.
 *
 * Acts only in FAULT with @c shutdown_pending set and @p token equal to the
 * current generation; anything else is stale and returns 0 without side
 * effects. Both operations are attempted even if the first fails.
 *
 * @param s      state.
 * @param ops    physical operations.
 * @param ctx    executor context passed to @p ops.
 * @param token  generation at the time the fault was entered.
 *
 * @return 0 on success or stale token, first negative error otherwise.
 */
int amp_fault_shutdown(struct amp_state *s, const struct amp_ops *ops,
		       void *ctx, unsigned int token);

/**
 * @brief Record the user's mute request (ALSA switch state).
 *
 * In RUNNING (and not fault-latched) the hardware mute follows
 * <tt>user_mute || any other mute reason</tt>; in every other phase only
 * the flag is recorded. This never clears a latched fault.
 *
 * @param s      state.
 * @param ops    physical operations.
 * @param ctx    executor context passed to @p ops.
 * @param mute   true to request user mute, false to request unmute.
 *
 * @return 0 on success, negative if the mute write failed.
 */
int amp_set_user_mute(struct amp_state *s, const struct amp_ops *ops,
		      void *ctx, bool mute);

/**
 * @brief Explicit fault recovery: FAULT -> OFF.
 *
 * Called automatically only by amp_thermal_recover(); stock's user-unmute status clear and reset
 * pulse are deliberately not copied. The executor must have verified all
 * fault inputs inactive before calling. Also requires no pending shutdown
 * and successful mute,
 * power-off and rail-off acknowledgements; failures cannot be cleared by
 * passing true alone. These acknowledgements are not physical verification.
 *
 * @param s                             state.
 * @param inputs_verified_and_inactive  must be true; the core cannot
 *        verify it itself.
 *
 * @return 0 on success, negative if still faulted or inputs unverified.
 */
int amp_reset_fault(struct amp_state *s, bool inputs_verified_and_inactive);

/**
 * @brief The rail has been on for the arming interval: check uv36 too.
 *
 * Has effect only while the rail is on (STARTING to IDLE_WAIT). Turning the
 * rail off, or a fresh start from OFF, disarms it again.
 *
 * @param s  state.
 */
void amp_arm_rail_checks(struct amp_state *s);

/**
 * @brief Periodic fault check while the rail is on (stock polls at 100 ms).
 *
 * Reads @ref AMP_IN_ALWAYS, @ref AMP_IN_RAIL once armed, and the temperatures. A failed read
 * or an asserted input enters FAULT, as in every other entry point.
 *
 * @param s    state.
 * @param ops  physical operations.
 * @param ctx  executor context passed to @p ops.
 *
 * @return 0 when inactive or the rail is off, negative after entering FAULT.
 */
int amp_poll(struct amp_state *s, const struct amp_ops *ops, void *ctx);

/**
 * @brief Clear an over-temperature trip once every sensor is cool: FAULT -> OFF.
 *
 * Acts only on a fault that was nothing but an over-temperature trip, after
 * its power-down. Each call also reads @ref AMP_IN_ALWAYS: if that asserts,
 * a read fails, or the power-down was not acknowledged, the fault becomes an
 * ordinary latched one. Never pulses psreset.
 *
 * @param s    state.
 * @param ops  physical operations.
 * @param ctx  executor context passed to @p ops.
 *
 * @return 1 when cleared to OFF now, 0 when there is nothing to do yet,
 *         negative when the fault became a latched one.
 */
int amp_thermal_recover(struct amp_state *s, const struct amp_ops *ops,
			void *ctx);

/**
 * @brief A user's request to clear a fault, such as pressing play.
 *
 * Clears only when the power-down has completed, no sensor is above the trip
 * limit and @ref AMP_IN_ALWAYS reads inactive. If it reads asserted and amp_ops::ps_reset exists, one
 * pulse is sent and the input re-read: the stock firmware's reaction to a
 * user's request, without its repeated automatic pulses. uv36 can't be
 * checked with the rail off; it is checked again once re-armed.
 *
 * @param s    state.
 * @param ops  physical operations.
 * @param ctx  executor context passed to @p ops.
 *
 * @return 0 when not faulted or cleared to OFF, negative otherwise.
 */
int amp_user_clear(struct amp_state *s, const struct amp_ops *ops, void *ctx);

/**
 * @brief Lose confidence in the fault inputs: latch a fault.
 *
 * Used when inputs become unreadable or their verification is stale. After
 * this, @ref amp_start is refused until @ref amp_reset_fault succeeds with
 * re-verified inputs.
 *
 * @param s    state.
 * @param ops  physical operations.
 * @param ctx  executor context passed to @p ops.
 */
void amp_inputs_lost(struct amp_state *s, const struct amp_ops *ops,
		     void *ctx);

#endif /* AMP_STATE_H */
