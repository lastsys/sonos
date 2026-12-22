/* Userspace front-panel policy for the Wembley AK4626A mixer: the buttons drive the Speaker
 * controls, and the mute button's green LED is lit while the unit is up and not muted. While the
 * amplifier can't play (a fault, or cooling after an over-temperature trip) the red LED is lit
 * instead.
 * Every change of the Speaker switch goes to syslog (and stdout), saying whether the mute button
 * made it, so a unit that went quiet explains itself on the log server.
 * Kept running by /sbin/wembley-frontpanel. With --mute-held it only says, by its exit status,
 * whether the mute button is down: wembley-boot asks before it starts SSH.
 * No amplifier GPIOs, playback streams, persistent files or shell commands.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <syslog.h>
#include <unistd.h>

#define VOLUME_NAME "Speaker Playback Volume"
#define MUTE_NAME "Speaker Playback Switch"
#define VOLUME_STEP 2 /* 1 dB on the current AK4626A driver */
#define MUTE_LED "/sys/class/leds/wembley:green:mute/brightness"
#define FAULT_LED "/sys/class/leds/wembley:red:status/brightness"
/* "1" while the amplifier can't play; wakes POLLPRI on a change. */
#define AMP_FAULT "/sys/devices/platform/wembley-amp-live/fault"

static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

static void set_id(struct snd_ctl_elem_id *id, const char *name)
{
	memset(id, 0, sizeof(*id));
	id->iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	snprintf((char *)id->name, sizeof(id->name), "%s", name);
}

static int info_for(int fd, const char *name, struct snd_ctl_elem_info *info)
{
	memset(info, 0, sizeof(*info));
	set_id(&info->id, name);
	return ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, info);
}

static int read_control(int fd, const char *name, struct snd_ctl_elem_value *value)
{
	memset(value, 0, sizeof(*value));
	set_id(&value->id, name);
	return ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, value);
}

static int write_control(int fd, struct snd_ctl_elem_value *value)
{
	return ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, value);
}

/* The Speaker switch is on when not muted. */
static char green_state(long speaker_on, int fault)
{
	return speaker_on && !fault ? '1' : '0';
}

/* The log line for a change of the Speaker switch, or NULL for none. `before` is -1 until known. */
static const char *switch_message(long before, long now, int by_button)
{
	if (before == now) return NULL;
	if (by_button) return now ? "mute button: speaker unmuted" : "mute button: speaker muted";
	if (before < 0) return now ? NULL : "speaker muted at start";
	return now ? "speaker unmuted by another program (Snapcast or a mixer)"
		   : "speaker muted by another program (Snapcast or a mixer)";
}

static void note(const char *msg)
{
	if (!msg) return;
	syslog(LOG_NOTICE, "%s", msg);
	printf("frontpanel-alsa: %s\n", msg);
	fflush(stdout);
}

static void write_led(const char *path, char state)
{
	int led = open(path, O_WRONLY | O_CLOEXEC);
	if (led < 0) { perror(path); return; }
	if (write(led, &state, 1) != 1) perror(path);
	close(led);
}

/* Reading from the start also re-arms the attribute's POLLPRI. No attribute
 * (an older kernel), or one that can't be read, shows as no fault. */
static int read_fault(int fd)
{
	char c = '0';

	if (fd >= 0 && pread(fd, &c, 1, 0) != 1) { perror("read amp fault"); return 0; }
	return c == '1';
}

/* The Speaker switch as last seen, so a change can be logged once: -1 until read. */
static long speaker_switch = -1;

static void update_leds(int cfd, int afd)
{
	struct snd_ctl_elem_value value;
	int fault = read_fault(afd);
	long now;

	write_led(FAULT_LED, fault ? '1' : '0');
	if (read_control(cfd, MUTE_NAME, &value)) { perror("read mute for LED"); return; }
	now = value.value.integer.value[0] ? 1 : 0;
	note(switch_message(speaker_switch, now, 0));
	speaker_switch = now;
	write_led(MUTE_LED, green_state(now, fault));
}

/* If another application set a value above the cap, UP leaves it alone;
 * DOWN reduces it gradually. The service never raises above the cap. */
static long volume_next(long value, int direction, long min, long cap)
{
	if (direction > 0) {
		if (value >= cap) return value;
		return value + VOLUME_STEP > cap ? cap : value + VOLUME_STEP;
	}
	return value - VOLUME_STEP < min ? min : value - VOLUME_STEP;
}

#define LONG_BITS (8 * sizeof(long))

/* Opens the buttons' input device, or returns -1. */
static int open_buttons(const char *input)
{
	char name[128] = {0};
	int efd = open(input, O_RDONLY | O_CLOEXEC);

	if (efd < 0) { perror("open input"); return -1; }
	if (ioctl(efd, EVIOCGNAME(sizeof(name) - 1), name) < 0 || strcmp(name, "gpio-keys-polled")) {
		fprintf(stderr, "unexpected input device: %s\n", name);
		close(efd);
		return -1;
	}
	return efd;
}

/* The buttons are only polled (every 100 ms) while the device is open, so wait a few rounds. */
static int mute_held(void)
{
	unsigned long keys[KEY_CNT / LONG_BITS + 1] = {0};
	int efd = open_buttons("/dev/input/event0");

	if (efd < 0) return 1;
	usleep(350000);
	if (ioctl(efd, EVIOCGKEY(sizeof(keys)), keys) < 0) { perror("read keys"); return 1; }
	return !(keys[KEY_MUTE / LONG_BITS] >> (KEY_MUTE % LONG_BITS) & 1);
}

static int selftest(void)
{
	if (volume_next(64, 1, 0, 66) != 66 ||
	    volume_next(66, 1, 0, 66) != 66 ||
	    volume_next(126, 1, 0, 66) != 126 ||
	    volume_next(126, -1, 0, 66) != 124 ||
	    volume_next(1, -1, 0, 66) != 0 ||
	    green_state(1, 0) != '1' || green_state(0, 0) != '0' ||
	    green_state(1, 1) != '0' || green_state(0, 1) != '0') return 1;
	if (switch_message(1, 1, 0) || switch_message(0, 0, 1) || switch_message(-1, 1, 0) ||
	    strcmp(switch_message(-1, 0, 0), "speaker muted at start") ||
	    strcmp(switch_message(1, 0, 1), "mute button: speaker muted") ||
	    strcmp(switch_message(0, 1, 1), "mute button: speaker unmuted") ||
	    strncmp(switch_message(1, 0, 0), "speaker muted by another program", 32) ||
	    strncmp(switch_message(0, 1, 0), "speaker unmuted by another program", 34)) return 1;
	puts("frontpanel-alsa: policy self-test passed");
	return 0;
}

int main(int argc, char **argv)
{
	const char *input = argc > 1 ? argv[1] : "/dev/input/event0";
	const char *mixer = argc > 2 ? argv[2] : "/dev/snd/controlC0";
	struct snd_ctl_elem_info volinfo, muteinfo;
	struct snd_ctl_elem_value v;
	struct input_event event;
	struct snd_ctl_event ctl_event;
	struct pollfd fds[3];
	struct sigaction sa = {0};
	char *end;
	long cap = -1;
	int efd, cfd, afd, subscribe = 1;

	if (argc == 2 && !strcmp(argv[1], "--self-test")) return selftest();
	if (argc == 2 && !strcmp(argv[1], "--mute-held")) return mute_held();
	if (argc > 4) { fprintf(stderr, "usage: %s [event-device [control-device [max-raw]]]\n", argv[0]); return 2; }
	if (argc == 4) {
		errno = 0; cap = strtol(argv[3], &end, 10);
		if (errno || *end || end == argv[3]) { fprintf(stderr, "invalid max-raw\n"); return 2; }
	}
	efd = open_buttons(input);
	if (efd < 0) return 1;
	cfd = open(mixer, O_RDWR | O_CLOEXEC);
	if (cfd < 0) { perror("open ALSA control"); return 1; }
	if (info_for(cfd, VOLUME_NAME, &volinfo) || info_for(cfd, MUTE_NAME, &muteinfo)) {
		perror("ALSA control info"); return 1;
	}
	if (argc < 4)
		cap = volinfo.value.integer.max;
	if (volinfo.type != SNDRV_CTL_ELEM_TYPE_INTEGER || volinfo.count != 2 ||
	    muteinfo.type != SNDRV_CTL_ELEM_TYPE_BOOLEAN || muteinfo.count != 1 ||
	    cap < volinfo.value.integer.min || cap > volinfo.value.integer.max) {
		fprintf(stderr, "unexpected controls or max-raw outside range\n"); return 1;
	}
	if (ioctl(cfd, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &subscribe)) {
		perror("subscribe ALSA events"); return 1;
	}
	fds[0].fd = efd; fds[0].events = POLLIN;
	fds[1].fd = cfd; fds[1].events = POLLIN;
	afd = open(AMP_FAULT, O_RDONLY | O_CLOEXEC);
	if (afd < 0) perror(AMP_FAULT);
	fds[2].fd = afd; fds[2].events = POLLPRI; /* poll ignores -1 */
	sa.sa_handler = on_signal; sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
	openlog("frontpanel", 0, LOG_DAEMON);
	printf("frontpanel-alsa: %s -> %s, max raw %ld; no startup volume changes\n", input, mixer, cap);
	fflush(stdout);
	update_leds(cfd, afd);
	while (!stop) {
		ssize_t n;
		int ready = poll(fds, 3, -1);
		if (ready < 0 && errno == EINTR) continue;
		if (ready < 0) { perror("poll"); return 1; }
		if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
			fprintf(stderr, "input or ALSA control disconnected\n"); return 1;
		}
		if (fds[2].revents) /* sysfs signals a change as POLLPRI | POLLERR */
			update_leds(cfd, afd);
		if (fds[1].revents & POLLIN) {
			n = read(cfd, &ctl_event, sizeof(ctl_event));
			if (n != sizeof(ctl_event)) { fprintf(stderr, "ALSA event read failed\n"); return 1; }
			if (ctl_event.type == SNDRV_CTL_EVENT_ELEM)
				update_leds(cfd, afd);
		}
		if (!(fds[0].revents & POLLIN)) continue;
		n = read(efd, &event, sizeof(event));
		if (n < 0 && errno == EINTR) continue;
		if (n != sizeof(event)) { fprintf(stderr, "input read failed\n"); return 1; }
		if (event.type != EV_KEY) continue;
		if (event.code == KEY_MUTE && event.value == 1) {
			if (read_control(cfd, MUTE_NAME, &v)) { perror("read mute"); continue; }
			v.value.integer.value[0] = !v.value.integer.value[0];
			if (write_control(cfd, &v)) { perror("write mute"); continue; }
			/* Logged here, so the ALSA event this write raises finds nothing new. */
			note(switch_message(speaker_switch, v.value.integer.value[0], 1));
			speaker_switch = v.value.integer.value[0];
			update_leds(cfd, afd);
		} else if ((event.code == KEY_VOLUMEUP || event.code == KEY_VOLUMEDOWN) &&
			   (event.value == 1 || event.value == 2)) {
			int dir = event.code == KEY_VOLUMEUP ? 1 : -1;
			if (read_control(cfd, VOLUME_NAME, &v)) { perror("read volume"); continue; }
			for (int i = 0; i < 2; i++)
				v.value.integer.value[i] = volume_next(v.value.integer.value[i], dir,
								volinfo.value.integer.min, cap);
			if (write_control(cfd, &v)) perror("write volume");
		}
	}
	write_led(MUTE_LED, '0'); /* shutting down */
	write_led(FAULT_LED, '0');
	close(cfd); close(efd); return 0;
}
