#pragma once

#include "layer4/video_delivery.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace layer4 {

struct ReIdEmbedding {
    std::string modelId;
    std::vector<float> values;
};

struct Snapshot {
    std::uint64_t framePtsNs = 0;
    std::string className;
    double confidence = 0.0;
    double laplacianScore = 0.0;
    int x = 0, y = 0, width = 0, height = 0;
    std::vector<std::uint8_t> jpeg;
    std::optional<ReIdEmbedding> reid = std::nullopt;
};

// A bounded queue per camera session keeps snapshot failures and network delays
// independent of both inference and the live video upload.
class SnapshotDelivery {
  public:
    explicit SnapshotDelivery(const VideoDeliveryConfig& config);
    ~SnapshotDelivery();
    SnapshotDelivery(const SnapshotDelivery&) = delete;
    SnapshotDelivery& operator=(const SnapshotDelivery&) = delete;

    bool submit(std::uint64_t eventId, Snapshot snapshot);

  private:
    using Clock = std::chrono::steady_clock;

    struct Pending {
        std::uint64_t eventId;
        Snapshot snapshot;
    };

    void run();
    void upload(const Pending& item);
    void log(const Pending& item, const char* status, const std::string& detail) const;

    const VideoDeliveryConfig config_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Pending> queue_;
    bool closing_ = false;
    std::atomic<Clock::time_point> drainDeadline_{Clock::time_point::max()};
    std::thread worker_;
};

} // namespace layer4
