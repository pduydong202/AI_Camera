#pragma once

#include <chrono>
#include <filesystem>
#include <iosfwd>
#include <optional>

struct Config;

namespace layer0 {

struct Rates {
    double analysisFps;
    double layer3Fps;
};

Rates ratesFor(const Config& cfg, int cutPct);

// Owned by the RTSP bus thread. Only the resulting percentage crosses threads.
class ResourceGovernor {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds interval{500};

    ResourceGovernor(const Config& cfg, std::ostream& log,
                     std::filesystem::path thermalRoot = "/sys/class/thermal",
                     std::filesystem::path meminfo = "/proc/meminfo");

    // Returns the next monotonic deadline, including when called early.
    Clock::time_point poll(Clock::time_point now);
    int cutPct() const { return cutPct_; }

  private:
    struct Pressure {
        explicit Pressure(int maxCutPct) : maxCut(maxCutPct) {}
        void update(std::optional<double> value, double limit, Clock::time_point now);
        const int maxCut;
        bool available = false;
        double mean = 0;
        double cusum = 0;
        double integral = 0;
        std::optional<Clock::time_point> recoverAt;
        int cut = 0;
    };

    std::optional<double> readSoc();
    const Config& cfg_;
    std::ostream& log_;
    std::filesystem::path thermalRoot_, meminfo_, socPath_;
    Clock::time_point nextSample_ = Clock::time_point::min();
    Clock::time_point nextTrim_ = Clock::time_point::min();
    // Lowering FPS saves power but does not resize models or recording buffers.
    // At the default 20/5 FPS, RAM pressure alone should retain 12/3 FPS.
    Pressure soc_{75}, ram_{40};
    int cutPct_ = 0;
};

} // namespace layer0
