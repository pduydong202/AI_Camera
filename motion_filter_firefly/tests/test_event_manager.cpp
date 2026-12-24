#include "config.hpp"
#include "event_manager.hpp"

#include <iostream>
#include <stdexcept>

namespace {
constexpr std::int64_t ms = 1000000;

void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

void verify(const std::optional<EventSignal>& signal, EventSignal::Type type, std::uint64_t id,
            std::int64_t pts) {
    require(signal && signal->type == type && signal->eventId == id && signal->ptsNs == pts,
            "unexpected event type, ID or PTS");
}
}

int main() {
    try {
        Config cfg{};
        cfg.analysisTargetFps = 20.0;
        cfg.eventPostSec = 0.2;

        EventManager events(cfg, 25.0);
        require(!events.process(true, 100 * ms, 40 * ms), "a single frame opened an event");
        require(!events.process(false, 140 * ms, 40 * ms), "a quiet frame opened an event");
        require(!events.process(true, 300 * ms, 40 * ms), "two separated pulses were joined");
        require(!events.process(false, 340 * ms, 40 * ms), "a quiet frame opened an event");
        verify(events.process(true, 460 * ms, 40 * ms), EventSignal::Type::Start, 1, 300 * ms);
        require(!events.process(false, 590 * ms, 40 * ms), "event closed before post-roll elapsed");
        require(!events.process(true, 640 * ms, 40 * ms), "active event started again");
        require(!events.process(false, 800 * ms, 40 * ms), "active motion did not extend post-roll");
        verify(events.process(false, 840 * ms, 40 * ms), EventSignal::Type::Stop, 1, 880 * ms);

        require(!events.process(true, 900 * ms, 40 * ms), "a pulse after close opened an event");
        require(!events.finish(940 * ms), "finish promoted an unconfirmed pulse");
        require(events.eventCount() == 1, "pulse altered the event count");
        require(!events.process(true, 980 * ms, 40 * ms), "finish retained a pending frame");
        require(!events.process(true, 980 * ms, 40 * ms), "duplicate PTS counted as another frame");
        verify(events.process(true, 1020 * ms, 40 * ms), EventSignal::Type::Start, 2, 980 * ms);
        verify(events.finish(1060 * ms), EventSignal::Type::Stop, 2, 1060 * ms);

        EventManager slowSource(cfg, 5.0);
        require(!slowSource.process(true, 0, 200 * ms), "slow source opened on one frame");
        verify(slowSource.process(true, 200 * ms, 200 * ms), EventSignal::Type::Start, 1, 0);
        EventManager adaptive(cfg, 25.0);
        require(!adaptive.process(true, 0, 40 * ms), "one pulse opened an event");
        adaptive.setAnalysisFps(5.0);
        verify(adaptive.process(true, 200 * ms, 40 * ms), EventSignal::Type::Start, 1, 0);
        adaptive.setAnalysisFps(20.0);
        verify(adaptive.process(false, 400 * ms, 40 * ms), EventSignal::Type::Stop, 1, 440 * ms);
        require(!adaptive.process(true, 500 * ms, 40 * ms) &&
                !adaptive.process(true, 700 * ms, 40 * ms), "restored window retained slow rate");
        std::cout << "PASS: single-frame pulses, timestamp window, pre/post-roll and slow source\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
