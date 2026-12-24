#pragma once

#include "layer3/vehicle_motion_match.hpp"

#include <opencv2/imgproc.hpp>

#include <algorithm>

namespace layer3 {

inline cv::Rect vehicleDetectionRegion(const cv::Mat& validMotionMask, cv::Size frameSize) {
    const cv::Rect fullFrame(cv::Point(), frameSize);
    if (validMotionMask.empty())
        return fullFrame;

    cv::Mat labels, stats, centers;
    const int components = cv::connectedComponentsWithStats(validMotionMask, labels, stats, centers, 8);
    if (components <= 1)
        return fullFrame;

    int largest = 1;
    for (int i = 2; i < components; ++i) {
        if (stats.at<int>(i, cv::CC_STAT_AREA) > stats.at<int>(largest, cv::CC_STAT_AREA))
            largest = i;
    }
    const auto bounds = [&](int i) {
        return cv::Rect(stats.at<int>(i, cv::CC_STAT_LEFT), stats.at<int>(i, cv::CC_STAT_TOP),
                        stats.at<int>(i, cv::CC_STAT_WIDTH), stats.at<int>(i, cv::CC_STAT_HEIGHT));
    };
    const auto anchor = bounds(largest);
    constexpr int minimumSide = 224;
    // Compare with the original component, never chain through scattered noise.
    const int reach = std::max(minimumSide / 2, 3 * std::max(anchor.width, anchor.height) / 2);
    auto cluster = anchor;
    for (int i = 1; i < components; ++i) {
        if (i == largest || stats.at<int>(i, cv::CC_STAT_AREA) < minimumBoxMotionPixels)
            continue;
        const auto part = bounds(i);
        const auto span = anchor | part;
        const int gapX = std::max(0, span.width - anchor.width - part.width);
        const int gapY = std::max(0, span.height - anchor.height - part.height);
        // Aligned bumpers can be disconnected across the whole body of a car.
        const bool aligned = span.height < anchor.height + part.height &&
            span.width <= minimumSide && gapX <= 3 * std::min(anchor.width, part.width);
        if (aligned || 1LL * gapX * gapX + 1LL * gapY * gapY <= 1LL * reach * reach)
            cluster |= part;
    }
    const int extent = std::max(cluster.width, cluster.height);
    const int limit = std::min(frameSize.width, frameSize.height);
    if (extent > limit)
        return fullFrame;

    const int side = std::min(limit, std::max(minimumSide, 3 * extent));
    const int x = std::clamp(cluster.x + (cluster.width - side) / 2, 0, frameSize.width - side);
    const int y = std::clamp(cluster.y + (cluster.height - side) / 2, 0, frameSize.height - side);
    return {x, y, side, side};
}

inline std::optional<VehicleMatch> findVehicleMotionMatchInRegion(
    const cv::Mat& validMotionMask, const std::vector<VehicleDetection>& detections,
    const cv::Rect& region, bool allowPerson) {
    if (validMotionMask.empty())
        return std::nullopt;
    auto match = findVehicleMotionMatch(validMotionMask(region), detections, allowPerson);
    if (!match || region == cv::Rect(cv::Point(), validMotionMask.size()))
        return match;

    // Snapshot and Re-ID extraction use the complete analysis frame.
    match->box += region.tl();
    auto& detection = match->detection;
    detection.left = (region.x + detection.left * region.width) / validMotionMask.cols;
    detection.right = (region.x + detection.right * region.width) / validMotionMask.cols;
    detection.top = (region.y + detection.top * region.height) / validMotionMask.rows;
    detection.bottom = (region.y + detection.bottom * region.height) / validMotionMask.rows;
    return match;
}

} // namespace layer3
