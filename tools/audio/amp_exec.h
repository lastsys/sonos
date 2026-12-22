/* SPDX-License-Identifier: GPL-2.0-only */
/**
 * @file amp_exec.h
 * @brief Serialized executor for the amplifier decision core (amp_state.h).
 *
 * Owns the lock, the waits and the single deferred step, so callers never
 * touch @ref amp_state directly. Platform-neutral: locking, the clock, one
 * re-armable timer and a sleep come from @ref amp_exec_platform. Host tests
 * use a virtual clock (test_amp_exec.c); the kernel shim
 * (kernel-overlay/sound/soc/fsl/wembley-amp-shim.c) maps them to a mutex,
 * jiffies, a delayed_work and msleep. tools/audio is the only copy of this
 * code: tools/kernel/build-kernel.sh copies it into the kernel tree.
 *
 * In normal kernel builds it drives the real amplifier pins, following the
 * stream. The kernel's intervals are in wembley-amp-shim.c, from the stock
 * driver's (docs/hardware.md).
 *
 * Every entry point takes the lock and may sleep (in remove/suspend), so
 * none may be called from atomic context. An ALSA trigger or a fault IRQ
 * must defer to process context and call in from there.
 */
#ifndef AMP_EXEC_H
#define AMP_EXEC_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif
#include "amp_state.h"

/** Intervals in ms. */
struct amp_exec_timings {
	/** After rail-on, before stage power. */
	unsigned int rail_settle_ms;
	/** After stage power, before releasing mute. */
	unsigned int stage_settle_ms;
	/** After asserting mute, before removing power in a fault or teardown. */
	unsigned int mute_delay_ms;
	/** After stop, before powering down; a play in between cancels it. */
	unsigned int idle_ms;
	/** After rail-on, before uv36 is checked (stock 500 ms). */
	unsigned int rail_arm_ms;
};

/** Platform services. All required. */
struct amp_exec_platform {
	/** Take the state lock (a mutex: entry points may sleep). */
	void (*lock)(void *p);
	/** Release the state lock. */
	void (*unlock)(void *p);
	/** Monotonic milliseconds; wraparound is handled. */
	unsigned long (*now_ms)(void *p);
	/**
	 * (Re)arm the one timer to call amp_exec_timer() after @p ms. Re-arming
	 * replaces the previous expiry. The timer may fire late, or spuriously:
	 * amp_exec_timer() checks its own deadline under the lock.
	 */
	void (*arm)(void *p, unsigned int ms);
	/** Sleep with the lock held (remove and suspend only). */
	void (*sleep_ms)(void *p, unsigned int ms);
};

/** The deferred step the timer will run. */
enum amp_exec_step {
	AMP_STEP_NONE = 0,
	AMP_STEP_POWER_READY,	/**< rail settled: amp_power_ready() */
	AMP_STEP_SETTLE,	/**< stage settled: amp_settle() */
	AMP_STEP_IDLE_OFF,	/**< idle deadline: amp_idle_expired() */
	AMP_STEP_FAULT_OFF,	/**< mute propagated: amp_fault_shutdown() */
};

/** Executor state. Fields are private to amp_exec.c. */
struct amp_exec {
	struct amp_state s;			/**< decision core */
	const struct amp_ops *ops;		/**< physical operations */
	void *ctx;				/**< context for @c ops */
	const struct amp_exec_platform *plat;	/**< platform services */
	void *pctx;				/**< context for @c plat */
	struct amp_exec_timings t;		/**< intervals in use */
	enum amp_exec_step step;		/**< pending deferred step */
	unsigned int token;	/**< core generation the step belongs to */
	unsigned long due;	/**< now_ms() at which the step may run */
	bool dead;		/**< removed: every entry point refuses */
	unsigned long rail_on_at;	/**< now_ms() when the rail last came on */
	bool wanted;		/**< playback wants sound: restart after a thermal trip */
};

/**
 * @brief Initialise; no physical operation occurs.
 *
 * @param e     executor to initialise.
 * @param ops   physical operations, called only under the lock.
 * @param ctx   context passed to @p ops.
 * @param plat  platform services.
 * @param pctx  context passed to @p plat.
 * @param t     intervals, copied; every one must be nonzero.
 *
 * @return 0, or negative if a platform service is missing or a timing is 0.
 */
int amp_exec_init(struct amp_exec *e, const struct amp_ops *ops, void *ctx,
		  const struct amp_exec_platform *plat, void *pctx,
		  const struct amp_exec_timings *t);

/**
 * @brief Record that the board's fault inputs were verified.
 *
 * Start is refused until then. The executor cannot verify this itself.
 *
 * @param e  executor.
 */
void amp_exec_inputs_verified(struct amp_exec *e);

/**
 * @brief Playback wants sound: start, or cancel a pending idle power-down.
 *
 * Mute and rail now, stage power after rail_settle_ms, mute release after
 * a further stage_settle_ms, each step token-checked. While faulted, play
 * is the user's request to clear: see amp_user_clear().
 *
 * @param e  executor.
 *
 * @return 0 when starting or already started, negative when refused (fault
 *         still active, power-down pending, inputs unverified, removed) or
 *         a write failed.
 */
int amp_exec_play(struct amp_exec *e);

/**
 * @brief Playback started or stopped by the audio stream, not by a user.
 *
 * Starting is amp_exec_play() without its fault clear: while a fault is
 * latched it is refused and the amp stays off until a user resets it, so a
 * player retrying its stream can never pulse psreset. After an
 * over-temperature trip amp_exec_poll() starts it once cool, if the stream is
 * still active then. Stopping is amp_exec_stop().
 *
 * @param e       executor.
 * @param active  true when a stream is prepared, false when it is freed.
 *
 * @return as amp_exec_play() or amp_exec_stop().
 */
int amp_exec_stream(struct amp_exec *e, bool active);

/**
 * @brief Playback stopped: mute now, power down after idle_ms unless replayed.
 *
 * @param e  executor.
 *
 * @return 0 (also when there was nothing to stop), negative if the mute
 *         write failed (FAULT latched) or the executor was removed.
 */
int amp_exec_stop(struct amp_exec *e);

/**
 * @brief Change the idle interval; a pending idle deadline restarts from now.
 *
 * @param e   executor.
 * @param ms  new interval; 0 is ignored.
 */
void amp_exec_set_idle_ms(struct amp_exec *e, unsigned int ms);

/**
 * @brief User mute switch. Unmute rechecks the fault inputs while running.
 *
 * @param e     executor.
 * @param mute  requested user mute.
 *
 * @return 0, or negative if a write or the fault recheck failed.
 */
int amp_exec_set_user_mute(struct amp_exec *e, bool mute);

/**
 * @brief A fault was detected (IRQ deferred to process context, or a poll).
 *
 * Mutes at once; power and rail follow after mute_delay_ms, or at once if
 * the mute write failed.
 *
 * @param e  executor.
 *
 * @return 0 when mute was acknowledged, otherwise negative.
 */
int amp_exec_fault(struct amp_exec *e);

/**
 * @brief Explicit fault recovery. Only a thermal trip also clears by itself.
 *
 * @param e                executor.
 * @param inputs_inactive  the caller re-verified every fault input inactive.
 *
 * @return 0 when back to OFF, negative while the power-down is pending or
 *         unacknowledged, or without @p inputs_inactive.
 */
int amp_exec_reset_fault(struct amp_exec *e, bool inputs_inactive);

/**
 * @brief Periodic fault poll, called by the platform (stock: every 100 ms).
 *
 * Arms the uv36 check once the rail has been on for rail_arm_ms, then
 * checks the inputs. After an over-temperature trip it waits for every
 * sensor to cool (amp_thermal_recover()) and restarts if playback still
 * wants sound. Cheap and harmless while the rail is off.
 *
 * @param e  executor.
 *
 * @return 0, or negative when a fault was entered or after removal.
 */
int amp_exec_poll(struct amp_exec *e);

/**
 * @brief Whether the platform should keep calling amp_exec_poll().
 *
 * @param e  executor.
 *
 * @return true while the rail is on, and while cooling after a thermal trip.
 */
bool amp_exec_wants_poll(struct amp_exec *e);

/**
 * @brief Timer callback: runs the pending step if its deadline has passed.
 *
 * @param e  executor.
 */
void amp_exec_timer(struct amp_exec *e);

/**
 * @brief Power down synchronously: mute, wait mute_delay_ms, power, rail.
 *
 * For suspend (@p final false) a later play starts normally. For remove
 * (@p final true) every later call is refused; the caller must then cancel
 * the timer synchronously, outside the lock (cancel_delayed_work_sync).
 * A fault stays latched.
 *
 * @param e      executor.
 * @param final  true for remove, false for suspend.
 *
 * @return 0, or the first error (FAULT is then latched).
 */
int amp_exec_shutdown(struct amp_exec *e, bool final);

/**
 * @brief Current phase, read under the lock.
 *
 * @param e  executor.
 *
 * @return the core's phase.
 */
enum amp_phase amp_exec_phase(struct amp_exec *e);

#endif /* AMP_EXEC_H */
