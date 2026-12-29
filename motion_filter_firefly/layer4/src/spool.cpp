#include "spool.hpp"

#include <glib.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <system_error>

namespace layer4 {
namespace {
namespace fs = std::filesystem;
constexpr std::uint64_t MiB = 1024 * 1024;
constexpr std::uint64_t overhead = 8192; // directory and bounded manifest
constexpr int privateFile = O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW;
constexpr int directory = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;

void check(int result, const char* operation) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), operation);
}

struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int value) { set(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (fd >= 0) ::close(fd); }
    void set(int value) { check(value, "open"); fd = value; }
    void lock() const {
        while (::flock(fd, LOCK_EX) < 0) {
            if (errno != EINTR) check(-1, "flock");
        }
    }
    void sync() const {
        while (::fsync(fd) < 0) {
            if (errno != EINTR) check(-1, "fsync");
        }
    }
    void writeAll(const void* data, std::size_t size) const {
        auto* p = static_cast<const char*>(data);
        while (size > 0) {
            const auto n = ::write(fd, p, size);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw std::runtime_error("spool_write");
            size -= n;
            p += n;
        }
    }
};

std::string quote(const std::string& value) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : value) {
        if (c < 32) {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            if (c == '"' || c == '\\') out += '\\';
            out += static_cast<char>(c);
        }
    }
    return out + '"';
}

std::string utcNow() {
    std::unique_ptr<GDateTime, decltype(&g_date_time_unref)> now(g_date_time_new_now_utc(), g_date_time_unref);
    if (!now) throw std::runtime_error("spool_time");
    std::unique_ptr<gchar, decltype(&g_free)> value(g_date_time_format(now.get(), "%Y-%m-%dT%H:%M:%S"), g_free);
    if (!value) throw std::runtime_error("spool_time");
    char suffix[16]{};
    std::snprintf(suffix, sizeof(suffix), ".%06dZ", g_date_time_get_microsecond(now.get()));
    return std::string(value.get()) + suffix;
}
} // namespace

struct SpoolJob::State {
    const VideoDeliveryConfig& config;
    std::uint64_t event, bytes = 0, reserved = 0;
    bool snapshot, created = false;
    std::string captured = utcNow();
    fs::path part, ready;
    Fd root, folder, payload;
    std::unique_ptr<GChecksum, decltype(&g_checksum_free)> sha{g_checksum_new(G_CHECKSUM_SHA256), g_checksum_free};

    State(const VideoDeliveryConfig& cfg, std::uint64_t id, bool image)
        : config(cfg), event(id), snapshot(image) {}
    const char* name() const { return snapshot ? "payload.jpg" : "payload.mp4"; }
    void start() {
        if (!sha || event == 0 || config.spoolRoot.empty() || config.spoolMaxMiB < 1 || config.spoolMinFreeMiB < 0)
            throw std::runtime_error("spool_config");
        const fs::path base = config.spoolRoot;
        // Provision the spool explicitly. A missing mount must not silently
        // redirect the camera's writes to the underlying system partition.
        root.set(::open(base.c_str(), directory));
        std::unique_ptr<gchar, decltype(&g_free)> id(g_uuid_string_random(), g_free);
        part = base / (std::string(id.get()) + ".part");
        ready = base / (std::string(id.get()) + ".ready");
        check(::mkdir(part.c_str(), 0700), "spool_mkdir");
        created = true;
        folder.set(::open(part.c_str(), directory));
        folder.lock(); // orphan recovery must take a nonblocking lock on the same directory
        payload.set(::openat(folder.fd, name(), privateFile | O_EXCL, 0600));
    }
    ~State() {
        if (!created) return;
        // Only our unpublished data. Never delete or modify any ready job.
        ::unlinkat(folder.fd, name(), 0);
        ::unlinkat(folder.fd, "manifest.json", 0);
        ::rmdir(part.c_str());
    }

    // Reserve space in batches, not on each muxed packet. fallocate makes
    // outstanding reservations visible across camera processes and to statvfs.
    bool reserve(std::uint64_t need) {
        if (need <= reserved) return true;
        const Fd guard(::openat(root.fd, ".quota.lock", privateFile, 0600));
        guard.lock();
        struct statvfs stats{};
        check(::fstatvfs(root.fd, &stats), "spool_statvfs");
        const std::uint64_t free = static_cast<std::uint64_t>(stats.f_bavail) * stats.f_frsize;
        const auto floor = config.spoolMinFreeMiB * MiB + overhead;
        if (free <= floor) return false;
        std::uint64_t room = config.spoolMaxMiB * MiB;
        for (const auto& entry : fs::directory_iterator(config.spoolRoot)) {
            const auto ext = entry.path().extension();
            if (ext != ".part" && ext != ".ready" && ext != ".quarantine" && ext != ".acked") continue;
            if (room < overhead) return false;
            room -= overhead;
            for (const auto* file : {"payload.mp4", "payload.jpg"}) {
                struct stat info{};
                if (::lstat((entry.path() / file).c_str(), &info) < 0) {
                    if (errno == ENOENT) continue; // uploader may have deleted the job
                    check(-1, "spool_stat");
                }
                const auto length = static_cast<std::uint64_t>(info.st_size);
                if (room < length) return false;
                room -= length;
            }
        }
        room = std::min(room, free - floor);
        if (need - reserved > room) return false;
        const auto grow = snapshot ? need - reserved : std::min(room, std::max(MiB, need - reserved));
        const int rc = ::posix_fallocate(payload.fd, static_cast<off_t>(reserved), static_cast<off_t>(grow));
        if (rc) throw std::system_error(rc, std::generic_category(), "spool_allocate");
        reserved += grow;
        return true;
    }
    std::string manifest(const SnapshotHeaders& headers) const {
        std::string out = "{\"version\":1,\"device\":" + quote(config.deviceId) +
            ",\"camera\":" + quote(config.cameraId) + ",\"session\":" + quote(config.sessionId) +
            ",\"event\":" + quote(std::to_string(event)) + ",\"kind\":" + quote(snapshot ? "snapshot" : "video") +
            ",\"object_id\":" + (snapshot ? "1" : "0") + ",\"bytes\":" + std::to_string(bytes) +
            ",\"sha256\":" + quote(g_checksum_get_string(sha.get())) + ",\"captured_utc\":" + quote(captured) +
            ",\"headers\":{";
        for (const auto& [key, value] : headers) {
            if (!snapshot || (key.rfind("X-Snapshot-", 0) != 0 && key.rfind("X-ReID-", 0) != 0))
                throw std::runtime_error("spool_header");
            if (out.back() != '{') out += ',';
            out += quote(key) + ":" + quote(value);
        }
        return out + "}}\n";
    }
};

SpoolJob::SpoolJob(const VideoDeliveryConfig& cfg, std::uint64_t eventId, bool snapshot)
    : state_(std::make_unique<State>(cfg, eventId, snapshot)) { state_->start(); }
SpoolJob::~SpoolJob() = default;

bool SpoolJob::push(const std::uint8_t* data, std::size_t size) noexcept {
    if (failed()) return false;
    auto& s = *state_;
    try {
        if (!s.reserve(s.bytes + size)) {
            failure_.store("spool_quota");
            return false;
        }
        s.payload.writeAll(data, size);
        if (size) g_checksum_update(s.sha.get(), data, size);
        s.bytes += size;
        return true;
    } catch (...) {
        failure_.store("spool_io");
        return false;
    }
}

std::uint64_t SpoolJob::publish(const SnapshotHeaders& headers) {
    auto& s = *state_;
    if (failed()) throw std::runtime_error(error());
    if (!s.bytes || !s.created) throw std::runtime_error("spool_incomplete");
    check(::ftruncate(s.payload.fd, static_cast<off_t>(s.bytes)), "spool_truncate");
    s.payload.sync();
    const auto metadata = s.manifest(headers);
    const Fd file(::openat(s.folder.fd, "manifest.json", privateFile | O_EXCL, 0600));
    file.writeAll(metadata.data(), metadata.size());
    file.sync();
    s.folder.sync();
    {
        // A quota scanner must always see this job under one of its names.
        const Fd guard(::openat(s.root.fd, ".quota.lock", privateFile, 0600));
        guard.lock();
        check(::rename(s.part.c_str(), s.ready.c_str()), "spool_rename");
        s.created = false;
    }
    s.root.sync();
    return s.bytes;
}

} // namespace layer4
