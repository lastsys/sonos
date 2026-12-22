// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sonos ZP120 (Wembley) amplifier executor, kernel side.
 *
 * Runs the decision core and executor from tools/audio (amp_state.c,
 * amp_exec.c, copied in by tools/kernel/build-kernel.sh) on kernel
 * primitives: a mutex, one delayed_work for the step timer, one for the
 * 100 ms fault poll (the stock rate), msleep and jiffies.
 *
 * Two backends, chosen at build time:
 *
 * - Dry run (CONFIG_SND_SOC_WEMBLEY_AMP alone): the amp operations act on
 *   simulated pins and fault inputs. No GPIO is requested.
 * - Live (CONFIG_SND_SOC_WEMBLEY_AMP_LIVE): the real pins, as the stock
 *   firmware uses them on model 16 submodel 3
 *   (docs/hardware.md). It takes the pins over only if every
 *   output is at stock's idle level, without changing any level.
 *
 * The audio stream drives it through wembley_amp_stream(): the DAI calls it
 * as a stream is prepared and freed. RAM-only bench kernels
 * (CONFIG_SND_SOC_WEMBLEY_PCM_TEST) refuse to start the amplifier, for users
 * and streams alike, until "arm live" is written (
 * docs/hardware.md).
 *
 * Both check on the device what the host tests check: rail before stage
 * power, mute before either, power off only after the mute delay, every
 * operation under the lock.
 *
 * Control: /sys/devices/platform/wembley-amp-{dryrun,live}/cmd and state.
 * Commands: play, stop, fault, mute 0|1, idle <ms>, settle <rail_ms>
 *   <stage_ms> (while OFF or FAULT), shutdown, remove, reset, clearlog;
 *   dry run: set <fault|uv|readerr|muteerr|powererr|railerr|psreset_clears|
 *   temp> <int> (temp: enum amp_temp); bench kernels: arm live, and
 *   temps <trip_mC> <cool_mC> to try the over-temperature trip at a safe
 *   temperature.
 * "fault" reads 1 while the amplifier can't play (a latched fault, an
 * over-temperature trip that is still cooling, or inputs never verified), and
 * wakes poll(POLLPRI) when it changes: the front panel's red LED.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#ifdef CONFIG_SND_SOC_WEMBLEY_AMP_LIVE
#include <linux/gpio/consumer.h>
#include <linux/gpio/machine.h>
#define WAMP_NAME	"wembley-amp-live"
#define WAMP_LIVE	1
#else
#define WAMP_NAME	"wembley-amp-dryrun"
#define WAMP_LIVE	0
#endif

#include "amp_exec.h"
#include "wembley-amp.h"
#include "wembley-temp.h"

/* Bench kernels keep the amplifier off until armed through sysfs. */
#define WAMP_GATE	IS_ENABLED(CONFIG_SND_SOC_WEMBLEY_PCM_TEST)

#define WAMP_POLL_MS	100	/* stock audioctl_timer period */
#define WAMP_LOG_N	48

/*
 * Intervals. Stock has no waits before unmute; 500 ms matches its uv36
 * arming (docs/hardware.md). Stage settle: at power-up both
 * speaker terminals swing together to about 5.8 V and decay with a time
 * constant of about 0.5 s, so mute is held for
 * 2.5 s (five time constants) after stage power. The mute
 * delay has no stock figure. 120 s idle is stock's, so the wait is paid
 * once per listening session. "idle" and "settle" change them.
 */
static const struct amp_exec_timings wamp_timings = {
	.rail_settle_ms	 = 500,
	.stage_settle_ms = 2500,
	.mute_delay_ms	 = 30,
	.idle_ms	 = 120000,
	.rail_arm_ms	 = 500,
};

/* Pins: outputs first, then inputs. */
enum { G_RAIL, G_POWER, G_MUTE, G_PSRESET, G_PSFAULT, G_UV36, G_AMPFAULT,
       G_THERMAL, G_N, G_OUTPUTS = G_PSFAULT };

static const char *const wamp_gname[G_N] = {
	"rail", "power", "mute", "psreset", "psfault", "uv36", "ampfault",
	"thermal",
};

static const char *const wamp_gpin[G_N] = {
	"PC20", "PC26", "PC25", "PC21", "PC11", "PA25", "PC9", "PC10",
};

struct wamp_event {
	unsigned int	ms;	/* since the instance was created */
	const char	*what;
};

struct wamp {
	struct device		*dev;
	struct amp_exec		e;
	struct mutex		lock;
	struct delayed_work	timer_work;
	struct delayed_work	poll_work;
	unsigned int		t0;

	/* Pin model: the last acknowledged level of each output. */
	bool	muted, power, rail;
	bool	power_failed;	/* last power write failed: rail-off may follow */
	unsigned int	muted_since;

	/* Dry run: simulated inputs and injected errors. */
	bool	in_fault, in_uv, psreset_clears;
	int	mute_err, power_err, rail_err, read_err;
	int	in_temp;

	/* Temperature limits, and trips so far. */
	int		trip_mc, cool_mc;
	unsigned int	trips;
	bool		last_fault;	/* as last notified through sysfs */

	/* Live: the real pins, and the arming gate. */
	struct gpio_desc	*g[G_N];
	bool			armed;
	int			last_ampfault, last_thermal;

	/* Checks and counters. */
	unsigned int	violations;	/* ordering or lock rule broken */
	unsigned int	min_mute_gap;	/* ms, mute to stage power-off */
	unsigned int	pulses, polls, timer_runs;
	int		last_ret;

	struct wamp_event	log[WAMP_LOG_N];
	unsigned int		log_n;
};

static unsigned int wamp_now(void)
{
	return jiffies_to_msecs(jiffies);
}

/* Called with the lock held. */
static void wamp_log(struct wamp *w, const char *what)
{
	struct wamp_event *ev = &w->log[w->log_n % WAMP_LOG_N];

	ev->ms = wamp_now() - w->t0;
	ev->what = what;
	w->log_n++;
}

static void wamp_check(struct wamp *w, bool ok, const char *rule)
{
	if (!ok) {
		w->violations++;
		dev_warn(w->dev, "rule broken: %s\n", rule);
	}
}

/* ---- backend: one output write, one input read ---- */

#if WAMP_LIVE
/* gpiolib chip labels are the controllers' full DT paths (cpm_common.c). */
#define WAMP_PORTA	"/soc@f0000000/cpm@119c0/gpio-controller@10d00"
#define WAMP_PORTC	"/soc@f0000000/cpm@119c0/gpio-controller@10d40"

static struct gpiod_lookup_table wamp_lookup = {
	.dev_id = WAMP_NAME,
	.table = {
		GPIO_LOOKUP(WAMP_PORTC, 20, "rail", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP(WAMP_PORTC, 26, "power", GPIO_ACTIVE_LOW),
		GPIO_LOOKUP(WAMP_PORTC, 25, "mute", GPIO_ACTIVE_LOW),
		GPIO_LOOKUP(WAMP_PORTC, 21, "psreset", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP(WAMP_PORTC, 11, "psfault", GPIO_ACTIVE_LOW),
		GPIO_LOOKUP(WAMP_PORTA, 25, "uv36", GPIO_ACTIVE_LOW),
		GPIO_LOOKUP(WAMP_PORTC, 9, "ampfault", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP(WAMP_PORTC, 10, "thermal", GPIO_ACTIVE_HIGH),
		{ }
	},
};

/* Stock's idle physical levels: rail low, stage off (high), muted (low),
 * psreset low. */
static const int wamp_idle_raw[G_OUTPUTS] = { 0, 1, 0, 0 };

static int wamp_hw_write(struct wamp *w, int i, int v)
{
	int ret = gpiod_set_value_cansleep(w->g[i], v);

	/* Read the data latch back; not proof of the analog state. */
	if (!ret && gpiod_get_value_cansleep(w->g[i]) != v)
		ret = -EIO;
	return ret;
}

/*
 * As stock's status check does, any converged sensor above 80 C is a fault.
 * An unreadable sensor fails closed; one still converging after boot doesn't
 * trip, but doesn't count as cool either.
 */
static int wamp_hw_temp(struct wamp *w, enum amp_temp *temp)
{
	enum amp_temp t = AMP_TEMP_COOL;
	unsigned int s;
	bool valid;
	int mc, ret;

	for (s = 0; s < WEMBLEY_NTEMP; s++) {
		ret = wembley_temp_get(s, &mc, &valid);
		if (ret)
			return ret;
		if (valid && mc > w->trip_mc)
			t = AMP_TEMP_HOT;
		else if (t == AMP_TEMP_COOL && (!valid || mc >= w->cool_mc))
			t = AMP_TEMP_WARM;
	}
	*temp = t;
	return 0;
}

static int wamp_hw_read(struct wamp *w, unsigned int which, bool *asserted)
{
	int v = gpiod_get_value_cansleep(w->g[which == AMP_IN_RAIL ?
						G_UV36 : G_PSFAULT]);
	int af = gpiod_get_value_cansleep(w->g[G_AMPFAULT]);
	int th = gpiod_get_value_cansleep(w->g[G_THERMAL]);

	/* Stock's driver only records these two, though its player mutes on
	 * ampfault. This one only logs their changes. */
	if (af != w->last_ampfault)
		wamp_log(w, af ? "ampfault high" : "ampfault low");
	if (th != w->last_thermal)
		wamp_log(w, th ? "thermal high" : "thermal low");
	w->last_ampfault = af;
	w->last_thermal = th;
	if (v < 0)
		return v;
	*asserted = v;
	return 0;
}
#else
static int wamp_hw_write(struct wamp *w, int i, int v)
{
	switch (i) {
	case G_RAIL:	return w->rail_err;
	case G_POWER:	return w->power_err;
	case G_MUTE:	return w->mute_err;
	default:	return 0;
	}
}

static int wamp_hw_read(struct wamp *w, unsigned int which, bool *asserted)
{
	if (w->read_err)
		return w->read_err;
	*asserted = which == AMP_IN_RAIL ? w->in_uv : w->in_fault;
	return 0;
}

static int wamp_hw_temp(struct wamp *w, enum amp_temp *temp)
{
	*temp = clamp(w->in_temp, (int)AMP_TEMP_COOL, (int)AMP_TEMP_HOT);
	return 0;
}
#endif

/* ---- amp ops (the core calls these under the lock) ---- */

static int wamp_rail(void *ctx, bool on)
{
	struct wamp *w = ctx;
	int ret;

	wamp_check(w, mutex_is_locked(&w->lock), "rail write outside the lock");
	if (on)
		wamp_check(w, w->muted && (!w->power || w->rail),
			   "rail on unmuted or under a powered stage");
	else
		wamp_check(w, !w->power || w->power_failed,
			   "rail off before stage power off");
	ret = wamp_hw_write(w, G_RAIL, on);
	if (ret) {
		wamp_log(w, "rail write failed");
		return ret;
	}
	w->rail = on;
	wamp_log(w, on ? "rail on" : "rail off");
	return 0;
}

static int wamp_power(void *ctx, bool on)
{
	struct wamp *w = ctx;
	unsigned int gap;
	int ret;

	wamp_check(w, mutex_is_locked(&w->lock), "power write outside the lock");
	if (on)
		wamp_check(w, w->muted && w->rail,
			   "stage power on unmuted or without rail");
	ret = wamp_hw_write(w, G_POWER, on);
	w->power_failed = ret != 0;
	if (ret) {
		wamp_log(w, "power write failed");
		return ret;
	}
	if (!on && w->power && w->muted) {
		gap = wamp_now() - w->muted_since;
		if (gap < w->min_mute_gap)
			w->min_mute_gap = gap;
	}
	w->power = on;
	wamp_log(w, on ? "power on" : "power off");
	return 0;
}

static int wamp_mute(void *ctx, bool assert)
{
	struct wamp *w = ctx;
	int ret;

	wamp_check(w, mutex_is_locked(&w->lock), "mute write outside the lock");
	ret = wamp_hw_write(w, G_MUTE, assert);
	if (ret) {
		wamp_log(w, "mute write failed");
		return ret;
	}
	if (assert && !w->muted)
		w->muted_since = wamp_now();
	w->muted = assert;
	wamp_log(w, assert ? "mute" : "unmute");
	return 0;
}

static int wamp_fault_read(void *ctx, unsigned int which, bool *asserted)
{
	struct wamp *w = ctx;

	wamp_check(w, mutex_is_locked(&w->lock), "input read outside the lock");
	return wamp_hw_read(w, which, asserted);
}

static int wamp_temp_read(void *ctx, enum amp_temp *temp)
{
	struct wamp *w = ctx;
	int ret;

	wamp_check(w, mutex_is_locked(&w->lock), "temperature read outside the lock");
	ret = wamp_hw_temp(w, temp);
	if (ret)
		return ret;
	/* Read every 100 ms, also while cooling, where the reading can hover
	 * at the limit: log only the trip itself and the recovery. */
	if (*temp == AMP_TEMP_HOT && w->e.s.phase != AMP_FAULT) {
		w->trips++;
		wamp_log(w, "over temperature");
		dev_warn(w->dev, "over temperature: amplifier off until it cools\n");
	} else if (*temp == AMP_TEMP_COOL && w->e.s.fault_thermal) {
		wamp_log(w, "cool again");
		dev_info(w->dev, "cool again\n");
	}
	return 0;
}

static int wamp_ps_reset(void *ctx)
{
	struct wamp *w = ctx;
	int ret;

	wamp_check(w, mutex_is_locked(&w->lock), "psreset outside the lock");
	w->pulses++;
	ret = wamp_hw_write(w, G_PSRESET, 1);
	udelay(500);	/* stock pulse width */
	if (!ret)
		ret = wamp_hw_write(w, G_PSRESET, 0);
	else
		(void)wamp_hw_write(w, G_PSRESET, 0);
#if !WAMP_LIVE
	if (w->psreset_clears)
		w->in_fault = false;
#endif
	wamp_log(w, ret ? "psreset failed" : "psreset");
	return ret;
}

static const struct amp_ops wamp_ops = {
	.rail		= wamp_rail,
	.power		= wamp_power,
	.mute		= wamp_mute,
	.fault_read	= wamp_fault_read,
	.ps_reset	= wamp_ps_reset,
	.temp_read	= wamp_temp_read,
};

/* ---- platform services for the executor ---- */

static void wamp_lock(void *p)
{
	mutex_lock(&((struct wamp *)p)->lock);
}

static void wamp_unlock(void *p)
{
	mutex_unlock(&((struct wamp *)p)->lock);
}

static unsigned long wamp_now_ms(void *p)
{
	return wamp_now();
}

static void wamp_arm(void *p, unsigned int ms)
{
	struct wamp *w = p;

	mod_delayed_work(system_wq, &w->timer_work, msecs_to_jiffies(ms));
}

static void wamp_sleep_ms(void *p, unsigned int ms)
{
	msleep(ms);
}

static const struct amp_exec_platform wamp_plat = {
	.lock		= wamp_lock,
	.unlock		= wamp_unlock,
	.now_ms		= wamp_now_ms,
	.arm		= wamp_arm,
	.sleep_ms	= wamp_sleep_ms,
};

/* Called with the lock held. */
static bool wamp_in_fault(struct wamp *w)
{
	return w->e.s.phase == AMP_FAULT || !w->e.s.inputs_verified;
}

/*
 * After anything that may have changed the state, outside the lock: tell
 * "fault" readers, and keep polling. The poll runs only while the rail is on
 * or an over-temperature trip is cooling, so an idle unit has no wakeups.
 */
static void wamp_kick_poll(struct wamp *w)
{
	bool changed;

	mutex_lock(&w->lock);
	changed = wamp_in_fault(w) != w->last_fault;
	w->last_fault ^= changed;
	mutex_unlock(&w->lock);
	if (changed)
		sysfs_notify(&w->dev->kobj, NULL, "fault");
	if (amp_exec_wants_poll(&w->e))
		queue_delayed_work(system_wq, &w->poll_work,
				   msecs_to_jiffies(WAMP_POLL_MS));
}

static void wamp_timer_fn(struct work_struct *work)
{
	struct wamp *w = container_of(to_delayed_work(work), struct wamp,
				      timer_work);

	w->timer_runs++;
	amp_exec_timer(&w->e);
	wamp_kick_poll(w);	/* the first step after play needs the poll */
}

static void wamp_poll_fn(struct work_struct *work)
{
	struct wamp *w = container_of(to_delayed_work(work), struct wamp,
				      poll_work);

	w->polls++;
	amp_exec_poll(&w->e);
	wamp_kick_poll(w);
}

/* ---- sysfs control ---- */

static const char *const wamp_phase_name[] = {
	[AMP_OFF]		= "OFF",
	[AMP_STARTING]		= "STARTING",
	[AMP_POWER_SETTLING]	= "POWER_SETTLING",
	[AMP_RUNNING]		= "RUNNING",
	[AMP_IDLE_WAIT]		= "IDLE_WAIT",
	[AMP_FAULT]		= "FAULT",
};

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct wamp *w = dev_get_drvdata(dev);
	struct amp_state *s = &w->e.s;
	unsigned int i, first;
	int n;

	mutex_lock(&w->lock);
	n = sysfs_emit(buf,
		"phase %s gen %u step %d dead %d live %d armed %d\n"
		"model muted %d power %d rail %d\n"
		"inputs fault %d uv %d armed %d verified %d\n"
		"latched %d shutdown_pending %d user_mute %d thermal %d wanted %d trips %u\n"
		"violations %u min_mute_gap_ms %u pulses %u polls %u timer_runs %u last_ret %d\n"
		"timings rail %u stage %u mute %u idle %u arm %u\n",
		wamp_phase_name[s->phase], s->generation, w->e.step, w->e.dead,
		WAMP_LIVE, w->armed,
		w->muted, w->power, w->rail,
		w->in_fault, w->in_uv, s->rail_armed, s->inputs_verified,
		s->fault_latched, s->shutdown_pending, s->user_mute,
		s->fault_thermal, w->e.wanted, w->trips,
		w->violations, w->min_mute_gap, w->pulses, w->polls,
		w->timer_runs, w->last_ret,
		w->e.t.rail_settle_ms, w->e.t.stage_settle_ms,
		w->e.t.mute_delay_ms, w->e.t.idle_ms, w->e.t.rail_arm_ms);
#if WAMP_LIVE
	n += sysfs_emit_at(buf, n, "raw");
	for (i = 0; i < G_N; i++)
		n += sysfs_emit_at(buf, n, " %s %d", wamp_gpin[i],
				   gpiod_get_raw_value_cansleep(w->g[i]));
	n += sysfs_emit_at(buf, n, "\n");
#else
	n += sysfs_emit_at(buf, n, "raw none (dry run)\n");
#endif
	n += sysfs_emit_at(buf, n, "temps");
	for (i = 0; i < WEMBLEY_NTEMP; i++) {
		bool valid;
		int mc, ret = wembley_temp_get(i, &mc, &valid);

		if (ret)
			n += sysfs_emit_at(buf, n, " %s err %d",
					   wembley_temp_name(i), ret);
		else
			n += sysfs_emit_at(buf, n, " %s %d.%d%s",
					   wembley_temp_name(i), mc / 1000,
					   abs(mc % 1000) / 100,
					   valid ? "" : "?");
	}
	n += sysfs_emit_at(buf, n, " trip %d cool %d\n", w->trip_mc / 1000,
			   w->cool_mc / 1000);
	first = w->log_n > WAMP_LOG_N ? w->log_n - WAMP_LOG_N : 0;
	for (i = first; i < w->log_n; i++)
		n += sysfs_emit_at(buf, n, "%8u %s\n", w->log[i % WAMP_LOG_N].ms,
				   w->log[i % WAMP_LOG_N].what);
	mutex_unlock(&w->lock);
	return n;
}

static ssize_t fault_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct wamp *w = dev_get_drvdata(dev);
	bool fault;

	mutex_lock(&w->lock);
	fault = wamp_in_fault(w);
	mutex_unlock(&w->lock);
	return sysfs_emit(buf, "%d\n", fault);
}

#if !WAMP_LIVE
static int wamp_set(struct wamp *w, const char *name, int v)
{
	int ret = 0;

	mutex_lock(&w->lock);
	if (!strcmp(name, "fault"))
		w->in_fault = v;
	else if (!strcmp(name, "uv"))
		w->in_uv = v;
	else if (!strcmp(name, "readerr"))
		w->read_err = v;
	else if (!strcmp(name, "muteerr"))
		w->mute_err = v;
	else if (!strcmp(name, "powererr"))
		w->power_err = v;
	else if (!strcmp(name, "railerr"))
		w->rail_err = v;
	else if (!strcmp(name, "psreset_clears"))
		w->psreset_clears = v;
	else if (!strcmp(name, "temp"))
		w->in_temp = v;
	else
		ret = -EINVAL;
	mutex_unlock(&w->lock);
	return ret;
}
#endif

static int wamp_settle(struct wamp *w, int rail_ms, int stage_ms)
{
	int ret = -EBUSY;

	if (rail_ms <= 0 || stage_ms <= 0)
		return -EINVAL;
	mutex_lock(&w->lock);
	if (w->e.s.phase == AMP_OFF || w->e.s.phase == AMP_FAULT) {
		w->e.t.rail_settle_ms = rail_ms;
		w->e.t.stage_settle_ms = stage_ms;
		ret = 0;
	}
	mutex_unlock(&w->lock);
	return ret;
}

/* Bench: anything that can power the stage or unmute needs "arm live". */
static bool wamp_gated(struct wamp *w)
{
	return WAMP_GATE && !READ_ONCE(w->armed);
}

/* The one instance, for the DAI's stream hook; set once sysfs is up. */
static struct wamp *wamp_instance;

void wembley_amp_stream(bool active)
{
	struct wamp *w = READ_ONCE(wamp_instance);
	int ret;

	if (!w)
		return;
	if (active && wamp_gated(w))
		return;		/* bench kernel, not armed: play silently */
	ret = amp_exec_stream(&w->e, active);
	if (ret < 0)
		dev_warn_ratelimited(w->dev, "stream %s: amplifier %s (%d)\n",
				     active ? "start" : "stop",
				     active ? "not started" : "stop failed",
				     ret);
	mutex_lock(&w->lock);
	w->last_ret = ret;
	mutex_unlock(&w->lock);
	wamp_kick_poll(w);
}

static ssize_t cmd_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct wamp *w = dev_get_drvdata(dev);
	char name[16];
	int v, v2, ret;

	if (sysfs_streq(buf, "play"))
		ret = wamp_gated(w) ? -EPERM : amp_exec_play(&w->e);
	else if (sysfs_streq(buf, "stop"))
		ret = amp_exec_stop(&w->e);
	else if (sysfs_streq(buf, "fault"))
		ret = amp_exec_fault(&w->e);
	else if (sysfs_streq(buf, "shutdown"))
		ret = amp_exec_shutdown(&w->e, false);
	else if (sysfs_streq(buf, "remove")) {
		ret = amp_exec_shutdown(&w->e, true);
		/* As a driver's remove would: after the lock is dropped. */
		cancel_delayed_work_sync(&w->timer_work);
		cancel_delayed_work_sync(&w->poll_work);
	} else if (sysfs_streq(buf, "reset"))
		ret = wamp_gated(w) ? -EPERM :
		      amp_exec_reset_fault(&w->e, true);
	else if (sysfs_streq(buf, "clearlog")) {
		mutex_lock(&w->lock);
		w->log_n = 0;
		w->violations = 0;
		w->min_mute_gap = UINT_MAX;
		w->pulses = w->polls = w->timer_runs = 0;
		w->t0 = wamp_now();
		mutex_unlock(&w->lock);
		ret = 0;
	} else if (WAMP_GATE && sysfs_streq(buf, "arm live")) {
		WRITE_ONCE(w->armed, true);
		dev_warn(dev, "armed: play and unmute will drive the amplifier\n");
		ret = 0;
	} else if (WAMP_GATE && sscanf(buf, "temps %d %d", &v, &v2) == 2) {
		/* Never above the real limits. */
		ret = -EINVAL;
		if (v2 < v && v <= WEMBLEY_TEMP_FAULT_MC &&
		    v2 <= WEMBLEY_TEMP_COOL_MC) {
			mutex_lock(&w->lock);
			w->trip_mc = v;
			w->cool_mc = v2;
			mutex_unlock(&w->lock);
			ret = 0;
		}
	} else if (sscanf(buf, "mute %d", &v) == 1)
		ret = (!v && wamp_gated(w)) ? -EPERM :
		      amp_exec_set_user_mute(&w->e, v);
	else if (sscanf(buf, "idle %d", &v) == 1 && v > 0) {
		amp_exec_set_idle_ms(&w->e, v);
		ret = 0;
	} else if (sscanf(buf, "settle %d %d", &v, &v2) == 2)
		ret = wamp_settle(w, v, v2);
#if !WAMP_LIVE
	else if (sscanf(buf, "set %15s %d", name, &v) == 2)
		ret = wamp_set(w, name, v);
#endif
	else
		return -EINVAL;
	(void)name;

	mutex_lock(&w->lock);
	w->last_ret = ret;
	mutex_unlock(&w->lock);
	wamp_kick_poll(w);
	return count;
}

static DEVICE_ATTR_RO(state);
static DEVICE_ATTR_RO(fault);
static DEVICE_ATTR_WO(cmd);

static struct attribute *wamp_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_fault.attr,
	&dev_attr_cmd.attr,
	NULL,
};
ATTRIBUTE_GROUPS(wamp);

#if WAMP_LIVE
/*
 * Take the pins over only from stock's idle state, without changing any
 * level: every output must already be an output at its idle level and every
 * input an input. Then read psfault; the inputs count as verified only if
 * it reads inactive. Returns 0 or a negative error, with nothing held.
 */
static int wamp_take_pins(struct wamp *w)
{
	struct device *dev = w->dev;
	enum amp_temp temp;
	bool asserted;
	int i, ret;

	for (i = 0; i < G_N; i++) {
		w->g[i] = gpiod_get(dev, wamp_gname[i], GPIOD_ASIS);
		if (IS_ERR(w->g[i])) {
			ret = PTR_ERR(w->g[i]);
			w->g[i] = NULL;
			dev_err(dev, "%s (%s): no GPIO (%d)\n", wamp_gname[i],
				wamp_gpin[i], ret);
			goto put;
		}
	}
	for (i = 0; i < G_N; i++) {
		int dir = gpiod_get_direction(w->g[i]);
		int raw = gpiod_get_raw_value_cansleep(w->g[i]);
		bool out = i < G_OUTPUTS;

		/* gpiod_get_direction(): 0 output, 1 input, negative error. */
		if (dir != (out ? 0 : 1) ||
		    (out && raw != wamp_idle_raw[i])) {
			dev_err(dev, "%s (%s) not idle: dir %d level %d; not taking over\n",
				wamp_gname[i], wamp_gpin[i], dir, raw);
			ret = -EBUSY;
			goto put;
		}
	}
	for (i = 0; i < G_OUTPUTS; i++) {
		ret = gpiod_direction_output_raw(w->g[i], wamp_idle_raw[i]);
		if (ret)
			goto put;
	}
	w->muted = true;
	w->power = false;
	w->rail = false;
	w->last_ampfault = gpiod_get_value_cansleep(w->g[G_AMPFAULT]);
	w->last_thermal = gpiod_get_value_cansleep(w->g[G_THERMAL]);

	mutex_lock(&w->lock);
	ret = wamp_hw_read(w, AMP_IN_ALWAYS, &asserted);
	if (!ret)
		ret = wamp_hw_temp(w, &temp);
	mutex_unlock(&w->lock);
	if (ret || asserted || temp == AMP_TEMP_HOT)
		dev_warn(dev, "fault inputs %s: not verified, play refused\n",
			 ret ? "unreadable" : "asserted");
	else
		amp_exec_inputs_verified(&w->e);
	return 0;
put:
	for (i = 0; i < G_N; i++)
		if (w->g[i])
			gpiod_put(w->g[i]);
	return ret;
}
#endif

static int __init wamp_init(void)
{
	struct platform_device *pdev;
	struct wamp *w;
	int ret;

	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	mutex_init(&w->lock);
	INIT_DELAYED_WORK(&w->timer_work, wamp_timer_fn);
	INIT_DELAYED_WORK(&w->poll_work, wamp_poll_fn);
	w->t0 = wamp_now();
	w->min_mute_gap = UINT_MAX;
	w->trip_mc = WEMBLEY_TEMP_FAULT_MC;
	w->cool_mc = WEMBLEY_TEMP_COOL_MC;
	ret = amp_exec_init(&w->e, &wamp_ops, w, &wamp_plat, w, &wamp_timings);
	if (ret) {
		kfree(w);
		return -EINVAL;
	}

#if WAMP_LIVE
	gpiod_add_lookup_table(&wamp_lookup);
#endif
	pdev = platform_device_register_data(NULL, WAMP_NAME,
					     PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		kfree(w);
		return PTR_ERR(pdev);
	}
	w->dev = &pdev->dev;
	dev_set_drvdata(&pdev->dev, w);

#if WAMP_LIVE
	ret = wamp_take_pins(w);
	if (ret) {
		platform_device_unregister(pdev);
		kfree(w);
		return ret;
	}
#else
	/* Simulated inputs are known. */
	amp_exec_inputs_verified(&w->e);
#endif

	w->last_fault = wamp_in_fault(w);
	ret = sysfs_create_groups(&pdev->dev.kobj, wamp_groups);
	if (ret) {
		platform_device_unregister(pdev);
		kfree(w);
		return ret;
	}
	WRITE_ONCE(wamp_instance, w);
	if (WAMP_LIVE && WAMP_GATE)
		dev_warn(&pdev->dev,
			 "amp executor LIVE: real pins taken over at idle, not armed\n");
	else if (WAMP_LIVE)
		dev_info(&pdev->dev,
			 "amp executor: real pins taken over at idle, following the stream\n");
	else
		dev_info(&pdev->dev, "amp executor dry run: no GPIO is driven\n");
	return 0;
}
late_initcall(wamp_init);
