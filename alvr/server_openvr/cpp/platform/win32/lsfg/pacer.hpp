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

// Spreads the images between two game frames evenly.
class Pacer {
    struct Need {
        double time, delay;
    };
    double previous_ = 0, delay_ = 0, shown_ = 0;
    double next_ = 1; // steps from the previous game frame to the next image
    unsigned catching_ = 0; // images left of a run that gets ahead by one slot
    bool started_ = false;
    std::array<Need, 256> needs_ { };
    size_t count_ = 0;
    std::array<Output, 101> outputs_ { };

    // The delay that recent frames needed, ignoring a single transient outlier once enough samples
    // exist so one GPU hiccup does not pin latency high for a full window.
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
            delay_ = needed(ready, ready - content);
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
            const double goal = std::min(needed(ready, steadyRequired), required + 3 * step);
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

// Tells SteamVR when to start the next game frame. A game that keeps missing its refresh gets a
// lower rate that it can hold, since an uneven one costs more delay and never looks smooth.
class Cadence {
    double slot_ = 0, fastest_ = 1, slowest_ = 1, retry_ = 1;
    double steps_ = 1, refresh_ = 0, started_ = 0, changed_ = 0, hold_ = 3000;
    double probeBusy_ = 0, probeGameBusy_ = 0;
    double failedTarget_ = 0, failedBusy_ = 0, failedGameBusy_ = 0, lighterSince_ = 0;
    uint32_t misses_ = 0;
    int frames_ = 0;
    bool adapt_ = false;
    bool faster_ = false;
    bool probeAmbiguous_ = false;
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
        , steps_(fastest)
        , adapt_(adapt) { }

    double slot() const noexcept { return slot_; }
    double steps() const noexcept { return steps_; }
    double slowest() const noexcept { return slowest_; }
    bool adapts() const noexcept { return adapt_; }

    // A game frame arrived, late if there were refreshes without a new one or if the GPU cannot
    // keep up. busy is the part of the time that the GPU worked during the last second, 0 if
    // unknown; gameBusy excludes our own frame generation process so stepping up to native rate
    // (where frame generation is bypassed) does not count LSFG cost that will disappear.
    void frame(
        double time,
        bool late,
        double busy,
        double observedSteps = 0,
        double gameBusy = 0,
        bool bypassAtOne = false
    ) noexcept {
        if (!started_)
            started_ = time;
        const bool atNative = bypassAtOne && steps_ <= 1.05;
        // Ignore the first 500 ms after startup (low GPU clocks, shader compilation) and the
        // initial frames after a cadence change while queued GPU work drains or boost clocks ramp.
        const bool warming = !changed_ && time - started_ < 500;
        const int settleFrames = faster_ && atNative ? 10 : 3;
        const bool active = !warming && ++frames_ > settleFrames;
        misses_ = misses_ << 1 | uint32_t(active && late);
        if (active && observedSteps > 0)
            observed_[observedCount_++ % observed_.size()] = observedSteps;
        const int recent = std::popcount(misses_ & 0x3fffffff);
        const double faster = std::max(std::ceil(steps_) - 1, fastest_);
        const bool toBypass = bypassAtOne && faster <= 1.0 + 1e-6;
        // When stepping up to native rate with auto-bypass, LSFG overhead drops to zero and only
        // lightweight YUV conversion remains, so scale the game's GPU load instead of total load.
        const double predicted = toBypass
            ? (busy > 0 ? gameBusy * steps_ / faster + 0.05 : 0)
            : busy * steps_ / faster;
        // At native 120 Hz a 30-frame window is only 0.25 s, so tolerate brief 1-5 frame hitches
        // steady-state and 1-3 frames during post-step-up clock ramp, while still dropping
        // sustained <=100 FPS loads within ~0.25 s.
        const int dropThreshold
            = atNative ? (faster_ && frames_ < 45 ? 4 : 6) : (faster_ && frames_ < 30 ? 2 : 4);
        const double elapsed = time - changed_;
        // Give up quickly on a higher rate that does not work out.
        if (recent >= dropThreshold && steps_ < slowest_) {
            // Only treat a drop within 10 s as a failed step-up probe; holding longer proves the
            // step-up worked and resets backoff so isolated hitches do not cascade hold_.
            if (faster_ && elapsed < 10000) {
                const double nextHold = probeAmbiguous_ ? std::max(2 * hold_, 15000.) : 2 * hold_;
                hold_ = std::min(nextHold, 60000.);
                failedTarget_ = steps_;
                failedBusy_ = probeBusy_;
                failedGameBusy_ = probeGameBusy_;
            } else {
                hold_ = 3000;
                failedTarget_ = failedBusy_ = failedGameBusy_ = 0;
            }
            faster_ = false;
            probeAmbiguous_ = false;
            double nextSteps = std::floor(steps_) + 1;
            if (observedCount_ >= observed_.size()) {
                const double consistent
                    = std::floor(*std::min_element(observed_.begin(), observed_.end()) + 0.15);
                nextSteps = std::max(nextSteps, consistent);
            }
            change(time, std::min(nextSteps, slowest_));
        } else if (steps_ > fastest_ && recent < 2) {
            // If GPU load dropped meaningfully below where the last probe to `faster` failed and
            // stayed lighter for >= 1.5 s, clear stale backoff so leaving a heavy area recovers
            // promptly without looping on CPU-bound scenes where GPU load stayed flat.
            const bool isLighter = failedTarget_ > 0 && std::abs(failedTarget_ - faster) < 0.01
                && failedBusy_ > 0 && busy > 0 && recent == 0 && frames_ >= 12
                && (toBypass
                        ? (failedGameBusy_ > 0.25 && gameBusy <= failedGameBusy_ - 0.12
                           && busy <= failedBusy_ - 0.12)
                        : (failedBusy_ > 0.30 && busy <= failedBusy_ - 0.15));
            if (isLighter) {
                if (!lighterSince_)
                    lighterSince_ = time;
                if (elapsed >= 2500 && time - lighterSince_ >= 1500) {
                    hold_ = predicted < 0.72 ? 2500 : 3000;
                    failedTarget_ = failedBusy_ = failedGameBusy_ = 0;
                    lighterSince_ = 0;
                }
            } else {
                lighterSince_ = 0;
            }

            bool ambiguous = false;
            bool canStepUp = false;
            if (predicted < 0.9) {
                const double waitMs
                    = faster_ && recent == 0 && frames_ >= 12 && predicted < 0.75 ? 1000. : hold_;
                canStepUp = elapsed > waitMs;
            } else if (toBypass && busy < 0.93 && gameBusy < 0.78) {
                // Capped 60 FPS GPUs downclock so D3DKMT reports inflated gameBusy even when a
                // game can hold native rate once boost clocks ramp up. Probe with backoff instead
                // of staying trapped at 60 FPS.
                ambiguous = true;
                canStepUp = elapsed > std::max(hold_, 4000.);
            } else if (predicted < 1.1 && elapsed > 60000) {
                ambiguous = true;
                canStepUp = true;
            }

            if (canStepUp) {
                faster_ = true;
                probeAmbiguous_ = ambiguous;
                probeBusy_ = busy;
                probeGameBusy_ = gameBusy;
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
