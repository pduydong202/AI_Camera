#include "layer4/video_delivery.hpp"
#include "http_transport.hpp"
#include "http_upload.hpp"
#include "spool.hpp"
#include "log_line.hpp"

#include <gst/app/gstappsink.h>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace layer4 {
namespace {

template <class Sink>
GstFlowReturn uploadSample(GstAppSink* sink, gpointer upload) {
    GstSample* sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_ERROR;
    GstBuffer* buffer = gst_sample_get_buffer(sample);
    GstMapInfo map{};
    bool accepted = buffer && gst_buffer_map(buffer, &map, GST_MAP_READ);
    if (accepted) {
        accepted = static_cast<Sink*>(upload)->push(map.data, map.size);
        gst_buffer_unmap(buffer, &map);
    }
    gst_sample_unref(sample);
    return accepted ? GST_FLOW_OK : GST_FLOW_ERROR;
}

} // namespace

VideoDelivery::VideoDelivery(VideoDeliveryConfig config) : config_(std::move(config)) {}
VideoDelivery::~VideoDelivery() = default;

std::string VideoDelivery::muxerAndSink() const {
    // Match the receiver's microsecond track resolution for distinct close PTS.
    return "! mp4mux trak-timescale=1000000 fragment-duration=" + std::to_string(config_.fragmentMs) +
           " streamable=true ! appsink name=upload_sink emit-signals=true sync=false "
           "max-buffers=1 drop=false wait-on-eos=false";
}

void VideoDelivery::startUpload(GstElement* pipeline, std::uint64_t eventId) {
    const auto url = eventUploadUrl(config_, eventId, ".mp4");
    const std::unique_ptr<GstElement, decltype(&gst_object_unref)> sink(
        gst_bin_get_by_name(GST_BIN(pipeline), "upload_sink"), gst_object_unref);
    if (!sink) throw std::runtime_error("L4 upload sink not found");
    if (config_.storeForwardEnabled) {
        spool_ = std::make_unique<SpoolJob>(config_, eventId, false);
        g_signal_connect(sink.get(), "new-sample", G_CALLBACK(uploadSample<SpoolJob>), spool_.get());
        return;
    }
    upload_ = std::make_unique<HttpUpload>(url, config_.token, config_.bufferMaxBytes, config_.timeoutSec);
    g_signal_connect(sink.get(), "new-sample", G_CALLBACK(uploadSample<HttpUpload>), upload_.get());
}

bool VideoDelivery::uploadFailed() const { return spool_ ? spool_->failed() : upload_->failed(); }
std::string VideoDelivery::uploadError() const { return spool_ ? spool_->error() : upload_->error(); }
std::size_t VideoDelivery::queuedBytes() const { return upload_ ? upload_->queuedBytes() : 0; }
void VideoDelivery::cancelUpload() { if (upload_) upload_->cancel(); }
void VideoDelivery::resetUpload() { upload_.reset(); spool_.reset(); }

void VideoDelivery::finishUpload(std::uint64_t eventId, bool complete, bool aborted,
                                 double waitSec, const std::string& muxError,
                                 const char* muxFailureReason) {
    if (spool_) {
        try {
            if (spool_->failed()) throw std::runtime_error(spool_->error());
            if (!complete || aborted) throw std::runtime_error(muxFailureReason ? muxFailureReason : "muxer_incomplete");
            const auto bytes = spool_->publish();
            finishEvent(eventId, Status::Queued, "spooled");
            LogLine(std::cout) << "[SPOOL] camera=" << config_.cameraId << " session=" << config_.sessionId
                               << " event=" << eventId << " kind=video bytes=" << bytes << '\n';
        } catch (const std::exception& e) {
            LogLine(std::cerr) << "[SPOOL ERROR] camera=" << config_.cameraId << " session=" << config_.sessionId
                               << " event=" << eventId << " kind=video reason=" << e.what() << '\n';
            failEvent(eventId, spool_->failed() ? spool_->error() : "spool_failed");
        }
        resetUpload();
        return;
    }
    if (!complete || aborted) upload_->cancel();
    const auto result = upload_->finish(waitSec);
    if (result == HttpUpload::Completion::Acknowledged && complete && !aborted) {
        finishEvent(eventId, Status::Ready, "receiver_201");
    } else {
        const auto reason = muxError.empty() ? upload_->error() : muxError + " upload=" + upload_->error();
        LogLine(std::cerr) << "[SEND DETAIL] event=" << eventId << " reason=" << reason << '\n';
        if (result == HttpUpload::Completion::Conflict) {
            finishEvent(eventId, Status::Unconfirmed, "receiver_conflict");
        } else if (complete && !aborted && result == HttpUpload::Completion::Unconfirmed) {
            finishEvent(eventId, Status::Unconfirmed, "receiver_ack_missing");
        } else {
            const char* cause = result == HttpUpload::Completion::Rejected ? "http_rejected" :
                                muxFailureReason ? muxFailureReason :
                                !complete ? "muxer_incomplete" : "http_transfer";
            failEvent(eventId, cause);
        }
        dropEvent(eventId, "backlog_discarded");
    }
    resetUpload();
}

bool VideoDelivery::registerEvent(std::uint64_t eventId) {
    std::lock_guard<std::mutex> lock(deliveryMutex_);
    // IDs increase within a session. A terminal ID cannot be registered again.
    if (eventId <= lastRegisteredEventId_)
        return pendingEvents_.count(eventId) != 0;
    pendingEvents_.insert(eventId);
    lastRegisteredEventId_ = eventId;
    LogLine(std::cout) << "[DELIVERY] camera=" << config_.cameraId
                       << " session=" << config_.sessionId << " event=" << eventId
                       << " status=pending reason=detected\n";
    return true;
}

bool VideoDelivery::beginCompletion(std::uint64_t eventId) {
    std::lock_guard<std::mutex> lock(deliveryMutex_);
    if (isAborted(eventId)) return false;
    // A later event's backlog drop must let this upload settle its own ACK.
    completingEventId_ = eventId;
    return true;
}

void VideoDelivery::logTerminalEvent(std::uint64_t eventId, Status status, const char* reason) {
    const char* label = status == Status::Ready ? "ready" : status == Status::Queued ? "queued" :
                        status == Status::Failed ? "failed" : "unconfirmed";
    LogLine(std::cout) << "[DELIVERY] camera=" << config_.cameraId
                       << " session=" << config_.sessionId << " event=" << eventId
                       << " status=" << label << " reason=" << reason << '\n';
    if (status == Status::Queued) {
        ++queuedEvents_;
    } else if (status == Status::Ready) {
        ++sentEvents_;
        LogLine(std::cout) << "[SEND READY] event=" << eventId << " confirmed_by_server=1\n";
    } else {
        if (status == Status::Unconfirmed) ++unconfirmedEvents_;
        ++lostEvents_;
        LogLine(std::cerr) << (status == Status::Unconfirmed ? "[SEND UNCONFIRMED]" : "[SEND FAILED]")
                           << " event=" << eventId << " reason=" << reason << " replay_available=0\n";
    }
}

void VideoDelivery::finishEvent(std::uint64_t eventId, Status status, const char* reason) {
    std::lock_guard<std::mutex> lock(deliveryMutex_);
    if (completingEventId_ == eventId) completingEventId_ = 0;
    if (pendingEvents_.erase(eventId)) logTerminalEvent(eventId, status, reason);
}

void VideoDelivery::failEvent(std::uint64_t eventId, const char* reason) {
    finishEvent(eventId, Status::Failed, reason);
}

void VideoDelivery::dropEvent(std::uint64_t eventId, const char* reason, bool completing) {
    std::lock_guard<std::mutex> lock(deliveryMutex_);
    if (completing && pendingEvents_.count(eventId)) completingEventId_ = eventId;
    abortedThrough_.store(std::max(abortedThrough_.load(), eventId));
    for (auto it = pendingEvents_.begin(); it != pendingEvents_.end() && *it <= eventId;) {
        const auto id = *it;
        if (id == completingEventId_) {
            ++it;
            continue;
        }
        it = pendingEvents_.erase(it);
        logTerminalEvent(id, Status::Failed, id == eventId ? reason : "backlog_discarded");
    }
}

void VideoDelivery::abortPending() {
    std::lock_guard<std::mutex> lock(deliveryMutex_);
    for (auto eventId : pendingEvents_)
        logTerminalEvent(eventId, Status::Failed, "session_abort");
    pendingEvents_.clear();
    completingEventId_ = 0;
}

} // namespace layer4
