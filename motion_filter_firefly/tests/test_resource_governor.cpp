#include "config.hpp"
#include "resource_governor.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace {
using namespace std::chrono_literals;
using layer0::ResourceGovernor;
namespace fs = std::filesystem;

void require(bool ok, const char* reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

void testChannelLimits(const fs::path& root) {
    Config cfg{};
    cfg.analysisTargetFps = 20;
    cfg.layer3VehicleEnabled = 1;
    const auto zone = root / "thermal_zone1";
    fs::create_directories(zone);
    std::ofstream(zone / "type") << "soc_thermal\n";
    std::ostringstream log;
    ResourceGovernor governor(cfg, log, root, root / "meminfo");
    ResourceGovernor::Clock::time_point now{};
    auto run = [&](int socC, int usedPermille, int samples) {
        std::ofstream(zone / "temp") << socC * 1000 << '\n';
        std::ofstream(root / "meminfo") << "MemTotal: 1000 kB\nMemAvailable: "
                                         << 1000 - usedPermille << " kB\n";
        while (samples-- > 0) {
            governor.poll(now);
            now += 500ms;
        }
        return governor.cutPct();
    };
    require(run(50, 990, 10) == 40, "RAM spike bypassed the memory ceiling");
    for (int used : {870, 860, 855}) {
        const auto rates = layer0::ratesFor(cfg, run(50, used, 180));
        require(rates.analysisFps == 12 && rates.layer3Fps == 3,
                "background RAM pinned cameras to the thermal floor");
    }
    require(run(99, 860, 20) == 75, "memory ceiling masked thermal pressure");
    require(log.str().find("soc_cut_pct=75 ram_cut_pct=40 cut_pct=75") != std::string::npos,
            "log did not distinguish simultaneous pressure");
    require(run(50, 860, 55) == 40, "cooling bypassed the independent RAM limit");
    require(run(50, 600, 30) == 0, "memory channel failed to recover");

    // Build integral error, then hold inside the recovery band. A new
    // positive step must not include the old integral in its PID demand.
    ResourceGovernor warm(cfg, log, root, root / "meminfo");
    std::ofstream(zone / "temp") << "76000\n";
    for (int i = 0; i < 60; ++i)
        now = warm.poll(now);
    require(warm.cutPct() == 45, "expected sustained thermal integral");
    std::ofstream(zone / "temp") << "74000\n";
    for (int i = 0; i < 80; ++i)
        now = warm.poll(now);
    require(warm.cutPct() == 45, "integral decay must not release FPS inside hysteresis");
    std::ofstream(zone / "temp") << "90000\n";
    warm.poll(now);
    require(warm.cutPct() == 45, "stale integral amplified the next temperature step");
}

void testFeedback(const fs::path& root) {
    Config cfg{};
    cfg.analysisTargetFps = 20;
    cfg.layer3VehicleEnabled = 1;
    cfg.layer3SampleFps = 5;
    const auto temp = root / "thermal_zone4" / "temp";
    const auto mem = root / "meminfo";
    std::ostringstream log;
    ResourceGovernor governor(cfg, log, root, mem);
    ResourceGovernor::Clock::time_point now{};
    require(governor.poll(now) == now + 500ms && governor.cutPct() == 0 &&
                log.str().find("soc_c=nan ram_pct=nan") != std::string::npos,
            "missing metrics were treated as zero or as pressure");
    fs::create_directories(root / "thermal_zone0");
    fs::create_directories(temp.parent_path());
    std::ofstream(root / "thermal_zone0" / "type") << "gpu-thermal\n";
    std::ofstream(root / "thermal_zone0" / "temp") << "99000\n";
    std::ofstream(temp.parent_path() / "type") << "soc-thermal\n";
    std::ofstream(temp) << "75000\n";
    std::ofstream(mem) << "MemTotal: 10000 kB\nMemFree: 10 kB\nMemAvailable: 1500 kB\n";
    auto step = [&] {
        now += 500ms;
        require(governor.poll(now) == now + 500ms, "poll cadence drifted");
        return governor.cutPct();
    };
    require(step() == 0 && log.str().find("soc_c=75.00 ram_pct=85.00") != std::string::npos,
            "wrong sensor, RAM formula or threshold equality");
    std::ofstream(temp) << "76000\n";
    require(governor.poll(now + 499ms) == now + 500ms && governor.cutPct() == 0,
            "sampled early");
    const int first = step();
    require(first == 10, "raw threshold crossing did not cut immediately");
    for (int i = 0; i < 10; ++i)
        step();
    require(governor.cutPct() >= first + 10 && governor.cutPct() < 75,
            "sustained mild overload was not distinguished from a single peak");
    std::ofstream(temp) << "100000\n";
    for (int i = 0; i < 20; ++i)
        step();
    const auto rates = layer0::ratesFor(cfg, governor.cutPct());
    require(governor.cutPct() == 75 && rates.analysisFps == 5 && rates.layer3Fps == 2,
            "saturation or Layer 3 floor incorrect");
    require(log.str().find("trim=released") == std::string::npos &&
            log.str().find("trim=unchanged") == std::string::npos, "thermal-only trim");
    std::ofstream(temp) << "broken\n";
    std::ofstream(mem) << "MemTotal: 100 kB\nMemAvailable: 120 kB\n";
    for (int i = 0; i < 12; ++i)
        require(step() == 75, "missing measurements were interpreted as recovery");
    std::ofstream(temp) << "74000\n";
    for (int i = 0; i < 16; ++i)
        require(step() == 75, "recovery band ignored");
    std::ofstream(temp) << "60000\n";
    for (int i = 0; i < 6; ++i)
        require(step() == 75, "recovered without stable headroom");
    for (int i = 0; i < 50; ++i) {
        const auto before = governor.cutPct();
        const int after = step();
        require(after <= before && before - after <= 5, "unbounded recovery");
    }
    require(governor.cutPct() == 0, "healthy SoC did not recover while RAM was missing");

    std::ofstream(temp) << "999999\n";
    std::ofstream(mem) << "MemAvailable: 14 kB\nMemTotal: 100 kB\n";
    require(step() > 0, "RAM alone did not throttle");
    auto trims = [&] {
        std::istringstream lines(log.str());
        int count = 0;
        for (std::string line; std::getline(lines, line);)
            if (line.find("trim=") != std::string::npos && line.find("trim=none") == std::string::npos)
                ++count;
        return count;
    };
    require(trims() == 1, "first trim missing");
    for (int i = 0; i < 59; ++i)
        step();
    require(trims() == 1, "allocator trim cooldown ignored");
    step();
    require(trims() == 2, "persistent RAM pressure did not retry trim");
    std::ofstream(mem) << "MemTotal: 100 kB\nMemAvailable: 60 kB\n";
    now += 20s;
    require(governor.poll(now) == now + 500ms && governor.cutPct() > 0,
            "missed ticks replayed after a stall");
    for (int i = 0; i < 50; ++i)
        step();
    require(governor.cutPct() == 0 && layer0::ratesFor(cfg, 0).layer3Fps == 5,
            "failed to return to configured ceiling");

    // The second wake-up in each pair is slightly earlier relative to its
    // deadline. Recovery should still advance on every other scheduled tick.
    std::ofstream(temp) << "99000\n";
    require(step() == 75, "missing thermal overload on sensor return");
    std::ofstream(temp) << "invalid\n";
    step();
    std::ofstream(temp) << "55000\n";
    for (int i = 0; i <= 34; ++i) {
        now += 500ms;
        governor.poll(now + (40 - i) * 10us);
        const int expected = i < 6 ? 75 : 70 - 5 * ((i - 6) / 2);
        require(governor.cutPct() == expected, "scheduler jitter delayed recovery");
    }

    cfg.analysisTargetFps = 3;
    cfg.layer3SampleFps = 3;
    const auto slow = layer0::ratesFor(cfg, 75);
    require(slow.layer3Fps == 2 && slow.analysisFps == 2, "AI faster than analysis");
    cfg.layer3VehicleEnabled = 0;
    cfg.analysisTargetFps = 1;
    const auto low = layer0::ratesFor(cfg, 75);
    require(low.analysisFps == 1 && low.layer3Fps == 0, "low configured ceiling exceeded");
    cfg.analysisTargetFps = 20;
    cfg.analysisSamplingEnabled = 0;
    require(layer0::ratesFor(cfg, 75).analysisFps == 20, "explicit sampler opt-out ignored");
    cfg.analysisSamplingEnabled = 1;
    cfg.l2CaptureEnabled = 1;
    require(layer0::ratesFor(cfg, 75).analysisFps == 20, "fixed-rate capture changed");
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "Expected a temporary directory");
        testFeedback(argv[1]);
        testChannelLimits(fs::path(argv[1]) / "channels");
        std::cout << "PASS: 500 ms governor, sensor faults, pressure, trim cooldown and recovery\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
