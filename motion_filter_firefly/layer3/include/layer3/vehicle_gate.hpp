#pragma once

#include "layer3/vehicle_motion_match.hpp"
#include "session_csv.hpp"

#include <opencv2/core.hpp>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

struct Config;
class AsyncClipWriter;
class EncodedRecorder;
namespace layer4 { class SnapshotDelivery; }

namespace layer3 {

#ifdef MOTION_LAYER3_REID
class SnapshotReId;
#endif

class VehicleGate {
  public:
    VehicleGate(const Config& cfg, EncodedRecorder& recorder, int coreIndex);
    ~VehicleGate();

    void startEvent(std::uint64_t eventId, std::int64_t startPts);
    void setSampleFps(double fps);
    void observeFrame(std::int64_t pts, const cv::Mat& y, const cv::Mat& uv,
                      const cv::Mat& validMotionMask, int validPixels);
    void stopEvent(std::uint64_t eventId, std::int64_t endPtsNs);

  private:
    struct Sample {
        std::uint64_t eventId;
        std::int64_t pts;
        cv::Mat y;
        cv::Mat uv;
        cv::Mat validMotionMask;
        int validPixels;
    };

    struct SnapshotCandidate {
        VehicleMatch match;
        std::int64_t pts;
        double score;
        cv::Mat rgb;
    };

    struct Result {
        std::uint64_t eventId;
        std::int64_t pts;
        std::optional<VehicleMatch> match;
        std::optional<SnapshotCandidate> snapshot;
        std::string error;
    };

    void applyResult();
    void decide(const char* verdict, const char* reason);
    void considerSnapshot(Result& result);
    void submitBestSnapshot() noexcept;

    EncodedRecorder& recorder_;
    std::string camera_;
    std::string session_;
    std::optional<SessionCsv> events_;
    std::unique_ptr<AsyncClipWriter> rejectedWriter_;
    std::unique_ptr<layer4::SnapshotDelivery> snapshotDelivery_;
#ifdef MOTION_LAYER3_REID
    std::unique_ptr<SnapshotReId> snapshotReId_;
#endif
    std::int64_t intervalNs_;
    std::optional<std::int64_t> lastSamplePts_;
    std::uint64_t eventId_ = 0;
    unsigned inferred_ = 0;
    bool undecided_ = false;
    bool collectingSnapshot_ = false;
    unsigned snapshotSamplesRemaining_ = 0;
    std::int64_t snapshotDeadlinePts_ = 0;
    std::optional<SnapshotCandidate> bestSnapshot_;

    std::mutex mutex_;
    std::condition_variable available_;
    std::condition_variable resultAvailable_;
    std::optional<Sample> sample_;
    std::optional<Result> result_;
    std::uint64_t inferenceEventId_ = 0;
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace layer3
