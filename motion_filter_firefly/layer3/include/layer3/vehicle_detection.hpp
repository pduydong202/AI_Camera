#pragma once

#include <algorithm>
#include <cmath>

namespace layer3 {

// Limit only class probabilities. DFL logits and coordinates have other ranges.
inline float detectionConfidence(float score) {
    return std::isfinite(score) ? std::clamp(score, 0.0F, 1.0F) : 0.0F;
}

struct VehicleDetection {
    int classId;
    float confidence;
    float left, top, right, bottom;
};

} // namespace layer3
