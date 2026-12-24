#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <opencv2/core/mat.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace layer3 {

struct ReIdConfig {
    std::string modelPath;
    std::string modelId;
    // Select person, car, or a model trained for the full vehicle domain.
    std::string targetFamily = "person";
    std::size_t capacity = 1024;
    int coreIndex = -1;
};

struct ReIdMatch {
    std::uint64_t eventId;
    float cosine;
};

struct ReIdObservation {
    std::string modelId;
    std::vector<float> embedding;
    std::optional<ReIdMatch> match;
};

// Owned by one snapshot worker. The nearest event is scoped to this camera
// session, the configured model and the same detector class.
class ReId {
  public:
    explicit ReId(const ReIdConfig& config);
    ~ReId();
    ReId(const ReId&) = delete;
    ReId& operator=(const ReId&) = delete;

    bool accepts(std::string_view label) const noexcept;
    std::optional<ReIdObservation> observe(const cv::Mat& rgbCrop, std::string_view label,
                                           std::uint64_t eventId);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace layer3
