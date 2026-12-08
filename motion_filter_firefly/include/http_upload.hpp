#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Own the global libcurl state in the HTTP process, before any media threads start.
class HttpRuntime {
  public:
    HttpRuntime();
    ~HttpRuntime();
    HttpRuntime(const HttpRuntime&) = delete;
    HttpRuntime& operator=(const HttpRuntime&) = delete;

  private:
    bool threadSafeCleanup_ = false;
};

// One streaming PUT per event. No temporary files, redirects or automatic replay.
// Producers never wait for the network; exceeding the byte budget aborts this event.
class HttpUpload {
  public:
    enum class Completion { Acknowledged, Rejected, Conflict, Unconfirmed, Incomplete };

    HttpUpload(std::string url, std::string token, std::size_t maxBytes, double timeoutSec);
    ~HttpUpload();
    bool push(const std::uint8_t* data, std::size_t size) noexcept;
    Completion finish(double waitSec = -1);
    void cancel() noexcept;
    bool failed() const { return failed_.load(); }
    std::string error() const;
    std::size_t queuedBytes() const;

  private:
    void run() noexcept;
    void fail(const std::string& message);
    static std::size_t read(char*, std::size_t, std::size_t, void*) noexcept;
    static std::size_t collectResponse(char*, std::size_t, std::size_t, void*) noexcept;
    std::string url_, token_, responseBody_;
    std::size_t maxBytes_, queuedBytes_ = 0, frontOffset_ = 0, responseBytes_ = 0;
    double timeoutSec_;
    std::deque<std::vector<std::uint8_t>> chunks_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool eof_ = false, consumedEof_ = false, done_ = false;
    bool acknowledged_ = false;
    long responseCode_ = 0;
    std::atomic<bool> failed_{false};
    std::string error_;
    std::thread thread_;
};
