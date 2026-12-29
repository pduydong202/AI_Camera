#include "recorder.hpp"
#include "layer4/video_delivery.hpp"
#include "log_line.hpp"

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace fs = std::filesystem;

namespace {

std::int64_t writerNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string quoteGst(const std::string& s) {
    std::string out = "\"";
    for (char ch : s) {
        if (ch == '\\' || ch == '\"')
            out.push_back('\\');
        out.push_back(ch);
    }
    out.push_back('\"');
    return out;
}

std::string eventFilename(const std::string& root, std::uint64_t id) {
    std::ostringstream ss;
    ss << "event_" << std::setw(6) << std::setfill('0') << id << ".mp4";
    return (fs::path(root) / "clips" / ss.str()).string();
}

GstClockTime rebaseTime(std::int64_t value, std::int64_t base) {
    if (value < 0 || base < 0)
        return GST_CLOCK_TIME_NONE;
    return static_cast<GstClockTime>(std::max<std::int64_t>(0, value - base));
}

} // namespace

AsyncClipWriter::AsyncClipWriter(const Config& cfg)
    : cfg_(cfg), queue_(static_cast<std::size_t>(std::max(1, cfg.writerQueueMaxMessages))) {
    if (cfg_.recordDestination == "http") {
        delivery_ = std::make_unique<layer4::VideoDelivery>(layer4::VideoDeliveryConfig{
            cfg_.recordServerUrl, cfg_.recordToken, cfg_.recordDeviceId, cfg_.recordCameraId,
            cfg_.recordSessionId, static_cast<std::size_t>(cfg_.httpBufferMaxMiB) * 1024U * 1024U,
            cfg_.httpTimeoutSec, cfg_.httpFragmentMs, cfg_.l4StoreForwardEnabled != 0, cfg_.l4SpoolRoot,
            cfg_.l4SpoolMaxMiB, cfg_.l4SpoolMinFreeMiB});
    }
}

AsyncClipWriter::~AsyncClipWriter() {
    close();
}

void AsyncClipWriter::start() {
    if (started_)
        return;
    if (cfg_.recordDestination == "file")
        fs::create_directories(fs::path(cfg_.outputRoot) / "clips");
    thread_ = std::thread(&AsyncClipWriter::run, this);
    started_ = true;
}

void AsyncClipWriter::close() {
    if (started_) {
        if (delivery_)
            shutdownDeadlineNs_ = writerNowNs() + static_cast<std::int64_t>(
                std::max(1.0, cfg_.rtspShutdownTimeoutSec - 2.0) * 1e9);
        queue_.close();
        if (thread_.joinable())
            thread_.join();
        started_ = false;
    }
    if (delivery_) delivery_->abortPending();
}

bool AsyncClipWriter::beginClip(std::uint64_t eventId, const std::string& codec,
                                const std::vector<std::shared_ptr<EncodedPacket>>& preRoll) {
    if (!registerDelivery(eventId)) return false;
    if (delivery_ && preRoll.empty()) {
        delivery_->failEvent(eventId, "no_keyframe");
        return false;
    }
    Message m;
    m.type = MessageType::Start;
    m.eventId = eventId;
    m.codec = codec;
    m.preRoll = preRoll;
    for (const auto& p : preRoll) m.bytes += p->data.size();
    return enqueue(std::move(m));
}

bool AsyncClipWriter::pushPacket(std::uint64_t eventId,
                                 const std::shared_ptr<EncodedPacket>& packet) {
    Message m;
    m.type = MessageType::Packet;
    m.eventId = eventId;
    m.packet = packet;
    m.bytes = packet ? packet->data.size() : 0;
    return enqueue(std::move(m));
}

bool AsyncClipWriter::endClip(std::uint64_t eventId) {
    Message m;
    m.type = MessageType::Stop;
    m.eventId = eventId;
    return enqueue(std::move(m));
}

bool AsyncClipWriter::saveLocalClip(std::uint64_t eventId, const std::string& codec,
                                    std::vector<std::shared_ptr<EncodedPacket>> packets) {
    if (delivery_ || packets.empty() || hasError())
        return false;
    Message m;
    m.type = MessageType::SaveLocal;
    m.eventId = eventId;
    m.codec = codec;
    m.preRoll = std::move(packets);
    const auto limit = static_cast<std::size_t>(cfg_.writerQueueMaxMiB) * 1024U * 1024U;
    for (const auto& packet : m.preRoll) {
        if (packet->data.size() > limit - m.bytes)
            return false;
        m.bytes += packet->data.size();
    }
    return enqueue(std::move(m));
}

bool AsyncClipWriter::registerDelivery(std::uint64_t eventId) {
    return !delivery_ || delivery_->registerEvent(eventId);
}

void AsyncClipWriter::failDelivery(std::uint64_t eventId, const char* reason) {
    if (delivery_) delivery_->failEvent(eventId, reason);
}

std::uint64_t AsyncClipWriter::sentEvents() const { return delivery_ ? delivery_->sentEvents() : 0; }
std::uint64_t AsyncClipWriter::queuedEvents() const { return delivery_ ? delivery_->queuedEvents() : 0; }
std::uint64_t AsyncClipWriter::lostEvents() const { return delivery_ ? delivery_->lostEvents() : 0; }
std::uint64_t AsyncClipWriter::unconfirmedEvents() const { return delivery_ ? delivery_->unconfirmedEvents() : 0; }

bool AsyncClipWriter::enqueue(Message m) {
    if (!delivery_ && m.type != MessageType::SaveLocal) return queue_.push(std::move(m));
    if (delivery_ && delivery_->isAborted(m.eventId)) {
        delivery_->dropEvent(m.eventId, "backlog_discarded");
        return false;
    }
    const auto limit = static_cast<std::size_t>(cfg_.writerQueueMaxMiB) * 1024U * 1024U;
    auto current = queuedBytes_.load();
    do {
        if (m.bytes > limit || current > limit - m.bytes) {
            if (delivery_) delivery_->dropEvent(m.eventId, "writer_queue_bytes");
            return false;
        }
    } while (!queuedBytes_.compare_exchange_weak(current, current + m.bytes));
    const auto bytes = m.bytes;
    const auto event = m.eventId;
    if (queue_.tryPush(std::move(m))) return true;
    queuedBytes_.fetch_sub(bytes);
    if (delivery_) delivery_->dropEvent(event, "writer_queue_full_or_closed");
    return false;
}

std::string AsyncClipWriter::errorMessage() const {
    std::lock_guard<std::mutex> lock(errorMutex_);
    return error_;
}

void AsyncClipWriter::fail(const std::string& message) {
    {
        std::lock_guard<std::mutex> lock(errorMutex_);
        if (!failed_.load())
            error_ = message;
        failed_.store(true);
    }
    queue_.close(); // Wake blocked producers instead of silently losing clips.
}

void AsyncClipWriter::run() {
    try {
        Message m;
        while (queue_.pop(m)) {
            const bool http = delivery_ != nullptr;
            const bool saveLocal = m.type == MessageType::SaveLocal;
            if (http || saveLocal)
                queuedBytes_.fetch_sub(m.bytes);
            if (http) {
                if (delivery_->isAborted(m.eventId)) {
                    if (pipeline_ && delivery_->isAborted(activeEventId_)) {
                        httpSessionFailed_ = true;
                        closeSession();
                    }
                    continue;
                }
            }
            switch (m.type) {
            case MessageType::Start:
            case MessageType::SaveLocal:
                if (http && shutdownDeadlineNs_ != 0 &&
                    writerNowNs() + static_cast<std::int64_t>(
                        (cfg_.writerEosTimeoutSec + (cfg_.l4StoreForwardEnabled ? 0 : cfg_.httpTimeoutSec) + 1) *
                        1e9) >= shutdownDeadlineNs_) {
                    delivery_->dropEvent(m.eventId, "shutdown_deadline");
                    break;
                }
                if (pipeline_ != nullptr)
                    closeSession();
                if (hasError())
                    break;
                if (openSession(m)) {
                    for (const auto& p : m.preRoll) {
                        if (!writePacket(p)) {
                            if (http) {
                                delivery_->dropEvent(m.eventId, sessionFailureReason_, true);
                                httpSessionFailed_ = true;
                                closeSession();
                            } else fail("Cannot write pre-roll packet");
                            break;
                        }
                    }
                } else if (!m.preRoll.empty()) {
                    if (http) delivery_->dropEvent(m.eventId, "writer_open");
                    else fail("Cannot open encoded clip writer");
                }
                if (saveLocal && !hasError())
                    closeSession();
                break;

            case MessageType::Packet:
                if (pipeline_ != nullptr && m.eventId == activeEventId_) {
                    if (!writePacket(m.packet)) {
                        if (http) {
                            delivery_->dropEvent(m.eventId, sessionFailureReason_, true);
                            httpSessionFailed_ = true;
                            closeSession();
                        } else fail("Cannot write encoded packet");
                    }
                }
                break;

            case MessageType::Stop:
                if (pipeline_ != nullptr && m.eventId == activeEventId_) {
                    closeSession();
                }
                break;
            }
            if (hasError())
                break;
        }
    } catch (const std::exception& e) {
        fail(e.what());
    } catch (...) {
        fail("Unknown encoded writer exception");
    }
    try {
        if (pipeline_ != nullptr) {
            if (delivery_) {
                sessionFailureReason_ = "session_abort";
                httpSessionFailed_ = true;
            }
            closeSession();
        }
    } catch (const std::exception& e) {
        fail(e.what());
    }
}

bool AsyncClipWriter::openSession(const Message& msg) {
    if (msg.preRoll.empty()) {
        LogLine(std::cerr) << "[REC] event=" << msg.eventId
                           << " has no keyframe-backed pre-roll; clip skipped\n";
        return false;
    }

    const std::string filePath = eventFilename(cfg_.outputRoot, msg.eventId);
    const std::string parser = (msg.codec == "h265") ? "h265parse" : "h264parse";

    const bool http = delivery_ != nullptr;
    // Preserve close, distinct RTP presentation times at microsecond resolution.
    // Use the same track resolution when the receiver remuxes the upload.
    const std::string pipelineText =
        "appsrc name=src is-live=false format=time block=" + std::string(http ? "false" : "true") +
        " max-bytes=" +
        std::to_string(cfg_.writerAppsrcMaxBytes) +
        " "
        "! " +
        parser +
        " " +
        (http ? delivery_->muxerAndSink()
              : "! mp4mux trak-timescale=1000000 faststart=true ! filesink location=" + quoteGst(filePath + ".part") +
                    " sync=false");

    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(pipelineText.c_str(), &error);
    if (pipeline == nullptr || error != nullptr) {
        LogLine(std::cerr) << "[REC] cannot create writer pipeline: "
                           << (error ? error->message : "unknown") << "\n";
        if (error)
            g_error_free(error);
        if (pipeline)
            gst_object_unref(pipeline);
        return false;
    }

    GstElement* srcElement = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    if (srcElement == nullptr) {
        LogLine(std::cerr) << "[REC] appsrc not found\n";
        gst_object_unref(pipeline);
        return false;
    }

    GstCaps* caps = nullptr;
    if (msg.codec == "h265") {
        caps = gst_caps_from_string("video/x-h265,stream-format=byte-stream,alignment=au");
    } else {
        caps = gst_caps_from_string("video/x-h264,stream-format=byte-stream,alignment=au");
    }
    gst_app_src_set_caps(GST_APP_SRC(srcElement), caps);
    gst_caps_unref(caps);

    GstBus* bus = gst_element_get_bus(pipeline);
    if (http) {
        try {
            delivery_->startUpload(pipeline, msg.eventId);
        } catch (const std::exception& e) {
            gst_object_unref(bus);
            gst_object_unref(srcElement);
            gst_object_unref(pipeline);
            if (!cfg_.l4StoreForwardEnabled) throw;
            LogLine(std::cerr) << "[SPOOL ERROR] camera=" << cfg_.recordCameraId
                               << " session=" << cfg_.recordSessionId << " event=" << msg.eventId
                               << " stage=open reason=" << e.what() << '\n';
            return false;
        } catch (...) {
            gst_object_unref(bus);
            gst_object_unref(srcElement);
            gst_object_unref(pipeline);
            throw;
        }
    }
    const GstStateChangeReturn stateRet = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (stateRet == GST_STATE_CHANGE_FAILURE) {
        LogLine(std::cerr) << "[REC] failed to start writer pipeline\n";
        gst_object_unref(bus);
        gst_object_unref(srcElement);
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        if (delivery_) delivery_->resetUpload();
        return false;
    }

    const auto& first = msg.preRoll.front();
    baseTimeNs_ = first->ptsNs;
    if (first->dtsNs >= 0)
        baseTimeNs_ = std::min(baseTimeNs_, first->dtsNs);
    lastPtsNs_ = -1;
    activeEventId_ = msg.eventId;
    pipeline_ = pipeline;
    appsrc_ = srcElement;
    bus_ = bus;
    httpSessionFailed_ = false;
    sessionError_.clear();
    sessionFailureReason_ = nullptr;
    finalPath_ = filePath;
    partialPath_ = filePath + ".part";

    LogLine(std::cout) << (http ? "[SEND START] event=" : "[REC] START event=") << activeEventId_
                       << " destination=" << (http ? "http" : filePath)
                       << " preroll_packets=" << msg.preRoll.size() << "\n";
    return true;
}

bool AsyncClipWriter::rejectPacket(const char* stage, const std::string& reason,
                                   std::size_t packetBytes) {
    sessionFailureReason_ = stage;
    sessionError_ = std::string(stage) + ": " + reason;
    LogLine(std::cerr) << "[SEND DIAG] event=" << activeEventId_ << " stage=" << stage
        << " reason=" << reason << " packet_bytes=" << packetBytes
        << " writer_queue_bytes=" << queuedBytes_.load()
        << " appsrc_bytes=" << (appsrc_ ? gst_app_src_get_current_level_bytes(GST_APP_SRC(appsrc_)) : 0)
        << " http_bytes=" << (delivery_ ? delivery_->queuedBytes() : 0) << '\n';
    return false;
}

bool AsyncClipWriter::writePacket(const std::shared_ptr<EncodedPacket>& packet) {
    if (pipeline_ == nullptr || appsrc_ == nullptr || !packet || packet->data.empty())
        return rejectPacket("packet", "missing pipeline or empty packet", packet ? packet->data.size() : 0);
    if (lastPtsNs_ >= 0 && packet->ptsNs <= lastPtsNs_)
        return true;
    if (delivery_) {
        if (auto* message = gst_bus_pop_filtered(static_cast<GstBus*>(bus_), GST_MESSAGE_ERROR)) {
            GError* error = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(message, &error, &debug);
            const std::string reason = error ? error->message : "unknown muxer error";
            const std::string detail = debug ? debug : "";
            if (error) g_error_free(error);
            g_free(debug);
            gst_message_unref(message);
            return rejectPacket("muxer", reason + " detail=" + detail, packet->data.size());
        }
        if (delivery_->uploadFailed()) return rejectPacket("upload", delivery_->uploadError(), packet->data.size());
        if (shutdownDeadlineNs_ != 0 && writerNowNs() >= shutdownDeadlineNs_)
            return rejectPacket("shutdown", "writer deadline reached", packet->data.size());
        const auto queued = gst_app_src_get_current_level_bytes(GST_APP_SRC(appsrc_));
        const auto limit = static_cast<std::size_t>(cfg_.httpBufferMaxMiB) * 1024U * 1024U;
        if (packet->data.size() > limit || queued > limit - packet->data.size())
            return rejectPacket("appsrc", "byte budget exceeded", packet->data.size());
    }

    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, packet->data.size(), nullptr);
    if (buffer == nullptr)
        return rejectPacket("allocation", "cannot allocate encoded GstBuffer", packet->data.size());
    gst_buffer_fill(buffer, 0, packet->data.data(), packet->data.size());

    GST_BUFFER_PTS(buffer) = rebaseTime(packet->ptsNs, baseTimeNs_);
    GST_BUFFER_DTS(buffer) = rebaseTime(packet->dtsNs, baseTimeNs_);
    GST_BUFFER_DURATION(buffer) = packet->durationNs > 0
                                      ? static_cast<GstClockTime>(packet->durationNs)
                                      : GST_CLOCK_TIME_NONE;

    if (!packet->keyframe)
        GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
    else
        GST_BUFFER_FLAG_UNSET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);

    const GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(appsrc_), buffer);
    if (ret != GST_FLOW_OK) {
        LogLine(std::cerr) << "[REC] appsrc push failed, flow=" << static_cast<int>(ret) << "\n";
        return rejectPacket("appsrc", "push flow=" + std::to_string(static_cast<int>(ret)), packet->data.size());
    }

    lastPtsNs_ = packet->ptsNs;
    return true;
}

void AsyncClipWriter::closeSession() {
    if (pipeline_ == nullptr)
        return;

    const bool http = delivery_ != nullptr;
    const auto eventId = activeEventId_;
    if (http && (httpSessionFailed_ || !delivery_->beginCompletion(eventId))) {
        delivery_->cancelUpload();
        httpSessionFailed_ = true;
    }
    gst_app_src_end_of_stream(GST_APP_SRC(appsrc_));

    double eosWait = cfg_.writerEosTimeoutSec;
    if (http && shutdownDeadlineNs_ != 0)
        eosWait = std::max(0.0, std::min(eosWait,
            (shutdownDeadlineNs_ - writerNowNs()) / 1e9 - (cfg_.l4StoreForwardEnabled ? 0 : cfg_.httpTimeoutSec)));
    GstMessage* msg = gst_bus_timed_pop_filtered(
        static_cast<GstBus*>(bus_),
        httpSessionFailed_ ? 0 : static_cast<GstClockTime>(eosWait * GST_SECOND),
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));

    bool complete = false;
    if (msg != nullptr) {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError* err = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(msg, &err, &debug);
            LogLine(std::cerr) << "[REC] writer error: " << (err ? err->message : "unknown")
                               << "\n";
            if (http && sessionError_.empty())
                sessionError_ = std::string("muxer: ") + (err ? err->message : "unknown");
            if (!sessionFailureReason_) sessionFailureReason_ = "muxer";
            if (!http) fail(std::string("Encoded writer: ") + (err ? err->message : "unknown"));
            if (err)
                g_error_free(err);
            if (debug)
                g_free(debug);
        } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS)
            complete = true;
        gst_message_unref(msg);
    } else if (!httpSessionFailed_) {
        LogLine(std::cerr) << "[REC] writer EOS timeout for event=" << activeEventId_ << "\n";
        sessionError_ = "muxer: EOS timeout";
        sessionFailureReason_ = "muxer_eos_timeout";
        if (!http) fail("Encoded writer EOS timeout");
    } else {
        LogLine(std::cout) << "[REC] writer aborted event=" << activeEventId_ << " eos_wait_skipped=1\n";
    }

    LogLine(std::cout) << (http ? "[SEND STOP] event=" : "[REC] STOP event=") << activeEventId_ << "\n";

    gst_element_set_state(static_cast<GstElement*>(pipeline_), GST_STATE_NULL);
    gst_object_unref(static_cast<GstBus*>(bus_));
    gst_object_unref(static_cast<GstElement*>(appsrc_));
    gst_object_unref(static_cast<GstElement*>(pipeline_));
    pipeline_ = nullptr;
    appsrc_ = nullptr;
    bus_ = nullptr;

    if (http) {
        const double wait = shutdownDeadlineNs_ != 0
            ? std::max(0.0, (shutdownDeadlineNs_ - writerNowNs()) / 1e9) : -1;
        delivery_->finishUpload(eventId, complete, httpSessionFailed_, wait, sessionError_, sessionFailureReason_);
    }

    activeEventId_ = 0;
    baseTimeNs_ = 0;
    lastPtsNs_ = -1;
    if (!http && complete && !hasError()) {
        std::error_code error;
        fs::rename(partialPath_, finalPath_, error);
        if (error)
            fail("Cannot finalize encoded clip: " + error.message());
        else
            LogLine(std::cout) << "[REC] READY file=" << finalPath_ << '\n';
    }
    partialPath_.clear();
    finalPath_.clear();
}

EncodedRecorder::EncodedRecorder(const Config& cfg, AsyncClipWriter& writer, std::string codec,
                                 double gopHintSec)
    : cfg_(cfg), writer_(writer), codec_(std::move(codec)), gopHintSec_(std::max(0.0, gopHintSec)) {
    if (codec_ != "h264" && codec_ != "h265")
        throw std::runtime_error("codec must be h264 or h265");
}

void EncodedRecorder::purgeRingLocked(std::int64_t newestPtsNs) {
    // V5: ring length follows camera GOP when known/observed, instead of
    // assuming one fixed GOP for the whole fleet. recordRingSec remains a floor.
    const double gopSec = std::max(gopHintSec_, observedGopSec_);
    const double keepSec =
        std::max(cfg_.recordRingSec, cfg_.eventPreSec + gopSec) + cfg_.recordSafetySec;
    const std::int64_t keepNs =
        static_cast<std::int64_t>(keepSec * static_cast<double>(GST_SECOND));
    const std::int64_t cutoff = newestPtsNs - keepNs;
    const auto byteLimit = static_cast<std::size_t>(cfg_.recordRingMaxMiB) * 1024U * 1024U;
    while (!ring_.empty() && (ring_.front()->ptsNs < cutoff || ringBytes_ > byteLimit)) {
        ringBytes_ -= ring_.front()->data.size();
        ring_.pop_front();
    }
}

void EncodedRecorder::pushPacket(const std::shared_ptr<EncodedPacket>& packet) {
    if (!enabled() || !packet)
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (packet->keyframe) {
        if (lastKeyframePtsNs_ >= 0 && packet->ptsNs > lastKeyframePtsNs_) {
            const double interval = static_cast<double>(packet->ptsNs - lastKeyframePtsNs_) /
                                    static_cast<double>(GST_SECOND);
            if (interval > 0.0)
                observedGopSec_ = std::max(observedGopSec_, interval);
        }
        lastKeyframePtsNs_ = packet->ptsNs;
    }
    ring_.push_back(packet);
    ringBytes_ += packet->data.size();
    purgeRingLocked(packet->ptsNs);

    if (active_ && packet->ptsNs > lastForwardedPtsNs_) {
        writer_.pushPacket(activeEventId_, packet);
        lastForwardedPtsNs_ = packet->ptsNs;
    }
    if (pendingEventId_ != 0)
        retainPendingLocked(packet);
}

void EncodedRecorder::retainPendingLocked(const std::shared_ptr<EncodedPacket>& packet) {
    if (!pendingPackets_.empty() && packet->ptsNs <= pendingPackets_.back()->ptsNs)
        return;
    const auto limit = static_cast<std::size_t>(cfg_.recordRingMaxMiB) * 1024U * 1024U;
    // Keep the diagnostic clip intact up to the ring budget. On overflow,
    // evict whole GOPs, or wait for a keyframe if one GOP exceeds the limit.
    if (packet->data.size() > limit - pendingBytes_) {
        auto first = pendingPackets_.begin();
        while (first != pendingPackets_.end() &&
               (packet->data.size() > limit - pendingBytes_ || !(*first)->keyframe)) {
            pendingBytes_ -= (*first)->data.size();
            ++first;
        }
        pendingPackets_.erase(pendingPackets_.begin(), first);
        LogLine(std::cerr) << "[L3 CAPTURE] event=" << pendingEventId_ << " reason=history_trimmed\n";
    }
    if (packet->data.size() > limit || (pendingPackets_.empty() && !packet->keyframe))
        return;
    pendingPackets_.push_back(packet);
    pendingBytes_ += packet->data.size();
}

std::vector<std::shared_ptr<EncodedPacket>>
EncodedRecorder::selectPreRollLocked(std::int64_t eventPtsNs) const {
    std::vector<std::shared_ptr<EncodedPacket>> out;
    if (ring_.empty())
        return out;

    const std::int64_t target =
        eventPtsNs - static_cast<std::int64_t>(cfg_.eventPreSec * GST_SECOND);
    std::size_t selected = ring_.size();
    std::size_t firstKeyframe = ring_.size();

    for (std::size_t i = 0; i < ring_.size(); ++i) {
        if (!ring_[i]->keyframe)
            continue;
        if (firstKeyframe == ring_.size())
            firstKeyframe = i;
        if (ring_[i]->ptsNs <= target)
            selected = i;
    }

    if (selected == ring_.size())
        selected = firstKeyframe;
    if (selected == ring_.size())
        return out;

    out.reserve(ring_.size() - selected);
    for (std::size_t i = selected; i < ring_.size(); ++i)
        out.push_back(ring_[i]);
    return out;
}

void EncodedRecorder::startEvent(std::uint64_t eventId, std::int64_t eventStartPtsNs) {
    if (!enabled())
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!writer_.registerDelivery(eventId))
        return;
    if (active_) {
        if (eventId != activeEventId_)
            writer_.failDelivery(eventId, "recording_overlap");
        return;
    }

    const auto preRoll = selectPreRollLocked(eventStartPtsNs);
    if (preRoll.empty()) {
        LogLine(std::cerr) << "[REC] no keyframe in ring for event=" << eventId
                           << "; recording skipped\n";
        writer_.failDelivery(eventId, "no_keyframe");
        return;
    }

    if (!writer_.beginClip(eventId, codec_, preRoll))
        return;

    active_ = true;
    activeEventId_ = eventId;
    lastForwardedPtsNs_ = preRoll.back()->ptsNs;
}

bool EncodedRecorder::stageEvent(std::uint64_t eventId, std::int64_t eventStartPtsNs) {
    if (!enabled() || eventId == 0)
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (active_ || pendingEventId_ != 0)
        return false;

    auto preRoll = selectPreRollLocked(eventStartPtsNs);
    if (preRoll.empty()) {
        LogLine(std::cerr) << "[L3 CAPTURE] event=" << eventId << " reason=no_keyframe\n";
        return false;
    }

    // The selected packets are a subset of the byte-bounded rolling buffer.
    for (const auto& packet : preRoll)
        pendingBytes_ += packet->data.size();
    pendingPackets_ = std::move(preRoll);
    pendingEventId_ = eventId;
    return true;
}

bool EncodedRecorder::candidateHealthy(std::uint64_t eventId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return eventId != 0 && pendingEventId_ == eventId;
}

bool EncodedRecorder::trimUploadLocked(std::int64_t matchPtsNs) {
    const auto limit = static_cast<std::size_t>(std::min(cfg_.httpBufferMaxMiB, cfg_.writerQueueMaxMiB))
                       * 1024U * 1024U;
    const auto target = matchPtsNs - static_cast<std::int64_t>(cfg_.eventPreSec * GST_SECOND);
    // Keep every packet up to the live handoff. Shorten pre-roll only at
    // a keyframe and never start after the frame that justified approval.
    auto selected = pendingPackets_.end();
    std::size_t bytes = 0;
    for (auto it = pendingPackets_.end(); it != pendingPackets_.begin();) {
        const auto& packet = *--it;
        if (packet->data.size() > limit - bytes)
            break;
        bytes += packet->data.size();
        if (packet->keyframe && packet->ptsNs <= matchPtsNs) {
            selected = it;
            if (packet->ptsNs <= target)
                break;
        }
    }
    if (selected == pendingPackets_.end())
        return false;
    pendingPackets_.erase(pendingPackets_.begin(), selected);
    return true;
}

bool EncodedRecorder::approveEvent(std::uint64_t eventId, std::int64_t matchPtsNs) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (eventId == 0 || pendingEventId_ != eventId || active_)
        return false;

    if (pendingPackets_.empty() || (cfg_.recordDestination == "http" && !trimUploadLocked(matchPtsNs))) {
        LogLine(std::cerr) << "[L3 CAPTURE] event=" << eventId
                           << " reason=no_fitting_keyframe match_pts_ns=" << matchPtsNs << '\n';
        clearPendingLocked();
        return false;
    }
    const auto lastPtsNs = pendingPackets_.back()->ptsNs;
    // Register and open L4 only after approval. The mutex prevents the packet
    // worker from inserting a gap between the retained and live packets.
    const bool started = writer_.beginClip(eventId, codec_, pendingPackets_);
    clearPendingLocked();
    if (!started)
        return false;

    active_ = true;
    activeEventId_ = eventId;
    lastForwardedPtsNs_ = lastPtsNs;
    return true;
}

bool EncodedRecorder::saveRejectedEvent(std::uint64_t eventId, std::int64_t endPtsNs,
                                        AsyncClipWriter& writer) {
    std::vector<std::shared_ptr<EncodedPacket>> packets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (eventId == 0 || eventId != pendingEventId_)
            return false;
        packets = std::move(pendingPackets_);
        clearPendingLocked();
    }
    packets.erase(std::remove_if(packets.begin(), packets.end(), [endPtsNs](const auto& packet) {
        return packet->ptsNs >= endPtsNs;
    }), packets.end());
    return writer.saveLocalClip(eventId, codec_, std::move(packets));
}

void EncodedRecorder::discardEvent(std::uint64_t eventId) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pendingEventId_ == eventId)
        clearPendingLocked();
}

void EncodedRecorder::clearPendingLocked() {
    pendingPackets_.clear();
    pendingEventId_ = 0;
    pendingBytes_ = 0;
}

void EncodedRecorder::stopEvent(std::uint64_t eventId) {
    if (!enabled())
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (pendingEventId_ == eventId)
        clearPendingLocked();
    if (!active_ || eventId != activeEventId_)
        return;

    writer_.endClip(eventId);
    active_ = false;
    activeEventId_ = 0;
    lastForwardedPtsNs_ = -1;
}

void EncodedRecorder::finish() {
    if (!enabled())
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    clearPendingLocked();
    if (active_) {
        writer_.endClip(activeEventId_);
        active_ = false;
        activeEventId_ = 0;
        lastForwardedPtsNs_ = -1;
    }
}
