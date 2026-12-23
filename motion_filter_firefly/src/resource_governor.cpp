#include "resource_governor.hpp"
#include "config.hpp"
#include "log_line.hpp"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace layer0 {
namespace {
namespace fs = std::filesystem;

std::optional<double> readRam(const fs::path& path) {
    std::ifstream input(path);
    std::string line;
    long long total = -1, available = -1;
    while (std::getline(input, line)) {
        if (line.rfind("MemTotal:", 0) != 0 && line.rfind("MemAvailable:", 0) != 0)
            continue;
        std::istringstream row(line);
        std::string key, unit, extra;
        long long kb;
        if (!(row >> key >> kb >> unit) || unit != "kB" || kb < 0 || (row >> extra))
            return {};
        if (key == "MemTotal:") total = kb;
        if (key == "MemAvailable:") available = kb;
        if (total > 0 && available >= 0 && available <= total)
            return 100.0 * (total - available) / total;
    }
    return {};
}

// Use the SoC sensor by name. Zone numbering and the presence of other
// sensors (e.g. GPU or NPU) can vary between kernel builds.
fs::path findSoc(const fs::path& root) {
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& zone = it->path();
        if (zone.filename().string().rfind("thermal_zone", 0) != 0)
            continue;
        std::string type;
        std::ifstream(zone / "type") >> type;
        if (type == "soc-thermal" || type == "soc_thermal")
            return zone / "temp";
    }
    return {};
}
} // namespace

ResourceGovernor::ResourceGovernor(const Config& cfg, std::ostream& log,
                                   fs::path thermalRoot, fs::path meminfo)
    : cfg_(cfg), log_(log), thermalRoot_(std::move(thermalRoot)), meminfo_(std::move(meminfo)) {}

std::optional<double> ResourceGovernor::readSoc() {
    if (socPath_.empty())
        socPath_ = findSoc(thermalRoot_);
    if (socPath_.empty())
        return {};
    std::ifstream input(socPath_);
    int milliC;
    std::string extra;
    if (!(input >> milliC) || milliC < -40000 || milliC > 150000 || (input >> extra)) {
        socPath_.clear();
        return {};
    }
    return milliC / 1000.0;
}

void ResourceGovernor::Pressure::update(std::optional<double> value, double limit,
                                        Clock::time_point now) {
    if (!value) {
        // A missing sample is neither a cold board nor free RAM. Hold this
        // channel's last limit and let the other channel continue independently.
        available = false;
        recoverAt.reset();
        return;
    }
    const double previous = available ? mean : *value;
    available = true;
    mean = previous + 0.25 * (*value - previous);
    const double error = mean - limit;
    // One-sided CUSUM. Four accumulated degree-samples (or percentage-point
    // samples) above the noise allowance add a sustained-load penalty.
    cusum = std::clamp(cusum + error - 0.1, 0.0, 4.0);
    constexpr double dt = std::chrono::duration<double>(interval).count();
    // Unwind inside the hysteresis band without raising FPS early. Stop
    // accumulating positive error once this channel has exhausted its budget.
    if (error < 0.0 || (*value > limit && cut < maxCut))
        integral = std::clamp(integral + error * dt, 0.0, 25.0);
    if (*value > limit) {
        recoverAt.reset();
        const double derivative = (mean - previous) / dt;
        const double pid = 5.0 * error + 0.8 * integral + derivative;
        // Respond to a raw crossing even if the EWMA is still below the limit.
        // Quantize changes to five percentage points per channel.
        const double demand = 10.0 + std::max(0.0, pid) + (cusum >= 4.0 ? 10.0 : 0.0);
        cut = std::clamp(5 * static_cast<int>(demand / 5.0), cut, maxCut);
    } else if (*value <= limit - 3.0 && error <= -3.0 && cut > 0) {
        // Require three seconds of headroom, then restore five points per second.
        if (!recoverAt)
            recoverAt = now + std::chrono::seconds(3);
        if (now >= *recoverAt) {
            cut -= 5;
            recoverAt = now + std::chrono::seconds(1);
            integral = 0;
        }
    } else {
        recoverAt.reset();
    }
}

Rates ratesFor(const Config& cfg, int cutPct) {
    const double scale = 1.0 - cutPct / 100.0;
    // Diagnostic video and L2 capture have a single fixed FPS in their headers.
    const bool adaptive = cfg.analysisSamplingEnabled && !cfg.validationEnabled && !cfg.l2CaptureEnabled;
    const double analysis = adaptive
        ? std::max(std::min(2.0, cfg.analysisTargetFps), cfg.analysisTargetFps * scale)
        : cfg.analysisTargetFps;
    const double layer3 = cfg.layer3VehicleEnabled
        ? std::min(analysis, std::max(2.0, cfg.layer3SampleFps * scale)) : 0.0;
    return {analysis, layer3};
}

ResourceGovernor::Clock::time_point ResourceGovernor::poll(Clock::time_point now) {
    if (now < nextSample_)
        return nextSample_;
    const bool first = nextSample_ == Clock::time_point::min();
    // Preserve cadence without replaying missed samples after a stall.
    if (first || now - nextSample_ >= interval) {
        nextSample_ = now + interval;
        soc_.recoverAt.reset();
        ram_.recoverAt.reset();
    } else {
        nextSample_ += interval;
    }
    const auto soc = readSoc();
    const auto ram = readRam(meminfo_);
    const bool availabilityChanged = soc_.available != soc.has_value() || ram_.available != ram.has_value();
    const int previousSocCut = soc_.cut, previousRamCut = ram_.cut;
    // Time recovery against scheduled ticks. A few microseconds of wake-up
    // jitter must not postpone each one-second step by another full tick.
    const auto tick = nextSample_ - interval;
    soc_.update(soc, cfg_.governorSocLimitC, tick);
    ram_.update(ram, cfg_.governorRamLimitPct, tick);
    const int cut = std::max(soc_.cut, ram_.cut);
    const bool trim = ram && *ram > cfg_.governorRamLimitPct && now >= nextTrim_;
    if (first || availabilityChanged || soc_.cut != previousSocCut || ram_.cut != previousRamCut || trim) {
        const char* trimResult = "none";
        if (trim) {
            nextTrim_ = now + std::chrono::seconds(30);
            // Only release unused pages in this process. Never flush the
            // recorder's pre-roll or the host's filesystem cache.
#ifdef __GLIBC__
            trimResult = malloc_trim(0) ? "released" : "unchanged";
#else
            trimResult = "unsupported";
#endif
        }
        const auto rates = ratesFor(cfg_, cut);
        const double missing = std::numeric_limits<double>::quiet_NaN();
        LogLine(log_) << "[GOVERNOR] camera=" << cfg_.recordCameraId
                      << " monotonic_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                             now.time_since_epoch()).count()
                      << std::fixed << std::setprecision(2)
                      << " soc_c=" << soc.value_or(missing) << " ram_pct=" << ram.value_or(missing)
                      << " soc_cut_pct=" << soc_.cut << " ram_cut_pct=" << ram_.cut
                      << " cut_pct=" << cut << " analysis_target_fps=" << rates.analysisFps
                      << " layer3_sample_fps=" << rates.layer3Fps << " trim=" << trimResult << '\n';
    }
    cutPct_ = cut;
    return nextSample_;
}
} // namespace layer0
