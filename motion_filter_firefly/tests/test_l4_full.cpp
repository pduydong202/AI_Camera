#include "spool.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>

// One process per test camera. A synchronized start after constructing the
// .part directory makes outstanding reservations visible to all seven writers.
int main(int argc, char** argv) {
    try {
        if (argc != 6) throw std::runtime_error("usage: test_l4_full root event kind bytes|fixture mode");
        const std::filesystem::path root(argv[1]);
        if (!root.is_absolute() || root.filename() != "spool" || !std::filesystem::is_directory(root) ||
            !std::filesystem::is_regular_file(root.parent_path() / ".l4-full-test"))
            throw std::runtime_error("expected an isolated test spool");
        const auto event = std::stoull(argv[2]);
        const bool image = std::string(argv[3]) == "snapshot";
        const std::string mode(argv[5]);
        layer4::VideoDeliveryConfig config{"", "", "test-device", "cam" + std::to_string(event % 7),
            "test_session.001", 0, 0, 0, true, root.string(), 64,
            mode == "floor" ? std::numeric_limits<int>::max() : 0};
        layer4::SpoolJob job(config, event, image);
        if (mode == "race") {
            std::cout << "staged" << std::endl;
            if (std::cin.get() != 'G') throw std::runtime_error("start barrier cancelled");
        }
        const bool realClip = std::string(argv[4]) == "fixture";
        const char* fixture = "tests/fixtures/recorder_h264.mp4";
        std::ifstream input;
        if (realClip) input.open(fixture, std::ios::binary);
        const std::uint64_t size = realClip ? std::filesystem::file_size(fixture) : std::stoull(argv[4]);
        if (size == 0 || size > (2U << 20)) throw std::runtime_error("unexpected test payload size");
        std::array<std::uint8_t, 65536> data{};
        data.fill(static_cast<std::uint8_t>(event % 251 + 1));
        for (std::uint64_t left = size; left > 0;) {
            const auto count = std::min<std::uint64_t>(left, data.size());
            if (realClip && !input.read(reinterpret_cast<char*>(data.data()), count))
                throw std::runtime_error("fixture read failed");
            if (!job.push(data.data(), count)) {
                if (!job.failed() || std::string(job.error()) != "spool_quota")
                    throw std::runtime_error(job.error());
                try {
                    job.publish();
                } catch (const std::runtime_error& e) {
                    if (std::string(e.what()) != "spool_quota") throw;
                    std::cout << "spool_quota\n";
                    return 42;
                }
                throw std::runtime_error("partially written job was published");
            }
            left -= count;
        }
        layer4::SnapshotHeaders headers;
        if (image) headers = {{"X-Snapshot-Class", "car"}, {"X-Snapshot-Confidence", "0.9"},
                              {"X-Snapshot-Laplacian", "3"}, {"X-Snapshot-Frame-Pts-Ns", "1234"},
                              {"X-Snapshot-Bbox", "0,0,32,24"}};
        if (job.publish(headers) != size) throw std::runtime_error("published length mismatch");
        std::cout << "queued\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
