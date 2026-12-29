#include "layer4/snapshot_delivery.hpp"
#include "http_transport.hpp"
#include "spool.hpp"
#include "log_line.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <memory>
#include <stdexcept>
#include <utility>

namespace layer4 {
namespace {

constexpr std::size_t maxQueuedSnapshots = 4;
constexpr std::size_t maxJpegBytes = 64 * 1024;
constexpr std::size_t maxResponseBytes = 16 * 1024;
constexpr auto drainBudget = std::chrono::seconds(2);

bool asciiAlnum(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

bool validEmbedding(const ReIdEmbedding& embedding) {
    const auto& name = embedding.modelId;
    if (name.empty() || name.size() > 64 || !asciiAlnum(name.front()) ||
        !std::all_of(name.begin(), name.end(), [](char ch) {
            return asciiAlnum(ch) || ch == '_' || ch == '-' || ch == '.';
        }) || embedding.values.size() < 16 || embedding.values.size() > 512)
        return false;
    double magnitude = 0.0;
    for (const float value : embedding.values) {
        if (!std::isfinite(value)) return false;
        magnitude += static_cast<double>(value) * value;
    }
    return magnitude >= 0.99 * 0.99 && magnitude <= 1.01 * 1.01;
}

std::string encodeEmbedding(const std::vector<float>& values) {
    static_assert(sizeof(float) == sizeof(std::uint32_t) && std::numeric_limits<float>::is_iec559,
                  "The Re-ID wire format requires IEEE float32");
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<std::uint8_t> bytes;
    bytes.reserve(values.size() * sizeof(float));
    for (const float value : values) {
        std::uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        for (unsigned shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<std::uint8_t>(bits >> shift));
    }
    std::string encoded;
    encoded.reserve(4 * ((bytes.size() + 2) / 3));
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const bool second = i + 1 < bytes.size();
        const bool third = i + 2 < bytes.size();
        const unsigned group = (static_cast<unsigned>(bytes[i]) << 16) |
            (second ? static_cast<unsigned>(bytes[i + 1]) << 8 : 0U) |
            (third ? static_cast<unsigned>(bytes[i + 2]) : 0U);
        encoded.push_back(alphabet[group >> 18]);
        encoded.push_back(alphabet[(group >> 12) & 63]);
        encoded.push_back(second ? alphabet[(group >> 6) & 63] : '=');
        encoded.push_back(third ? alphabet[group & 63] : '=');
    }
    return encoded;
}

bool validClass(const std::string& name) {
    return !name.empty() && name.size() <= 32 && name.front() >= 'a' && name.front() <= 'z' &&
        std::all_of(name.begin(), name.end(), [](char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
        });
}

std::string decimal(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
    return out.str();
}

std::size_t discardResponse(char*, std::size_t size, std::size_t count, void* opaque) noexcept {
    auto& total = *static_cast<std::size_t*>(opaque);
    const auto bytes = size * count;
    if (bytes > maxResponseBytes - total) return 0;
    total += bytes;
    return bytes;
}

} // namespace

SnapshotDelivery::SnapshotDelivery(const VideoDeliveryConfig& config)
    : config_(config), worker_(&SnapshotDelivery::run, this) {}

SnapshotDelivery::~SnapshotDelivery() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        drainDeadline_.store(Clock::now() + drainBudget);
        closing_ = true;
    }
    changed_.notify_one();
    worker_.join();
}

bool SnapshotDelivery::submit(std::uint64_t eventId, Snapshot snapshot) {
    Pending item{eventId, std::move(snapshot)};
    const auto& image = item.snapshot;
    if (eventId == 0 || !validClass(image.className) || image.jpeg.empty() ||
        image.jpeg.size() > maxJpegBytes || !std::isfinite(image.confidence) ||
        image.confidence < 0.0 || image.confidence > 1.0 || !std::isfinite(image.laplacianScore) ||
        image.laplacianScore < 0.0 || image.x < 0 || image.y < 0 || image.width <= 0 || image.height <= 0) {
        log(item, "failed", "invalid_snapshot");
        return false;
    }
    if (image.reid && !validEmbedding(*image.reid)) {
        LogLine(std::cerr) << "[SNAPSHOT REID] camera=" << config_.cameraId << " session=" << config_.sessionId
                          << " event=" << eventId << " status=skipped reason=invalid_embedding\n";
        item.snapshot.reid.reset();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closing_ || queue_.size() >= maxQueuedSnapshots) {
            log(item, "failed", closing_ ? "shutdown" : "queue_full");
            return false;
        }
        queue_.push_back(std::move(item));
    }
    changed_.notify_one();
    return true;
}

void SnapshotDelivery::run() {
    for (;;) {
        Pending item{};
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [this] { return closing_ || !queue_.empty(); });
            if (queue_.empty()) return;
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        try {
            upload(item);
        } catch (const std::exception& e) {
            log(item, "failed", config_.storeForwardEnabled ? std::string("spool_error=") + e.what() :
                "http_client_setup");
        }
    }
}

void SnapshotDelivery::upload(const Pending& item) {
    const auto& image = item.snapshot;
    SnapshotHeaders metadata{
        {"X-Snapshot-Class", image.className},
        {"X-Snapshot-Confidence", decimal(image.confidence)},
        {"X-Snapshot-Laplacian", decimal(image.laplacianScore)},
        {"X-Snapshot-Frame-Pts-Ns", std::to_string(image.framePtsNs)},
        {"X-Snapshot-Bbox", std::to_string(image.x) + "," + std::to_string(image.y) + "," +
                            std::to_string(image.width) + "," + std::to_string(image.height)}};
    if (image.reid) {
        metadata.emplace("X-ReID-Model", image.reid->modelId);
        metadata.emplace("X-ReID-Embedding", encodeEmbedding(image.reid->values));
    }
    if (config_.storeForwardEnabled) {
        SpoolJob job(config_, item.eventId, true);
        if (!job.push(image.jpeg.data(), image.jpeg.size())) throw std::runtime_error(job.error());
        job.publish(metadata);
        log(item, "queued", "reason=spooled");
        return;
    }
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    if (!handle) throw std::runtime_error("Cannot create snapshot HTTP client");
    CURL* curl = handle.get();
    const auto url = eventUploadUrl(config_, item.eventId, ".jpg");
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    const auto addHeader = [&headers](const std::string& value) {
        auto* appended = curl_slist_append(headers.get(), value.c_str());
        if (!appended) throw std::runtime_error("Cannot allocate snapshot request headers");
        headers.release();
        headers.reset(appended);
    };
    addHeader("Content-Type: image/jpeg");
    addHeader("Expect:");
    addHeader("Authorization: Bearer " + config_.token);
    for (const auto& [name, value] : metadata) addHeader(name + ": " + value);

    configureDirectHttp(curl, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(image.jpeg.size()));
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, reinterpret_cast<const char*>(image.jpeg.data()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &discardResponse);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            const auto* self = static_cast<const SnapshotDelivery*>(opaque);
            return Clock::now() >= self->drainDeadline_.load() ? 1 : 0;
        });
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);

    const std::chrono::duration<double> configuredTimeout(std::clamp(config_.timeoutSec, 0.001, 3.0));
    long status = 0;
    CURLcode result = CURLE_OK;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto remaining = std::chrono::duration<double>(drainDeadline_.load() - Clock::now());
        if (remaining.count() <= 0.0) {
            log(item, "failed", "shutdown");
            return;
        }
        const auto timeoutMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::min(remaining, configuredTimeout)).count();
        const auto timeout = std::max(1L, static_cast<long>(timeoutMs));
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, timeout);
        std::size_t responseBytes = 0;
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseBytes);
        result = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_off_t uploaded = 0;
        curl_easy_getinfo(curl, CURLINFO_SIZE_UPLOAD_T, &uploaded);
        if (result == CURLE_OK && (status == 200 || status == 201) &&
            uploaded == static_cast<curl_off_t>(image.jpeg.size())) {
            log(item, "ready", "http=" + std::to_string(status));
            return;
        }
        // Retrying the same request lets the receiver confirm a picture that
        // was committed before a connection dropped. Conflict is terminal.
        if (status >= 300 && status < 500 && status != 408 && status != 429) break;
    }
    log(item, "failed", "http=" + std::to_string(status) + " curl=" + std::to_string(result));
}

void SnapshotDelivery::log(const Pending& item, const char* status, const std::string& detail) const {
    LogLine(std::cout) << "[SNAPSHOT DELIVERY] camera=" << config_.cameraId << " session=" << config_.sessionId
                       << " event=" << item.eventId << " status=" << status << " class=" << item.snapshot.className
                       << " bytes=" << item.snapshot.jpeg.size() << ' ' << detail << '\n';
}

} // namespace layer4
