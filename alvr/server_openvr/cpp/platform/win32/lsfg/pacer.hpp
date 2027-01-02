#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
// All times are in ms. A slot is the time between two images of the stream.
namespace lsfg {
struct Output {
    double content, phase, display;
    bool interpolated() const noexcept { return phase < 1; }
};

// The delay that recent frames needed, ignoring a single transient outlier once enough samples
// exist so one GPU hiccup does not pin latency high for a full window.
class DelayHistory {
    struct Need {
        double time, delay;
    };
    std::array<Need, 256> needs_ { };
    size_t count_ = 0;

public:
    double needed(double time, double delay) noexcept {
        needs_[count_++ % needs_.size()] = { time, delay };
        double first = 0, second = 0;
        unsigned recent = 0;
        for (size_t i = std::min(count_, needs_.size()); i--;) {
            if (time - needs_[i].time < 1000) {
                ++recent;
                const double d = needs_[i].delay;
                if (d >= first) {
                    second = first;
                    first = d;
                } else if (d > second) {
                    second = d;
                }
            }
        }
        return recent >= 8 ? std::max(delay, second) : std::max(delay, first);
    }
};

// Spreads the images between two game frames evenly.
class Pacer {
    double previous_ = 0, delay_ = 0, shown_ = 0;
    double next_ = 1; // steps from the previous game frame to the next image
    unsigned catching_ = 0; // images left of a run that gets ahead by one slot
    bool started_ = false;
    DelayHistory history_;
    std::array<Output, 101> outputs_ { };

public:
    double delay() const noexcept { return delay_; }

    // content is the time of the refresh that started the game frame, ready is when its first
    // image can be sent. The images fill every slot. Without a slot there are exactly multiplier.
    std::span<const Output>
    plan(double content, double ready, double slot, double multiplier) noexcept {
        const double delta = content - previous_;
        if (!started_ || delta <= 0 || delta > 115) {
            *this = { };
            started_ = true;
            previous_ = content;
            shown_ = ready;
            delay_ = history_.needed(ready, ready - content);
            outputs_[0] = { content, 1, ready };
            return { outputs_.data(), 1 };
        }
        const double step = slot ? slot : delta / multiplier, steps = delta / step;
        // Put the images on the game frames if these take whole slots, so that all get shown.
        const bool whole = std::abs(steps - std::round(steps)) < 0.02;
        if (whole && !catching_)
            next_ = 1;
        double required = ready - previous_ - next_ * step;
        if (whole && catching_ && required > delay_) {
            catching_ = 0;
            next_ = 1;
            required = ready - previous_ - step;
        }
        // An image next to a game frame shows that frame.
        const double margin = slot ? 0.2 : 1e-6;
        size_t n = 0;
        if (next_ <= steps + margin) {
            // Track the frame's true steady-state requirement (next_=1) in needed() so temporary
            // next_ < 1 dips during catching_ do not pollute the history with fake high delays.
            const double steadyRequired = whole ? ready - previous_ - step : required;
            const double goal
                = std::min(history_.needed(ready, steadyRequired), required + 3 * step);
            delay_ = std::max(delay_, required);
            if (slot && !catching_ && delay_ - goal >= slot)
                catching_ = 8;
            while (next_ <= steps + margin && n < outputs_.size()) {
                const double time = previous_ + next_ * step;
                if (catching_) // The motion gets faster by an eighth, the stream keeps its rate.
                    delay_ = std::max(goal, std::min(delay_, shown_ + step - time));
                else if (delay_ > goal)
                    delay_ = std::max(goal, delay_ - (slot ? 0.025 : 0.1) * step);
                shown_ = time + delay_;
                outputs_[n++] = { time, next_ < steps - margin ? next_ / steps : 1, shown_ };
                next_ += catching_ ? 1.125 : 1;
                if (catching_)
                    --catching_;
            }
        }
        next_ -= steps;
        previous_ = content;
        return { outputs_.data(), n };
    }
};

// Fills every slot while the game runs at a rate of its own, such as 74 FPS in a 120 FPS stream.
// The slots keep the pace of the headset and never move for a late frame. Each image shows the
// moment of the motion that is due in its slot.
class Resampler {
    double slot_ = 0, shortest_ = 0; // ms per image, and the least per game frame
    double start_ = 0; // when SteamVR was told to start the last game frame
    double refresh_ = 0, interval_ = 0; // of the last game frame, and the average between them
    double moment_ = 0; // that the last game frame shows
    double image_ = 0, shown_ = 0; // the moment that the last image shows, and when it does
    double speed_ = 1; // of the motion, which differs a little while the delay is adjusted
    bool whole_ = false; // The last game frame is an image itself.
    DelayHistory history_;
    std::array<Output, 101> outputs_ { };

public:
    Resampler() = default;
    Resampler(double slot, double shortest) noexcept
        : slot_(slot)
        , shortest_(shortest) { }

    double delay() const noexcept { return shown_ - image_; }

    // The next game frame has none before it to start from. The slots go on.
    void restart() noexcept { refresh_ = 0; }

    // refresh started the game frame and ready is when its first image can be sent. nudge gently
    // shifts the slots into phase with the headset.
    std::span<const Output> plan(double refresh, double ready, double nudge) noexcept {
        const double interval = refresh - refresh_;
        if (!refresh_ || interval <= 0 || interval > 115) {
            const double slots = shown_ ? std::max(1., std::ceil((ready - shown_) / slot_)) : 0;
            shown_ = shown_ ? shown_ + slots * slot_ : ready;
            refresh_ = moment_ = image_ = refresh;
            interval_ = 0;
            speed_ = 1;
            whole_ = true;
            outputs_[0] = { refresh, 1, shown_ };
            return { outputs_.data(), 1 };
        }
        interval_ = interval_ ? interval_ + 0.1 * (interval - interval_) : interval;
        // An engine reads its clock somewhere between the refresh before and this one. The middle
        // keeps an uneven pair of frames from playing one too fast and the other too slow.
        const double moment
            = std::max(refresh + 0.5 * (interval_ - interval), moment_ + 0.1 * slot_);
        // An image this close to a game frame shows that frame. Close to the full rate more of them
        // do, as the game might hold that rate without the work for the images in between.
        const double step = speed_ * slot_, edge = (interval_ < 1.15 * slot_ ? 0.1 : 0.05) * slot_;
        const double first = std::max(image_ + step, moment_ + edge);
        // Leave slots empty rather than sending a very late image that the headset drops.
        double display = shown_ + slot_ + std::clamp(nudge, -0.08, 0.08);
        if (ready - display > 0.6 * slot_)
            display += slot_ * std::ceil((ready - display) / slot_ - 0.6);
        size_t n = 0;
        bool whole = false;
        for (double time = first; time <= moment + edge && n < outputs_.size(); time += step) {
            whole = time >= moment - edge;
            outputs_[n++] = { time, whole ? 1 : (time - moment_) / (moment - moment_), display };
            image_ = time;
            shown_ = display;
            display += slot_;
        }
        // Sooner or later an image falls right behind a game frame and has to wait for the next
        // one, unless the game runs at a whole fraction of the stream. That image may be a little
        // late, because the headset waits for it. This keeps the delay lower.
        const double base = whole && whole_ ? first : moment_ + edge + 0.25 * slot_;
        const double missing = (history_.needed(ready, ready - base) - delay()) / slot_;
        speed_ = 1 - std::clamp(missing * (missing > 0 ? 0.125 : 0.05), -0.125, 0.125);
        whole_ = whole;
        refresh_ = refresh;
        moment_ = moment;
        return { outputs_.data(), n };
    }

    // When to start the next game frame: at once. Waiting for a slot would make a steady game
    // uneven. Only one that is faster than the stream waits, for the moment of an image.
    double next(double time) noexcept {
        double due = std::max(time, start_ + shortest_);
        if (due > time) {
            const double step = speed_ * slot_;
            const double image = image_ + step * std::round((due - image_) / step);
            due += std::clamp(image - due, -0.05 * slot_, 0.05 * slot_);
            // SteamVR's vrcompositor times out waiting for PostPresent after 100 ms.
            due = std::clamp(due, time, time + 85);
        }
        return start_ = due;
    }
};

// Tells SteamVR when to start the next game frame. A game that keeps missing its refresh gets a
// lower rate that it can hold, since an uneven one costs more delay and never looks smooth.
class Cadence {
    double slot_ = 0, fastest_ = 1, slowest_ = 1, retry_ = 1;
    double steps_ = 1, refresh_ = 0, started_ = 0, changed_ = 0, hold_ = 3000;
    double probeBusy_ = 0, failedTarget_ = 0, failedBusy_ = 0, lighterSince_ = 0;
    uint32_t misses_ = 0;
    int frames_ = 0;
    bool faster_ = false;
    bool borderlineProbe_ = false;
    bool steppedDown_ = false;
    std::array<double, 4> observed_ { };
    unsigned observedCount_ = 0;

    void change(double time, double steps) noexcept {
        steps_ = steps;
        changed_ = time;
        lighterSince_ = 0;
        misses_ = frames_ = 0;
        observedCount_ = 0;
    }

public:
    Cadence() = default;
    // Steps are slots per game frame. After a repeated frame the game gets a refresh after retry.
    // Adapt down to 10 FPS (100 ms per game frame), matching original LSFG.
    Cadence(double slot, double fastest, double retry, bool adapt) noexcept
        : slot_(slot)
        , fastest_(fastest)
        , slowest_(adapt ? std::max(fastest, std::floor(100 / slot + 1e-6)) : fastest)
        , retry_(retry)
        , steps_(fastest) { }

    double slot() const noexcept { return slot_; }
    double steps() const noexcept { return steps_; }
    double slowest() const noexcept { return slowest_; }

    // Clear transient miss/settle tracking across loading/GC stalls (<10 FPS suspend or reset)
    // so recovery frames draining out of a pause do not falsely downshift or double probe backoff.
    void suspend() noexcept {
        misses_ = 0;
        frames_ = 0;
        observedCount_ = 0;
        lighterSince_ = 0;
    }

    // A game frame arrived, late if there were refreshes without a new one or if the GPU cannot
    // keep up. busy is the part of the time that the GPU worked during the last second, 0 if
    // unknown. observedSteps is the measured game interval in output slots, 0 if unknown.
    // clockNormalized is true when busy already accounts for GPU downclocking (e.g. NVML).
    // gpuMs is the recent measured GPU frame time in milliseconds, 0 if unknown.
    void frame(
        double time,
        bool late,
        double busy,
        double observedSteps = 0,
        bool clockNormalized = false,
        double gpuMs = 0
    ) noexcept {
        if (!started_)
            started_ = time;
        // Ignore the first 500 ms after startup (low GPU clocks, shader compilation) and the
        // initial frames after a cadence change (longer settle after step-down to drain backlog).
        const bool warming = !changed_ && time - started_ < 500;
        const int settle = steppedDown_ ? 6 : 3;
        const bool active = !warming && ++frames_ > settle;
        misses_ = misses_ << 1 | uint32_t(active && late);
        if (active && observedSteps > 0)
            observed_[observedCount_++ % observed_.size()] = observedSteps;
        const int recent = std::popcount(misses_ & 0x3fffffff);
        const double faster = std::max(std::ceil(steps_) - 1, fastest_);
        // Constant-rate and decreasing output-rate work (YUV conversion, fewer generated frames,
        // compositor/desktop) does not scale up with base FPS; only the game-rate share does.
        const double fixed = std::min(busy, 0.12);
        const double predicted = fixed + (busy - fixed) * steps_ / faster;
        const double elapsed = time - changed_;

        // Rolling-average GPU load (1 s window) can finish reflecting a rising heavy scene shortly
        // after a failed probe drops back; after 1 s (once probe-tier samples have flushed out),
        // track the peak lower-tier busy up to 2.5 s so leaving that heavy scene is detected.
        if (failedTarget_ > 0 && elapsed >= 1000 && elapsed < 2500 && busy > failedBusy_)
            failedBusy_ = busy;

        // Holding a stepped-up tier cleanly for >= 3 s proves that step-up succeeded; clear any
        // backoff left over from a lower tier so it does not penalize the next tier up.
        if (faster_ && elapsed >= 3000 && recent == 0) {
            hold_ = 3000;
            failedTarget_ = failedBusy_ = 0;
            faster_ = false;
            borderlineProbe_ = false;
        }

        // Give up quickly on a higher rate that does not work out.
        if (recent >= (faster_ && frames_ < 30 ? 2 : 4) && steps_ < slowest_) {
            // Try a higher rate less often each time the game cannot hold it.
            if (faster_ && elapsed < 10000) {
                const double baseHold = borderlineProbe_ ? std::max(hold_, 8000.) : hold_;
                hold_ = std::min(2 * baseHold, 60000.);
                failedTarget_ = steps_;
                failedBusy_ = probeBusy_;
            } else {
                hold_ = 3000;
                failedTarget_ = failedBusy_ = 0;
            }
            faster_ = false;
            borderlineProbe_ = false;
            steppedDown_ = true;
            double nextSteps = std::floor(steps_) + 1;
            if (observedCount_ >= observed_.size()) {
                const double consistent
                    = std::floor(*std::min_element(observed_.begin(), observed_.end()) + 0.15);
                nextSteps = std::max(nextSteps, consistent);
            }
            change(time, std::min(nextSteps, slowest_));
        } else if (steps_ > fastest_ && recent < 2) {
            // Clear stale backoff when leaving a heavy area (GPU load stayed meaningfully lighter
            // for >= 1.5 s) so recovery back to a higher tier does not wait up to 60 s.
            if (failedTarget_ > 0 && std::abs(failedTarget_ - faster) < 0.01 && failedBusy_ > 0.25
                && busy > 0 && recent == 0 && frames_ >= 12 && busy <= failedBusy_ - 0.10) {
                if (!lighterSince_)
                    lighterSince_ = time;
                if (elapsed >= 2000 && time - lighterSince_ >= 1500) {
                    hold_ = predicted < 0.78 ? 2500 : 3000;
                    failedTarget_ = failedBusy_ = 0;
                    lighterSince_ = 0;
                }
            } else {
                lighterSince_ = 0;
            }

            // Do not carry another tier's failure backoff onto a different target tier, and cap
            // wait at 20 s when predicted GPU load is comfortably below 0.88.
            double effHold
                = failedTarget_ > 0 && std::abs(failedTarget_ - faster) > 0.01 ? 3000. : hold_;
            if (predicted < 0.88)
                effHold = std::min(effHold, 20000.);

            const double confidentLimit = clockNormalized ? 0.94 : 0.92;
            const double borderlineLimit = clockNormalized ? 1.04 : 1.15;
            const double confidentWait
                = faster_ && recent == 0 && frames_ >= 12 && predicted < 0.80 ? 1000. : effHold;
            // Avoid probing right into a fresh GPU spike before the 1 s load average catches up.
            const bool gpuTooHigh = busy >= 0.65 && gpuMs > slot_ * faster * 0.92;

            bool stepUp = false;
            bool borderline = false;
            if (!gpuTooHigh) {
                if (predicted < confidentLimit) {
                    stepUp = elapsed > confidentWait;
                } else if (busy < 0.90 && predicted < borderlineLimit) {
                    // Downclocked GPUs (especially without clock normalization) can report ~75-85%
                    // busy even with ample headroom; allow a backed-off probe instead of waiting
                    // 60 s.
                    borderline = true;
                    stepUp = elapsed > std::max(effHold, 8000.);
                } else if (busy < 0.92 && predicted < 1.20 && elapsed > 60000) {
                    borderline = true;
                    stepUp = true;
                }
            }

            if (stepUp) {
                faster_ = true;
                borderlineProbe_ = borderline;
                steppedDown_ = false;
                probeBusy_ = busy;
                change(time, faster);
            }
        } else {
            lighterSince_ = 0;
        }
    }

    // Skip whole slots when late. A shifted grid would make the motion uneven.
    // phaseNudgeMs gently shifts the grid into phase with headset VSync (clamped to keep
    // whole-slot spacing within Pacer's tolerance).
    double next(double time, bool repeated, double phaseNudgeMs = 0.0) noexcept {
        const double nudge = repeated ? 0.0 : std::clamp(phaseNudgeMs, -0.08, 0.08);
        double due = refresh_ + slot_ * (repeated ? retry_ : steps_) + nudge;
        if (!refresh_ || time - due > std::max(100., slot_ * steps_))
            due = time;
        else if (time - due > slot_ / 4)
            due += slot_ * std::ceil((time - due) / slot_ - 0.25);
        // SteamVR's vrcompositor times out waiting for PostPresent after 100 ms.
        if (due - time > 85.)
            due -= slot_ * std::ceil((due - time - 85.) / slot_);
        return refresh_ = due;
    }
};

// The refreshes that started the latest game frames. Tracking samples reach us unevenly over the
// network, so their own times are no use for spacing the images.
class Refreshes {
    struct Refresh {
        double time;
        uint64_t pose;
    };
    std::array<Refresh, 64> items_ { };
    uint64_t count_ = 0, last_ = 0;

    const Refresh& item(uint64_t i) const noexcept { return items_[i % items_.size()]; }

public:
    // pose is the newest one that SteamVR had at that time.
    void add(double time, uint64_t pose) noexcept {
        items_[count_++ % items_.size()] = { time, pose };
    }

    // A frame uses the newest pose right after its refresh. Returns 0 if that is too long ago.
    double find(uint64_t pose) noexcept {
        uint64_t found = 0;
        for (uint64_t i = count_; i > 0 && count_ - i < items_.size(); --i) {
            const uint64_t newest = item(i - 1).pose;
            if (newest > pose)
                continue;
            // Several refreshes fit when no new pose arrived between them. Frames keep their order.
            if (found && (newest < pose || i <= last_))
                break;
            found = i;
        }
        if (!found)
            return 0;
        last_ = found;
        return item(found - 1).time;
    }
};
} // namespace lsfg
