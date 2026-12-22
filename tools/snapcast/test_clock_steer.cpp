// Host test for clock_steer.hpp and clock-steer.patch: built and run by test-clock-steer.sh.
// Runs snapclient's own Stream in virtual time against a modelled server clock, network jitter
// and audio clock. Says nothing about the real VCXO, ALSA driver or network.
#include "stream.hpp" // and clock_steer.hpp
#include "time_provider.hpp"

#include <cinttypes>
#include <ctime>
#include <fstream>
#include <random>
#include <sys/stat.h>

// Virtual clocks, in place of libstdc++'s and libc's: the unit's own clock, in seconds.
static double g_unit_now = 1000.;
std::chrono::steady_clock::time_point std::chrono::steady_clock::now() noexcept
{
    return time_point(std::chrono::nanoseconds(static_cast<int64_t>(g_unit_now * 1e9)));
}
extern "C" time_t time(time_t* t) noexcept
{
    auto s = static_cast<time_t>(g_unit_now);
    if (t != nullptr)
        *t = s;
    return s;
}

static int g_fails = 0;
static void check(bool ok, const std::string& what)
{
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    g_fails += ok ? 0 : 1;
}

struct Result
{
    int corrected = 0;      // frames dropped or repeated after the first 5 s
    int corrected_late = 0; // the same, in the second half
    double bias_us = 0;     // middle of the true sync error's range in the second half
    double spread_us = 0;   // and how far it strays from that
    int duty = -1;
    int learned = -1;
    int swing = 0; // range of the trim in the second half
};

struct Scenario
{
    double audio_ppm = -27.; // audio clock against the server's, at the centre
    double drift_ppm = 0.;   // added linearly over the run
    double unit_ppm = 20.;   // unit's CPU clock against the server's
    double net_us = 100.;    // sigma of each time-sync sample
    double sched_us = 300.;  // mean wake-up lateness
    double seconds = 1800.;
};

// steer: shared controller or null; duty: what the model's clock follows
static Result play(const Scenario& sc, const std::shared_ptr<ClockSteer>& steer, const int& duty)
{
    constexpr double rate = 44100.;
    constexpr int period = 240, ring = 3600, chunk = 882;
    std::mt19937 rng(7);
    std::normal_distribution<double> net(0., sc.net_us);
    std::exponential_distribution<double> sched(1. / std::max(sc.sched_us, 1e-3));

    const SampleFormat format("44100:16:2");
    Stream stream(format, format);
    stream.setBufferLen(1000);
    if (steer)
        stream.setClockSteer(steer);

    Result res;
    const double unit0 = g_unit_now;
    double server = 0., next_sync = 0.;
    int64_t sent = 0;
    uint32_t expect = 0;
    bool started = false;
    int lo = 1000, hi = -1;
    double early = 1e9, tardy = -1e9;
    std::vector<uint32_t> out(period);
    TimeProvider::getInstance().setDiffToServer(0); // forget the previous run below
    for (int i = 0; i < 400; ++i)
        TimeProvider::getInstance().setDiffToServer((5000. - unit0) * 1000. + net(rng) / 1000.);

    while (server < sc.seconds)
    {
        double ppm = sc.audio_ppm + sc.drift_ppm * server / sc.seconds + (duty - 128) * 1.35;
        server += period / (rate * (1. + ppm * 1e-6));
        const double tick_unit = unit0 + server * (1. + sc.unit_ppm * 1e-6);
        while (sent * chunk / rate < server)
        {
            auto pcm = std::make_unique<msg::PcmChunk>(format, 20);
            auto usec = static_cast<int64_t>(sent * chunk * 1e6 / rate);
            pcm->timestamp.sec = static_cast<int32_t>(5000 + usec / 1000000);
            pcm->timestamp.usec = static_cast<int32_t>(usec % 1000000);
            for (int i = 0; i < chunk; ++i)
            {
                auto n = static_cast<uint32_t>(sent * chunk + i + 1); // 0 is silence
                memcpy(pcm->payload + i * 4, &n, 4);
            }
            g_unit_now = tick_unit;
            stream.addChunk(std::move(pcm));
            ++sent;
        }
        if (server >= next_sync)
        {
            g_unit_now = tick_unit;
            TimeProvider::getInstance().setDiffToServer((5000. + server - tick_unit) * 1000. + net(rng) / 1000.);
            next_sync += 1.;
        }
        // The driver reports whole periods, so a late wake-up looks like late playback.
        g_unit_now = tick_unit + std::min(sched(rng), 4000.) * 1e-6;
        const int delay = ring - period;
        if (!stream.getPlayerChunk(out.data(), chronos::usec(static_cast<int64_t>(delay * 1e6 / rate)), period))
            std::fill(out.begin(), out.end(), 0);

        const bool late = server > sc.seconds / 2;
        if (server > 5.)
            for (uint32_t n : out)
            {
                if (started && n != expect)
                {
                    int jump = std::abs(static_cast<int>(n - expect));
                    res.corrected += jump;
                    res.corrected_late += late ? jump : 0;
                }
                started = true;
                expect = n + 1;
            }
        if (late)
        {
            double heard = server + delay / rate;
            double error = (heard - (out[0] - 1.) / rate - 1.) * 1e6;
            early = std::min(early, error);
            tardy = std::max(tardy, error);
            lo = std::min(lo, duty);
            hi = std::max(hi, duty);
        }
    }
    res.duty = duty;
    res.learned = steer ? steer->learned() : -1;
    res.swing = hi - lo;
    res.bias_us = (early + tardy) / 2;
    res.spread_us = (tardy - early) / 2;
    g_unit_now += 5.;
    return res;
}

static Result report(const char* name, const Result& r)
{
    printf("      %-34s corrected %5d (late half %5d), error %5.0f +-%4.0f us, trim %3d, learned %3d, swing %d\n", name, r.corrected,
           r.corrected_late, r.bias_us, r.spread_us, r.duty, r.learned, r.swing);
    return r;
}

static std::string slurp(const std::string& path)
{
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), {}};
}

int main()
{
    AixLog::Log::init<AixLog::SinkNull>();
    char tmpl[] = "/tmp/clock-steer-XXXXXX";
    const std::string dir = mkdtemp(tmpl), file = dir + "/audio-clock";
    int duty = 128, writes = 0;
    auto write = [&](int d)
    {
        duty = d;
        ++writes;
        return true;
    };
    auto fresh = [&](const std::string& state = "")
    {
        duty = 128;
        return std::make_shared<ClockSteer>(write, 128, state);
    };
    Scenario wired;

    // snapclient takes the median of its last 200 time syncs, so a CPU clock 20 ppm off leaves a
    // fixed bias of about 100 s x 20 ppm = 2 ms, steered or not. What steering must not do is stray.
    Scenario exact = wired;
    exact.unit_ppm = 0;
    auto r = report("unsteered, exact CPU clock", play(exact, nullptr, duty));
    check(std::abs(r.bias_us) < 500, "no bias without a CPU clock offset");
    r = report("unsteered, -27 ppm", play(wired, nullptr, duty));
    const double plain_bias = r.bias_us;
    check(r.corrected > 1500, "without steering, frames are dropped (about 1.2 a second)");

    auto steer = fresh(file);
    r = report("steered, -27 ppm", play(wired, steer, duty));
    check(r.corrected == 0, "steered: not one frame dropped or repeated");
    check(std::abs(r.learned - 148) <= 4, "learned the offset (27 ppm = 20 steps)");
    check(std::abs(r.bias_us - plain_bias) < 300 && r.spread_us < 500, "as close to the server as without steering, within 0.5 ms");

    check(steer->save(g_unit_now) && slurp(file) == std::to_string(steer->learned()) + "\n", "saved once playback stopped");
    check(!steer->save(g_unit_now + 1e6), "an unchanged value isn't written again");
    auto next = std::make_shared<ClockSteer>(write, 128, file);
    check(next->duty() == steer->learned(), "after a reboot, starts from the saved value");
    next = std::make_shared<ClockSteer>(write, 99, file);
    check(next->duty() == 99, "after a restart without a reboot, keeps the control's value");

    Scenario brief = wired;
    brief.seconds = 120;
    next = std::make_shared<ClockSteer>(write, 128, file);
    r = report("next stream from the saved value", play(brief, next, duty));
    check(r.corrected == 0, "later streams start without corrections");
    check(!next->save(g_unit_now), "two minutes are too short to learn from");

    Scenario sc = wired;
    sc.audio_ppm = 160;
    steer = fresh();
    r = report("+160 ppm, near the limit", play(sc, steer, duty));
    check(r.corrected_late == 0, "an offset near the limit still settles without corrections");

    sc.audio_ppm = -300;
    steer = fresh();
    r = report("-300 ppm, out of range", play(sc, steer, duty));
    check(r.duty == 256 && r.corrected_late > 0 && std::abs(r.bias_us) < 3000 && r.spread_us < 500, "out of range: at the rail, frames are dropped, still in time");

    sc = wired;
    sc.drift_ppm = 15;
    steer = fresh();
    r = report("15 ppm of warm-up drift", play(sc, steer, duty));
    check(r.corrected == 0, "follows a warming crystal without corrections");

    sc = wired;
    sc.net_us = 2000;
    sc.sched_us = 800;
    steer = fresh();
    r = report("Wi-Fi-like jitter (2 ms)", play(sc, steer, duty));
    check(r.corrected_late == 0, "Wi-Fi-like jitter settles without corrections");
    // 60 steps are 81 ppm or 0.14 cent; a trained ear hears a few cents.
    check(r.swing <= 60, "and the pitch moves by far less than anyone can hear");

    // No control, or one that stops working: exactly snapclient's own behaviour.
    duty = 128;
    auto dead = std::make_shared<ClockSteer>([](int) { return false; }, 128, "");
    check(!dead->active(), "a failing control turns steering off");
    auto a = play(wired, nullptr, duty), b = play(wired, dead, duty);
    check(std::abs(a.corrected - b.corrected) < a.corrected / 10, "which leaves snapclient's own correction in charge");

    for (const char* bad : {"", "\n", "x\n", "-5\n", "257\n", "140", "140\n9\n", "99999999999999\n"})
    {
        std::ofstream(file) << bad;
        ClockSteer s(write, 128, file);
        check(s.duty() == 128, std::string("bad state file ignored: ") + std::to_string(strlen(bad)) + " bytes");
    }

    // Save policy: at most daily, and an unwritable directory is tried once a day too.
    std::ofstream(file) << "128\n";
    ClockSteer p(write, 128, file);
    auto settle = [&](ClockSteer& s, double error, int n)
    {
        for (int i = 0; i < n; ++i)
            s.update(error, 1.);
    };
    settle(p, 150, 400);
    check(p.save(1000.), "a settled, changed value is saved");
    settle(p, 150, 400);
    check(!p.save(1000. + 3600.), "but not again within the day");
    check(p.save(1000. + 86401.), "and again the next day");
    ClockSteer u(write, 128, dir + "/missing/audio-clock");
    settle(u, 150, 400);
    check(!u.save(1.) && u.active(), "an unwritable directory is harmless");
    struct stat st{};
    check(stat((file + ".new").c_str(), &st) != 0, "no temporary file left behind");

    unlink(file.c_str());
    rmdir(dir.c_str());
    printf("%s\n", g_fails != 0 ? "FAILED" : "all passed");
    return g_fails != 0 ? 1 : 0;
}
