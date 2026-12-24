#pragma once
#include <cstdint>
#include <optional>

struct EventSignal {
    enum class Type { Start, Stop };
    Type type;
    std::uint64_t eventId;
    std::int64_t ptsNs;
};

class EventManager {
  public:
    template <typename Settings>
    explicit EventManager(const Settings& cfg, double sourceFps = 0.0)
        : EventManager(cfg.eventPostSec, cfg.analysisTargetFps, sourceFps) {}

    void setAnalysisFps(double fps);
    std::optional<EventSignal> process(bool motion, std::int64_t ptsNs, std::int64_t durationNs);
    std::optional<EventSignal> finish(std::int64_t lastEndPtsNs);

    int eventCount() const {
        return eventCount_;
    }

  private:
    EventManager(double postSec, double analysisTargetFps, double sourceFps);

    std::int64_t postNs_ = 0;
    std::int64_t confirmationWindowNs_ = 0;
    std::optional<std::int64_t> pendingStart_;
    bool active_ = false;
    std::uint64_t activeId_ = 0;
    std::int64_t lastMotionEnd_ = 0;
    std::uint64_t nextId_ = 1;
    int eventCount_ = 0;
};
