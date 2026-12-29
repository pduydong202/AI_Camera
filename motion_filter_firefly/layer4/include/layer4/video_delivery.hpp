#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>

struct _GstElement;

namespace layer4 {

// Initialize libcurl before any media threads are started in this process.
class HttpRuntime {
  public:
    HttpRuntime();
    ~HttpRuntime();
    HttpRuntime(const HttpRuntime&) = delete;
    HttpRuntime& operator=(const HttpRuntime&) = delete;

  private:
    bool threadSafeCleanup_ = false;
};

struct VideoDeliveryConfig {
    std::string serverUrl;
    std::string token;
    std::string deviceId;
    std::string cameraId;
    std::string sessionId;
    std::size_t bufferMaxBytes;
    double timeoutSec;
    int fragmentMs;
    bool storeForwardEnabled = false;
    std::string spoolRoot{};
    int spoolMaxMiB = 0;
    int spoolMinFreeMiB = 0;
};

class HttpUpload;
class SpoolJob;

// One instance per camera session. Event accounting is thread-safe. The clip
// writer thread owns the upload and its GStreamer pipeline lifecycle.
class VideoDelivery {
  public:
    explicit VideoDelivery(VideoDeliveryConfig config);
    ~VideoDelivery();

    std::string muxerAndSink() const;
    void startUpload(_GstElement* pipeline, std::uint64_t eventId);
    bool uploadFailed() const;
    std::string uploadError() const;
    std::size_t queuedBytes() const;
    void cancelUpload();
    // Stop the pipeline before releasing the upload used by its sink callback.
    void resetUpload();
    void finishUpload(std::uint64_t eventId, bool complete, bool aborted,
                      double waitSec, const std::string& muxError, const char* muxFailureReason);

    bool registerEvent(std::uint64_t eventId);
    bool isAborted(std::uint64_t eventId) const { return eventId <= abortedThrough_.load(); }
    bool beginCompletion(std::uint64_t eventId);
    void failEvent(std::uint64_t eventId, const char* reason);
    void dropEvent(std::uint64_t eventId, const char* reason, bool completing = false);
    void abortPending();

    std::uint64_t sentEvents() const { return sentEvents_.load(); }
    std::uint64_t queuedEvents() const { return queuedEvents_.load(); }
    std::uint64_t lostEvents() const { return lostEvents_.load(); }
    std::uint64_t unconfirmedEvents() const { return unconfirmedEvents_.load(); }

  private:
    enum class Status { Ready, Queued, Failed, Unconfirmed };
    void finishEvent(std::uint64_t eventId, Status status, const char* reason);
    void logTerminalEvent(std::uint64_t eventId, Status status, const char* reason);

    VideoDeliveryConfig config_;
    std::unique_ptr<HttpUpload> upload_;
    std::unique_ptr<SpoolJob> spool_;
    std::atomic<std::uint64_t> queuedEvents_{0};
    std::mutex deliveryMutex_;
    std::set<std::uint64_t> pendingEvents_;
    std::uint64_t lastRegisteredEventId_ = 0, completingEventId_ = 0;
    std::atomic<std::uint64_t> abortedThrough_{0}, sentEvents_{0}, lostEvents_{0}, unconfirmedEvents_{0};
};

} // namespace layer4
