#pragma once

#include "layer4/video_delivery.hpp"
#include <map>

namespace layer4 {

using SnapshotHeaders = std::map<std::string, std::string>;

// Single producer (the appsink callback or snapshot worker). A video may only
// be published once EOS has arrived and the pipeline has stopped.
class SpoolJob {
  public:
    SpoolJob(const VideoDeliveryConfig& config, std::uint64_t eventId, bool snapshot);
    ~SpoolJob();
    bool push(const std::uint8_t* data, std::size_t size) noexcept;
    bool failed() const { return failure_.load() != nullptr; }
    const char* error() const { const auto* e = failure_.load(); return e ? e : ""; }
    std::uint64_t publish(const SnapshotHeaders& headers = {});

  private:
    struct State;
    std::unique_ptr<State> state_;
    std::atomic<const char*> failure_{nullptr};
};

} // namespace layer4
