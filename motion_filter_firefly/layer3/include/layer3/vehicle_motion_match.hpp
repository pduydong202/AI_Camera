#pragma once

#include "layer3/vehicle_detection.hpp"

#include <opencv2/core.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace layer3 {

inline constexpr int minimumBoxMotionPixels = 16;

struct VehicleMatch {
    VehicleDetection detection;
    cv::Rect box;
};

inline const char* vehicleClassName(int classId) {
    switch (classId) {
    case 0: return "person";
    case 1: return "bicycle";
    case 2: return "car";
    case 3: return "motorcycle";
    case 5: return "bus";
    case 7: return "truck";
    default: return nullptr;
    }
}

// Both inputs describe the same analysis frame. Detector coordinates are
// normalized to the unpadded source image and the mask marks valid foreground.
inline std::optional<VehicleMatch> findVehicleMotionMatch(
    const cv::Mat& validMotionMask, const std::vector<VehicleDetection>& vehicles,
    bool allowPerson = false) {
    if (validMotionMask.empty() || validMotionMask.type() != CV_8UC1)
        return std::nullopt;

    constexpr float minimumConfidence = 0.42F;
    constexpr double minimumMotionFraction = 0.08;
    const int width = validMotionMask.cols;
    const int height = validMotionMask.rows;
    for (const auto& vehicle : vehicles) {
        if (!vehicleClassName(vehicle.classId) || (vehicle.classId == 0 && !allowPerson) ||
            !(vehicle.confidence >= minimumConfidence && vehicle.confidence <= 1.0F) ||
            !(vehicle.left >= 0.0F && vehicle.top >= 0.0F &&
              vehicle.right <= 1.0F && vehicle.bottom <= 1.0F &&
              vehicle.left < vehicle.right && vehicle.top < vehicle.bottom))
            continue;

        const int left = static_cast<int>(std::floor(static_cast<double>(vehicle.left) * width));
        const int top = static_cast<int>(std::floor(static_cast<double>(vehicle.top) * height));
        const int right = static_cast<int>(std::ceil(static_cast<double>(vehicle.right) * width));
        const int bottom = static_cast<int>(std::ceil(static_cast<double>(vehicle.bottom) * height));
        const cv::Rect box(left, top, right - left, bottom - top);
        const auto needed = std::max(minimumBoxMotionPixels,
                                     static_cast<int>(std::ceil(minimumMotionFraction * box.area())));
        if (cv::countNonZero(validMotionMask(box)) < needed)
            continue;

        // A moving region that grazes the edge of a parked vehicle's box
        // should not be enough to approve it.
        const int insetX = box.width / 10;
        const int insetY = box.height / 10;
        const cv::Rect interior(box.x + insetX, box.y + insetY,
                                box.width - 2 * insetX, box.height - 2 * insetY);
        if (cv::countNonZero(validMotionMask(interior)) > 0)
            return VehicleMatch{vehicle, box};
    }
    return std::nullopt;
}

} // namespace layer3
