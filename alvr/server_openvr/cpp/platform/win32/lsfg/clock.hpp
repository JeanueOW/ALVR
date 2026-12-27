#pragma once
#include <algorithm>
#include <array>
#include <windows.h>
namespace lsfg {
struct Handle {
    HANDLE value = nullptr;
    explicit Handle(HANDLE h = nullptr) noexcept
        : value(h) { }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    void reset(HANDLE h = nullptr) noexcept {
        if (value)
            CloseHandle(value);
        value = h;
    }
};
struct Event : Handle {
    explicit Event(bool manual = false) noexcept
        : Handle(CreateEventW(nullptr, manual, FALSE, nullptr)) { }
    void set() const noexcept { SetEvent(value); }
};
inline auto ticks() noexcept {
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}
inline double frequency() noexcept {
    static const double hz = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart);
    }();
    return hz;
}
inline double now() noexcept { return ticks() * 1000.0 / frequency(); }
struct Timer : Handle {
    Timer() noexcept
        : Handle(CreateWaitableTimerExW(
              nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS
          )) { }
    bool arm(double ms) const noexcept {
        LARGE_INTEGER wait;
        wait.QuadPart = -std::max<LONGLONG>(1, LONGLONG(ms * 10000));
        return value && SetWaitableTimer(value, &wait, 0, nullptr, nullptr, FALSE);
    }
};
// How long the last 16 runs of a step took.
class Cost {
    std::array<double, 16> samples_ { };
    unsigned count_ { };

public:
    explicit operator bool() const noexcept { return count_ != 0; }
    void add(double ms) noexcept { samples_[count_++ % samples_.size()] = ms; }
    // Ignore a single outlier, including a slow first frame while the GPU is waking up.
    double most() const noexcept {
        if (count_ < 2)
            return samples_[0];
        auto sorted = samples_;
        auto end = sorted.begin() + std::min(count_, unsigned(sorted.size()));
        std::nth_element(sorted.begin(), end - 2, end);
        return *(end - 2);
    }
    double least() const noexcept {
        const auto end = samples_.begin() + std::min(count_, unsigned(samples_.size()));
        return count_ ? *std::min_element(samples_.begin(), end) : 0;
    }
};
} // namespace lsfg
