#include "recorder_fixture.hpp"
#include "layer4/snapshot_delivery.hpp"
#include "spool.hpp"

#include <fstream>
#include <iterator>
#include <limits>

int main(int argc, char** argv) {
    try {
        check(argc == 4, "usage: test_l4_spool video.mp4 synthetic.jpg root");
        gst_init(&argc, &argv);
        const auto packets = readPackets(argv[1]);
        Config cfg{};
        cfg.recordDestination = "http";
        cfg.recordDeviceId = "firefly01";
        cfg.recordCameraId = "cam01";
        cfg.recordSessionId = "test_session.001";
        cfg.recordToken = "must-not-be-in-manifest";
        cfg.writerQueueMaxMessages = 1024;
        cfg.writerEosTimeoutSec = 3;
        cfg.l4StoreForwardEnabled = true;
        cfg.l4SpoolRoot = argv[3];
        fs::create_directories(cfg.l4SpoolRoot);
        cfg.l4SpoolMaxMiB = 4;
        cfg.l4SpoolMinFreeMiB = 0;
        AsyncClipWriter writer(cfg);
        writer.start();
        check(writer.beginClip(1, "h264", packets), "writer refused clip");
        check(writer.endClip(1), "writer refused EOS");
        writer.close();
        check(!writer.hasError() && writer.queuedEvents() == 1 && writer.sentEvents() == 0 &&
              writer.lostEvents() == 0, "local video publish was mistaken for delivery or failure");
        layer4::VideoDeliveryConfig config{"", cfg.recordToken, cfg.recordDeviceId, cfg.recordCameraId,
            cfg.recordSessionId, 1U << 20, 3, 1000, true, cfg.l4SpoolRoot, 4, 0};
        {
            std::ifstream jpeg(argv[2], std::ios::binary);
            std::vector<std::uint8_t> data(std::istreambuf_iterator<char>(jpeg), {});
            check(!data.empty(), "missing synthetic JPEG");
            layer4::Snapshot image{123, "car", 0.875, 3.25, 0, 0, 32, 24, std::move(data)};
            image.reid = layer4::ReIdEmbedding{"test_model", std::vector<float>(16, 0.25f)};
            layer4::SnapshotDelivery snapshots(config);
            check(snapshots.submit(1, std::move(image)), "snapshot rejected");
        }
        // Quota includes previously published jobs. Rejection must leave them intact.
        const std::vector<std::uint8_t> huge(4U << 20);
        {
            layer4::SpoolJob blocked(config, 2, false);
            check(!blocked.push(huge.data(), huge.size()) && std::string(blocked.error()) == "spool_quota",
                  "quota ignored");
        }
        config.spoolMinFreeMiB = std::numeric_limits<int>::max();
        {
            layer4::SpoolJob blocked(config, 3, false);
            check(!blocked.push(huge.data(), 1) && std::string(blocked.error()) == "spool_quota",
                  "free space floor ignored");
        }
        config.spoolMinFreeMiB = 0;
        {
            layer4::SpoolJob aborted(config, 4, false);
            check(aborted.push(huge.data(), 1), "cannot stage partial clip");
        }
        for (const auto& path : fs::directory_iterator(cfg.l4SpoolRoot)) {
            check(path.path().extension() != ".part", "aborted clip leaked");
            const auto video = path.path() / "payload.mp4";
            if (!fs::exists(video)) continue;
            const auto actual = readPackets(video);
            check(actual.size() == packets.size(), "frame count changed");
            for (std::size_t i = 0; i < actual.size(); ++i)
                check(pictures(actual[i]->data) == pictures(packets[i]->data), "frame changed");
        }
        std::cout << "PASS: spool, compressed frames, local accounting, quota and abort\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
