#include "event_manager.hpp"
#include <algorithm>
#include <cmath>

namespace {
constexpr double nsPerSecond = 1e9;
constexpr double confirmationPeriods = 3.2;
}

EventManager::EventManager(double postSec, double analysisTargetFps, double sourceFps)
    : postNs_(std::max<std::int64_t>(
          0, static_cast<std::int64_t>(std::llround(postSec * nsPerSecond)))) {
    setAnalysisFps(sourceFps > 0.0 ? std::min(sourceFps, analysisTargetFps) : analysisTargetFps);
}

void EventManager::setAnalysisFps(double analysisFps) {
    confirmationWindowNs_ = std::llround(confirmationPeriods * nsPerSecond /
                                         std::max(0.1, analysisFps));
}

std::optional<EventSignal> EventManager::process(bool motion, std::int64_t pts, std::int64_t dur) {
    const auto end = pts + std::max<std::int64_t>(0, dur);
    if (!active_) {
        if (!motion)
            return std::nullopt;
        if (!pendingStart_ || pts <= *pendingStart_ ||
            pts - *pendingStart_ > confirmationWindowNs_) {
            pendingStart_ = pts;
            return std::nullopt;
        }
        const auto start = *pendingStart_;
        pendingStart_.reset();
        active_ = true;
        activeId_ = nextId_++;
        lastMotionEnd_ = end;
        return EventSignal{EventSignal::Type::Start, activeId_, start};
    }
    if (motion) {
        lastMotionEnd_ = std::max(lastMotionEnd_, end);
        return std::nullopt;
    }
    if (end - lastMotionEnd_ >= postNs_) {
        active_ = false;
        ++eventCount_;
        return EventSignal{EventSignal::Type::Stop, activeId_, end};
    }
    return std::nullopt;
}

std::optional<EventSignal> EventManager::finish(std::int64_t end) {
    pendingStart_.reset();
    if (!active_)
        return std::nullopt;
    active_ = false;
    ++eventCount_;
    return EventSignal{EventSignal::Type::Stop, activeId_, end};
}
