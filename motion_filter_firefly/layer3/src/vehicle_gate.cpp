#include "layer3/vehicle_gate.hpp"

#include "config.hpp"
#include "layer4/snapshot_delivery.hpp"
#include "layer4/video_delivery.hpp"
#include "log_line.hpp"
#include "recorder.hpp"

#ifdef MOTION_LAYER3_RKNN
#include "layer3/vehicle_detector.hpp"
#include "layer3/vehicle_motion_crop.hpp"
#endif
#ifdef MOTION_LAYER3_REID
#include "layer3/snapshot_reid.hpp"
#endif

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace layer3 {
namespace {

constexpr unsigned extraSnapshotSamples = 3;
constexpr std::int64_t snapshotWindowNs = 1'000'000'000;
constexpr std::size_t snapshotJpegBudget = 45000;
constexpr auto inferenceCloseWait = std::chrono::milliseconds(100); // Allow one full-frame retry.

std::vector<std::uint8_t> encodeSnapshot(const cv::Mat& rgb) {
    cv::Mat bgr;
    cv::cvtColor(rgb, bgr, cv::COLOR_RGB2BGR);
    for (int pass = 0; pass < 5; ++pass) {
        for (int quality : {88, 78, 68}) {
            std::vector<std::uint8_t> jpeg;
            if (cv::imencode(".jpg", bgr, jpeg, {cv::IMWRITE_JPEG_QUALITY, quality}) &&
                !jpeg.empty() && jpeg.size() <= snapshotJpegBudget)
                return jpeg;
        }
        if (bgr.cols < 8 || bgr.rows < 8)
            break;
        cv::Mat smaller;
        cv::resize(bgr, smaller, cv::Size(), 0.75, 0.75, cv::INTER_AREA);
        bgr = std::move(smaller);
    }
    return {};
}

} // namespace

VehicleGate::VehicleGate(const Config& cfg, EncodedRecorder& recorder, int coreIndex)
    : recorder_(recorder), camera_(cfg.recordCameraId), session_(cfg.recordSessionId) {
    setSampleFps(cfg.layer3SampleFps);
#ifndef MOTION_LAYER3_RKNN
    (void)coreIndex;
    throw std::runtime_error("Layer 3 requires a build with MOTION_LAYER3_RKNN=ON");
#else
    const bool allowPerson = cfg.layer3PersonEnabled != 0;
    const bool logSamples = cfg.layer3SaveRejected != 0;
    auto detector = std::make_unique<VehicleDetector>(cfg.layer3ModelPath, coreIndex, allowPerson);
    try {
        const auto csvLimit = std::getenv("MOTION_RUN_ID") ? SessionCsv::segmentBytes : 0U;
        events_.emplace(std::filesystem::path(cfg.outputRoot) / "layer3_events.csv",
                        "event,result,reason,inferred\n", csvLimit);
    } catch (const std::exception& e) {
        LogLine(std::cerr) << "[L3 CSV ERROR] camera=" << camera_ << " session=" << session_
                          << " stage=open message=" << e.what() << '\n';
    }
    if (cfg.layer3SnapshotEnabled && cfg.recordDestination == "http") {
        try {
            snapshotDelivery_ = std::make_unique<layer4::SnapshotDelivery>(layer4::VideoDeliveryConfig{
                cfg.recordServerUrl, cfg.recordToken, cfg.recordDeviceId, camera_, session_,
                static_cast<std::size_t>(cfg.httpBufferMaxMiB) * 1024U * 1024U, cfg.httpTimeoutSec,
                cfg.httpFragmentMs, cfg.l4StoreForwardEnabled != 0, cfg.l4SpoolRoot,
                cfg.l4SpoolMaxMiB, cfg.l4SpoolMinFreeMiB});
        } catch (const std::exception& e) {
            LogLine(std::cerr) << "[L3 SNAPSHOT ERROR] camera=" << camera_ << " session=" << session_
                              << " stage=start message=" << e.what() << '\n';
        }
    }
#ifdef MOTION_LAYER3_REID
    if (cfg.layer3ReIdEnabled && snapshotDelivery_) {
        try {
            const ReIdConfig config{cfg.layer3ReIdModelPath, cfg.layer3ReIdModelId, cfg.layer3ReIdTarget,
                                    static_cast<std::size_t>(cfg.layer3ReIdMaxEntries), coreIndex};
            snapshotReId_ = std::make_unique<SnapshotReId>(config, camera_, session_, *snapshotDelivery_);
            LogLine(std::cout) << "[L3 REID READY] camera=" << camera_ << " session=" << session_
                               << " model=" << config.modelId << " target=" << config.targetFamily << '\n';
        } catch (const std::exception& e) {
            LogLine(std::cerr) << "[L3 REID ERROR] camera=" << camera_ << " session=" << session_
                              << " stage=start message=" << e.what() << '\n';
        }
    }
#endif
    if (cfg.layer3SaveRejected) {
        auto localConfig = cfg;
        localConfig.recordDestination = "file";
        localConfig.outputRoot = (std::filesystem::path(cfg.outputRoot) / "layer3_rejected").string();
        rejectedWriter_ = std::make_unique<AsyncClipWriter>(localConfig);
        try {
            rejectedWriter_->start();
        } catch (const std::exception& e) {
            rejectedWriter_.reset();
            LogLine(std::cerr) << "[L3 REJECT SAVE ERROR] camera=" << camera_ << " session=" << session_
                              << " stage=start message=" << e.what() << '\n';
        }
    }
    LogLine(std::cout) << "[L3 NPU] camera=" << camera_ << " session=" << session_
                       << " backend=" << detector->modelFamily()
                       << " model=" << std::filesystem::path(cfg.layer3ModelPath).filename().string()
                       << " core=" << coreIndex << " sample_fps=" << cfg.layer3SampleFps
                       << " input=motion_roi\n";
    worker_ = std::thread([this, detector = std::move(detector), allowPerson, logSamples] {
        for (;;) {
            std::unique_lock<std::mutex> lock(mutex_);
            available_.wait(lock, [&] { return stopping_ || sample_.has_value(); });
            if (stopping_)
                return;
            auto sample = std::move(*sample_);
            sample_.reset();
            lock.unlock();

            Result result{sample.eventId, sample.pts, {}, {}, {}};
            cv::Mat rgb;
            try {
                cv::cvtColorTwoPlane(sample.y, sample.uv, rgb, cv::COLOR_YUV2RGB_NV12);
                if (!sample.validMotionMask.empty() &&
                    (sample.validMotionMask.size() != rgb.size() ||
                     sample.validMotionMask.type() != CV_8UC1))
                    throw std::invalid_argument("motion mask does not match the analysis frame");
                const cv::Rect fullFrame(cv::Point(), rgb.size());
                auto region = vehicleDetectionRegion(sample.validMotionMask, rgb.size());
                auto detections = detector->detect(rgb(region));
                result.match = findVehicleMotionMatchInRegion(sample.validMotionMask, detections, region, allowPerson);
                const bool retry = !result.match && region != fullFrame &&
                    sample.validPixels - cv::countNonZero(sample.validMotionMask(region)) >= minimumBoxMotionPixels;
                if (retry) {
                    region = fullFrame;
                    detections = detector->detect(rgb);
                    result.match = findVehicleMotionMatch(sample.validMotionMask, detections, allowPerson);
                }
                if (logSamples) {
                    LogLine(std::cout) << "[L3 ROI SAMPLE] camera=" << camera_ << " session=" << session_
                                      << " event=" << sample.eventId << " frame_pts_ns=" << sample.pts
                                      << " roi=" << region.x << ',' << region.y << ',' << region.width << ',' << region.height
                                      << " fallback=" << retry << " candidates=" << detections.size()
                                      << " best_confidence=" << (detections.empty() ? 0.0F : detections.front().confidence)
                                      << " matched=" << static_cast<bool>(result.match) << '\n';
                }
            } catch (const std::exception& e) {
                result.error = e.what();
            } catch (...) {
                result.error = "unknown inference error";
            }
            if (snapshotDelivery_ && result.match && sample.pts >= 0) {
                const auto& box = result.match->box;
                if (box.width >= 3 && box.height >= 3) {
                    try {
                        cv::Mat edges;
                        cv::Laplacian(sample.y(box), edges, CV_32F, 1, 1, 0,
                                      cv::BORDER_ISOLATED | cv::BORDER_REFLECT_101);
                        cv::Scalar mean, deviation;
                        cv::meanStdDev(edges, mean, deviation);
                        result.snapshot = SnapshotCandidate{*result.match, sample.pts, deviation[0] * deviation[0],
                                                           rgb(box).clone()};
                    } catch (const std::exception& e) {
                        LogLine(std::cerr) << "[L3 SNAPSHOT ERROR] camera=" << camera_ << " session=" << session_
                                          << " event=" << sample.eventId << " stage=score message=" << e.what() << '\n';
                    }
                }
            }
            lock.lock();
            result_ = std::move(result);
            lock.unlock();
            resultAvailable_.notify_one();
        }
    });
#endif
}

VehicleGate::~VehicleGate() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    available_.notify_one();
    if (worker_.joinable())
        worker_.join();
    if (rejectedWriter_) {
        rejectedWriter_->close();
        if (rejectedWriter_->hasError())
            LogLine(std::cerr) << "[L3 REJECT SAVE ERROR] camera=" << camera_ << " session=" << session_
                              << " stage=writer message=" << rejectedWriter_->errorMessage() << '\n';
    }
}

void VehicleGate::setSampleFps(double fps) {
    if (!(fps >= 2.0 && fps <= 10.0))
        throw std::invalid_argument("Layer 3 sampling rate must be in [2,10]");
    intervalNs_ = static_cast<std::int64_t>(1e9 / fps);
}

void VehicleGate::startEvent(std::uint64_t eventId, std::int64_t startPts) {
    eventId_ = eventId;
    inferred_ = 0;
    lastSamplePts_.reset();
    undecided_ = true;
    collectingSnapshot_ = false;
    bestSnapshot_.reset();
    if (!recorder_.stageEvent(eventId, startPts))
        decide("error", "capture_start");
}

void VehicleGate::applyResult() {
    std::optional<Result> result;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (result_) {
            result = std::move(result_);
            result_.reset();
            inferenceEventId_ = 0;
        }
    }
    if (!undecided_) {
        if (collectingSnapshot_ && result && result->eventId == eventId_)
            considerSnapshot(*result);
        return;
    }
    if (!recorder_.candidateHealthy(eventId_)) {
        decide("error", "capture_buffer");
        return;
    }
    if (!result || result->eventId != eventId_)
        return;
    if (!result->error.empty()) {
        LogLine(std::cerr) << "[L3 INFERENCE ERROR] camera=" << camera_
                           << " event=" << eventId_ << " message=" << result->error << '\n';
        decide("error", "npu_inference");
        return;
    }
    ++inferred_;
    if (result->match) {
        if (recorder_.approveEvent(eventId_, result->pts)) {
            const auto& match = *result->match;
            LogLine(std::cout) << "[L3 MATCH] camera=" << camera_ << " session=" << session_
                               << " event=" << eventId_ << " frame_pts_ns=" << result->pts
                               << " class=" << vehicleClassName(match.detection.classId)
                               << " confidence=" << match.detection.confidence
                               << " bbox=" << match.box.x << ',' << match.box.y
                               << ',' << match.box.width << ',' << match.box.height << '\n';
            decide("approved", "vehicle_overlaps_motion");
            if (snapshotDelivery_) {
                collectingSnapshot_ = true;
                snapshotSamplesRemaining_ = extraSnapshotSamples;
                snapshotDeadlinePts_ = std::min(result->pts, std::numeric_limits<std::int64_t>::max() -
                                               snapshotWindowNs) + snapshotWindowNs;
                considerSnapshot(*result);
            }
        } else {
            decide("error", "capture_or_l4_handoff");
        }
    }
}

void VehicleGate::observeFrame(std::int64_t pts, const cv::Mat& y, const cv::Mat& uv,
                               const cv::Mat& validMotionMask, int validPixels) {
    applyResult();
    if (!undecided_ && !collectingSnapshot_)
        return;
    const bool finishSnapshot = collectingSnapshot_ &&
        (snapshotSamplesRemaining_ == 0 || pts > snapshotDeadlinePts_);
    const bool tooSoon = lastSamplePts_ && pts - *lastSamplePts_ < intervalNs_;
    if (!finishSnapshot && (tooSoon || validPixels < minimumBoxMotionPixels))
        return;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (inferenceEventId_ != 0)
            return;
        if (!finishSnapshot) {
            sample_ = Sample{eventId_, pts, y.clone(), uv.clone(), validMotionMask.clone(), validPixels};
            inferenceEventId_ = eventId_;
        }
    }
    if (finishSnapshot) {
        submitBestSnapshot();
        return;
    }
    if (collectingSnapshot_)
        --snapshotSamplesRemaining_;
    lastSamplePts_ = pts;
    available_.notify_one();
}

void VehicleGate::stopEvent(std::uint64_t eventId, std::int64_t endPtsNs) {
    if (eventId != eventId_)
        return;
    bool inferenceTimedOut = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (inferenceEventId_ == eventId) {
            inferenceTimedOut = !resultAvailable_.wait_for(lock, inferenceCloseWait, [this] {
                return result_.has_value();
            });
        }
    }
    if (inferenceTimedOut) {
        // A later result still owns the worker slot and is retired by event ID.
        LogLine(std::cerr) << "[L3 INFERENCE TIMEOUT] camera=" << camera_ << " session=" << session_
                          << " event=" << eventId_ << " wait_ms=" << inferenceCloseWait.count() << '\n';
    } else {
        applyResult();
    }
    if (undecided_) {
        if (rejectedWriter_ && !recorder_.saveRejectedEvent(eventId, endPtsNs, *rejectedWriter_))
            LogLine(std::cerr) << "[L3 REJECT SAVE ERROR] camera=" << camera_ << " session=" << session_
                              << " event=" << eventId << " stage=queue\n";
        if (inferenceTimedOut) {
            decide("insufficient", "inference_timeout");
        } else if (inferred_ >= 3) {
            decide("rejected", "no_vehicle_motion_overlap");
        } else {
            decide("insufficient", "too_few_inferences");
        }
    }
    recorder_.stopEvent(eventId);
    submitBestSnapshot();
    eventId_ = 0;
}

void VehicleGate::considerSnapshot(Result& result) {
    if (!result.snapshot)
        return;
    const auto& candidate = *result.snapshot;
    if (!bestSnapshot_ || candidate.score > bestSnapshot_->score ||
        (candidate.score == bestSnapshot_->score &&
         candidate.match.detection.confidence > bestSnapshot_->match.detection.confidence))
        bestSnapshot_ = std::move(result.snapshot);
}

void VehicleGate::submitBestSnapshot() noexcept {
    collectingSnapshot_ = false;
    auto candidate = std::exchange(bestSnapshot_, std::nullopt);
    if (!candidate)
        return;
    try {
        auto jpeg = encodeSnapshot(candidate->rgb);
        if (jpeg.empty())
            throw std::runtime_error("JPEG exceeds snapshot budget");
        const auto& match = candidate->match;
        layer4::Snapshot snapshot{static_cast<std::uint64_t>(candidate->pts),
                                  vehicleClassName(match.detection.classId),
                                  match.detection.confidence, candidate->score,
                                  match.box.x, match.box.y, match.box.width, match.box.height,
                                  std::move(jpeg)};
#ifdef MOTION_LAYER3_REID
        if (snapshotReId_ && snapshotReId_->trySubmit(eventId_, std::move(candidate->rgb), std::move(snapshot)))
            return;
#endif
        if (!snapshotDelivery_->submit(eventId_, std::move(snapshot)))
            throw std::runtime_error("Layer 4 did not queue the snapshot");
    } catch (const std::exception& e) {
        LogLine(std::cerr) << "[L3 SNAPSHOT ERROR] camera=" << camera_ << " session=" << session_
                          << " event=" << eventId_ << " stage=submit message=" << e.what() << '\n';
    }
}

void VehicleGate::decide(const char* verdict, const char* reason) {
    recorder_.discardEvent(eventId_);
    undecided_ = false;
    LogLine(std::cout) << "[L3 DECISION] camera=" << camera_ << " session=" << session_
                       << " event=" << eventId_ << " result=" << verdict << " reason=" << reason
                       << " inferred=" << inferred_ << '\n';
    if (!events_)
        return;
    try {
        events_->append(std::to_string(eventId_) + ',' + verdict + ',' + reason + ',' +
                            std::to_string(inferred_) + '\n', true);
    } catch (const std::exception& e) {
        events_.reset();
        LogLine(std::cerr) << "[L3 CSV ERROR] camera=" << camera_ << " session=" << session_
                          << " stage=append message=" << e.what() << '\n';
    }
}

} // namespace layer3
