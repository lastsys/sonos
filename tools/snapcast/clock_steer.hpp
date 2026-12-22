/*
 * Steers the unit's audio clock (a VCXO behind the kernel's "Audio Clock Trim" control, 0-256,
 * about 1.35 ppm per step) so playback keeps time with the Snapcast server without dropping or
 * repeating samples. build-snapclient.sh copies this file into snapclient's client/ directory
 * and clock-steer.patch calls it. Tests: test-clock-steer.sh.
 *
 * A PI controller on snapclient's own timing error (microseconds, positive = playing late).
 * 1 ppm of rate moves the error by 1 µs/s, so with natural frequency w and critical damping
 * Kp = 2w ppm/µs and Ki = w^2 ppm/µs/s. w = 1/30 s is slow enough that 100 µs of network jitter
 * moves the pitch by less than 7 ppm. The integral is the learned offset between the two clocks:
 * it outlives streams and is saved, so later streams and boots start from it.
 *
 * No locking: everything runs on the player's worker thread, or after it has been joined.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

class ClockSteer
{
public:
    static constexpr int kCentre = 128;
    static constexpr int kMax = 256;
    static constexpr double kPpmPerStep = 1.35;

    /// @param write sets the control, returns false if that failed
    /// @param current the control's value now: the last one used since boot, kCentre if none
    /// @param state_file where the learned value is kept across boots; empty: nowhere
    ClockSteer(std::function<bool(int)> write, int current, std::string state_file)
        : write_(std::move(write)), state_file_(std::move(state_file))
    {
        saved_ = load();
        // Since boot beats saved: it is newer. The centre is what the kernel starts at.
        int start = (current == kCentre && saved_ >= 0) ? saved_ : clampDuty(current);
        integral_ = (start - kCentre) * kPpmPerStep;
        output(integral_);
    }

    /// The control works, so the caller need not correct small errors itself.
    bool active() const
    {
        return active_;
    }

    /// Call about once a second. @p error_us how late playback is, @p dt seconds since last call
    void update(double error_us, double dt)
    {
        if (!active_)
            return;
        dt = std::min(std::max(dt, 0.), 2.);
        // Beyond this the caller re-synchronises; don't let one outlier teach the integral.
        error_us = std::min(std::max(error_us, -kErrorLimit), kErrorLimit);
        integral_ = clampPpm(integral_ + kKi * error_us * dt);
        output(integral_ + kKp * error_us);
        settled_ = std::abs(error_us) < kSettledUs ? settled_ + dt : 0.;
        learned_ = learned_ || settled_ >= kLearnSeconds;
    }

    /// Playback paused or jumped: hold the learned offset, without the correction in progress.
    void hold()
    {
        settled_ = 0.;
        if (active_)
            output(integral_);
    }

    /// Call with the PCM closed: writing NAND while playing could starve the ring. Writes only
    /// a value held steady for kLearnSeconds that differs by kSaveSteps or more, and at most
    /// once a day per process, so a unit that plays daily writes far less than once a day.
    /// @param now seconds on any steady clock. @return true if it wrote the file
    bool save(double now)
    {
        if (!learned_ || state_file_.empty())
            return false;
        int value = dutyFor(integral_);
        if ((saved_ >= 0 && std::abs(value - saved_) < kSaveSteps) || (wrote_ && now - last_write_ < kSaveInterval))
            return false;
        // A failure counts too, so an unwritable /data isn't retried at every pause.
        wrote_ = true;
        last_write_ = now;
        if (!store(value))
            return false;
        saved_ = value;
        return true;
    }

    int duty() const
    {
        return duty_;
    }

    int learned() const
    {
        return dutyFor(integral_);
    }

private:
    static constexpr double kW = 1. / 30.;
    static constexpr double kKp = 2. * kW;
    static constexpr double kKi = kW * kW;
    static constexpr double kErrorLimit = 2000.;
    static constexpr double kSettledUs = 200.;
    static constexpr double kLearnSeconds = 300.;
    static constexpr int kSaveSteps = 8; ///< about 11 ppm, above the integral's own wander
    static constexpr double kSaveInterval = 86400.;

    static int clampDuty(int duty)
    {
        return std::min(std::max(duty, 0), kMax);
    }

    static double clampPpm(double ppm)
    {
        constexpr double limit = kCentre * kPpmPerStep;
        return std::min(std::max(ppm, -limit), limit);
    }

    static int dutyFor(double ppm)
    {
        return clampDuty(kCentre + static_cast<int>(std::lround(clampPpm(ppm) / kPpmPerStep)));
    }

    void output(double ppm)
    {
        int duty = dutyFor(ppm);
        if (duty == duty_)
            return;
        active_ = write_(duty);
        duty_ = duty;
    }

    /// @return the saved value, or -1 if there is none or it isn't a plain number in range
    int load() const
    {
        if (state_file_.empty())
            return -1;
        FILE* f = std::fopen(state_file_.c_str(), "r");
        if (f == nullptr)
            return -1;
        char buf[16] = {};
        size_t len = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        char* end = nullptr;
        long value = std::strtol(buf, &end, 10);
        bool valid = len > 0 && buf[0] >= '0' && buf[0] <= '9' && *end == '\n' && end[1] == '\0' && value <= kMax;
        return valid ? static_cast<int>(value) : -1;
    }

    /// Replaces the file in one step, so a power cut leaves the old value or the new one.
    bool store(int value) const
    {
        const std::string tmp = state_file_ + ".new";
        const std::string text = std::to_string(value) + "\n";
        int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0)
            return false;
        bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && ::fsync(fd) == 0;
        ok = (::close(fd) == 0) && ok;
        ok = ok && std::rename(tmp.c_str(), state_file_.c_str()) == 0;
        if (!ok)
            ::unlink(tmp.c_str());
        return ok;
    }

    std::function<bool(int)> write_;
    std::string state_file_;
    double integral_ = 0.; ///< learned offset, ppm
    int duty_ = -1;
    int saved_ = -1;
    bool active_ = false;
    double settled_ = 0.;
    bool learned_ = false;
    bool wrote_ = false;
    double last_write_ = 0.;
};
