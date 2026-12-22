// Host test for mixer-event-lifetime.patch: snapclient's real AlsaPlayer on a fake mixer, built
// and run by test-mixer-events.sh under AddressSanitizer.
//
// The player watches the mixer with two handlers on the io_context: one for an event, and one
// 20 ms later that reads the volume. Controller::reconnect() destroys the player from another
// handler. "timer" does that with the timer expired and its handler queued, which can't be
// cancelled any more and still runs: the crash the patch fixes. "event" does it with a mixer event
// pending; that wait is still cancelled, with or without the patch. "live" checks that a volume
// change still arrives.
// No sound card: the control and mixer calls below replace libasound's.
#include "client/player/alsa_player.hpp"

#include <boost/asio/post.hpp>

#include <cstdio>
#include <cstring>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;

static int event_pipe[2];
static int volume_reads;

extern "C"
{
int snd_ctl_open(snd_ctl_t** ctl, const char*, int)
{
    *ctl = reinterpret_cast<snd_ctl_t*>(&event_pipe);
    return 0;
}
int snd_ctl_close(snd_ctl_t*) { return 0; }
int snd_ctl_subscribe_events(snd_ctl_t*, int) { return 0; }
int snd_ctl_poll_descriptors_count(snd_ctl_t*) { return 1; }
int snd_ctl_poll_descriptors(snd_ctl_t*, struct pollfd* p, unsigned int)
{
    p->fd = event_pipe[0];
    p->events = POLLIN;
    return 1;
}
int snd_ctl_poll_descriptors_revents(snd_ctl_t*, struct pollfd*, unsigned int, unsigned short* revents)
{
    *revents = POLLIN;
    return 0;
}
int snd_ctl_read(snd_ctl_t*, snd_ctl_event_t*)
{
    char c;
    return read(event_pipe[0], &c, 1) == 1 ? 1 : -EAGAIN;
}
snd_ctl_event_type_t snd_ctl_event_get_type(const snd_ctl_event_t*) { return SND_CTL_EVENT_ELEM; }

int snd_mixer_open(snd_mixer_t** m, int)
{
    *m = reinterpret_cast<snd_mixer_t*>(&event_pipe);
    return 0;
}
int snd_mixer_close(snd_mixer_t*) { return 0; }
int snd_mixer_attach(snd_mixer_t*, const char*) { return 0; }
int snd_mixer_selem_register(snd_mixer_t*, struct snd_mixer_selem_regopt*, snd_mixer_class_t**) { return 0; }
int snd_mixer_load(snd_mixer_t*) { return 0; }
int snd_mixer_handle_events(snd_mixer_t*) { return 0; }
snd_mixer_elem_t* snd_mixer_find_selem(snd_mixer_t*, const snd_mixer_selem_id_t*)
{
    return reinterpret_cast<snd_mixer_elem_t*>(&event_pipe);
}
int snd_mixer_selem_get_playback_dB_range(snd_mixer_elem_t*, long* lo, long* hi)
{
    *lo = -6300;
    *hi = 0;
    return 0;
}
int snd_mixer_selem_get_playback_dB(snd_mixer_elem_t*, snd_mixer_selem_channel_id_t, long* v)
{
    ++volume_reads;
    *v = -1000;
    return 0;
}
int snd_mixer_selem_get_playback_switch(snd_mixer_elem_t*, snd_mixer_selem_channel_id_t, int* on)
{
    *on = 0;
    return 0;
}
}

static int fail(const char* what)
{
    fprintf(stderr, "FAIL: %s\n", what);
    return 1;
}

int main(int argc, char** argv)
{
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode != "live" && mode != "event" && mode != "timer")
        return fail("usage: live|event|timer");
    if (pipe(event_pipe) != 0)
        return fail("pipe");

    boost::asio::io_context io;
    ClientSettings::Player settings;
    settings.pcm_device.name = "hw:0";
    settings.mixer.mode = ClientSettings::Mixer::Mode::hardware;
    settings.mixer.parameter = "Speaker";
    const SampleFormat format(48000, 16, 2);
    auto player = std::make_unique<player::AlsaPlayer>(io, settings, std::make_shared<Stream>(format, format));
    int notified = 0;
    bool muted = false;
    player->setVolumeCallback([&](const player::Player::Volume& v)
    {
        ++notified;
        muted = v.mute;
    });
    player->initMixer(); // private: start() would also open a PCM

    auto mixer_changes = []
    {
        if (write(event_pipe[1], "x", 1) != 1)
            _exit(3);
    };

    if (mode == "live")
    {
        mixer_changes();
        io.run_for(200ms);
        if (notified != 1 || !muted)
            return fail("a volume change on a living player must be reported once, with its mute");
        player.reset();
        io.restart();
        io.run_for(50ms);
        puts("live: ok");
        return 0;
    }

    if (mode == "timer")
    {
        // The event handler runs and starts the 20 ms timer.
        mixer_changes();
        io.run_one();
    }
    // One long handler (a busy unit), then the destruction. In between, the reactor finds the
    // event or the expired timer and queues it behind the destruction.
    boost::asio::post(io, [&]
    {
        if (mode == "event")
            mixer_changes();
        std::this_thread::sleep_for(60ms);
        boost::asio::post(io, [&] { player.reset(); });
    });
    io.restart();
    io.run_for(200ms);
    if (player)
        return fail("the player wasn't destroyed");
    if (volume_reads != 0 || notified != 0)
        return fail("a handler used the player after its destruction");
    printf("%s: ok\n", mode.c_str());
    return 0;
}
