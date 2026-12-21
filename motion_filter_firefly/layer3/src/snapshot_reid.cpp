#include "layer3/snapshot_reid.hpp"
#include "log_line.hpp"

#include <iostream>
#include <stdexcept>
#include <utility>

namespace layer3 {

SnapshotReId::SnapshotReId(const ReIdConfig& config, const std::string& camera, const std::string& session,
                           layer4::SnapshotDelivery& delivery)
    : engine_(config), camera_(camera), session_(session),
      delivery_(delivery), worker_(&SnapshotReId::run, this) {}

SnapshotReId::~SnapshotReId() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        closing_ = true;
    }
    available_.notify_one();
    worker_.join();
}

bool SnapshotReId::trySubmit(std::uint64_t eventId, cv::Mat&& rgb, layer4::Snapshot&& snapshot) {
    if (!engine_.accepts(snapshot.className))
        return false;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (closing_ || pending_) {
            LogLine(std::cerr) << "[L3 REID SKIP] camera=" << camera_ << " session=" << session_
                              << " event=" << eventId << " reason=" << (closing_ ? "shutdown" : "queue_full") << '\n';
            return false;
        }
        pending_ = Pending{eventId, std::move(rgb), std::move(snapshot)};
    }
    available_.notify_one();
    return true;
}

void SnapshotReId::run() {
    for (;;) {
        std::unique_lock<std::mutex> lock(mutex_);
        available_.wait(lock, [&] { return closing_ || pending_.has_value(); });
        if (!pending_) return;
        auto item = std::move(*pending_);
        pending_.reset();
        lock.unlock();

        try {
            auto observation = engine_.observe(item.rgb, item.snapshot.className, item.eventId);
            if (observation) {
                LogLine line(std::cout);
                line << "[L3 REID] camera=" << camera_ << " session=" << session_ << " event=" << item.eventId
                     << " class=" << item.snapshot.className << " model=" << observation->modelId
                     << " dimensions=" << observation->embedding.size();
                if (observation->match)
                    line << " neighbor_event=" << observation->match->eventId
                         << " cosine=" << observation->match->cosine;
                line << '\n';
                item.snapshot.reid = layer4::ReIdEmbedding{std::move(observation->modelId),
                                                           std::move(observation->embedding)};
            }
        } catch (const std::exception& e) {
            LogLine(std::cerr) << "[L3 REID ERROR] camera=" << camera_ << " session=" << session_
                              << " event=" << item.eventId << " stage=inference message=" << e.what() << '\n';
        }
        try {
            if (!delivery_.submit(item.eventId, std::move(item.snapshot)))
                throw std::runtime_error("Layer 4 did not queue the snapshot");
        } catch (const std::exception& e) {
            LogLine(std::cerr) << "[L3 SNAPSHOT ERROR] camera=" << camera_ << " session=" << session_
                              << " event=" << item.eventId << " stage=submit message=" << e.what() << '\n';
        }
    }
}

} // namespace layer3
