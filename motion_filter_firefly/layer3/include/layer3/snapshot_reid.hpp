#pragma once

#include "layer3/reid.hpp"
#include "layer4/snapshot_delivery.hpp"

#include <condition_variable>
#include <mutex>
#include <thread>

namespace layer3 {

// At most one crop can wait for the Re-ID worker. The caller can send a plain
// snapshot when the worker is busy without delaying the video or detector.
class SnapshotReId {
  public:
    SnapshotReId(const ReIdConfig& config, const std::string& camera, const std::string& session,
                 layer4::SnapshotDelivery& delivery);
    ~SnapshotReId();

    bool trySubmit(std::uint64_t eventId, cv::Mat&& rgb, layer4::Snapshot&& snapshot);

  private:
    struct Pending {
        std::uint64_t eventId;
        cv::Mat rgb;
        layer4::Snapshot snapshot;
    };

    void run();

    ReId engine_;
    const std::string camera_, session_;
    layer4::SnapshotDelivery& delivery_;
    std::mutex mutex_;
    std::condition_variable available_;
    std::optional<Pending> pending_;
    bool closing_ = false;
    std::thread worker_;
};

} // namespace layer3
