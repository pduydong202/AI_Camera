#pragma once

#include "layer3/vehicle_detection.hpp"

#include <memory>
#include <opencv2/core/mat.hpp>
#include <string>
#include <vector>

namespace layer3 {

class VehicleDetector {
  public:
    VehicleDetector(const std::string& modelPath, int coreIndex, bool allowPerson = false);
    ~VehicleDetector();

    VehicleDetector(const VehicleDetector&) = delete;
    VehicleDetector& operator=(const VehicleDetector&) = delete;

    const char* modelFamily() const noexcept;
    std::vector<VehicleDetection> detect(const cv::Mat& rgb);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace layer3
