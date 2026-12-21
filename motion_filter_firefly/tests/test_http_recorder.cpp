#include "recorder_fixture.hpp"
#include "event_manager.hpp"
#include "layer4/video_delivery.hpp"
#include <fstream>
#include <thread>

int main(int argc, char** argv) {
    try {
        if (argc == 4 && (std::string(argv[1]) == "--verify" || std::string(argv[1]) == "--verify-event" || std::string(argv[1]) == "--verify-jitter" || std::string(argv[1]) == "--verify-tiny")) {
            const bool event = std::string(argv[1]) == "--verify-event";
            const bool jitter = std::string(argv[1]) == "--verify-jitter";
            gst_init(&argc, &argv);
            auto expected = readPackets(argv[2]);
            const auto actual = readPackets(argv[3]);
            if (jitter)
                for (std::size_t i = 0; i < expected.size(); ++i)
                    if (i % 20 == 4) {
                        expected[i]->ptsNs += 500000;
                        expected[i]->dtsNs += 500000;
                    }
            if (std::string(argv[1]) == "--verify-tiny") {
                expected[4]->ptsNs = expected[3]->ptsNs + 11111;
                expected[4]->dtsNs = expected[3]->dtsNs + 11111;
            }
            if (event) {
                const auto source = expected;
                expected.clear();
                check(source.size() == 80, "event fixture must have 80 frames");
                for (int i = 20; i <= 110; ++i) {
                    auto p = std::make_shared<EncodedPacket>(*source[i % 80]);
                    p->ptsNs += (i / 80) * 4000000000LL - 1000000000LL;
                    p->dtsNs += (i / 80) * 4000000000LL - 1000000000LL;
                    expected.push_back(p);
                }
            }
            check(expected.size() == actual.size(), "remote packet count changed");
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto tolerance = std::string(argv[1]) == "--verify-tiny" ? 1000 : 0;
                check(std::abs(expected[i]->ptsNs - actual[i]->ptsNs) <= tolerance, "remote PTS changed beyond MP4 tick");
                check(std::abs(expected[i]->dtsNs - actual[i]->dtsNs) <= tolerance, "remote DTS changed beyond MP4 tick");
                check(expected[i]->keyframe == actual[i]->keyframe, "remote keyframe changed");
                check(pictures(expected[i]->data) == pictures(actual[i]->data), "remote picture payload changed");
            }
            std::cout << "PASS: " << actual.size() << " remote compressed pictures/PTS/DTS/keyframes preserved\n";
            return 0;
        }
        check(argc == 6, "Usage: test_http_recorder fixture output url token mode");
        const layer4::HttpRuntime httpRuntime;
        gst_init(&argc, &argv);
        const auto packets = readPackets(argv[1]);
        Config cfg{};
        cfg.outputRoot = argv[2];
        cfg.recordDestination = "http";
        cfg.recordServerUrl = argv[3];
        cfg.recordToken = argv[4];
        cfg.recordDeviceId = "firefly01";
        cfg.recordCameraId = "cam01";
        cfg.recordSessionId = "test_session.001";
        cfg.writerQueueMaxMessages = 1024;
        cfg.httpTimeoutSec = 2;
        cfg.writerEosTimeoutSec = 3;
        const std::string mode = argv[5];
        if (mode == "jitter")
            for (std::size_t i = 0; i < packets.size(); ++i)
                if (i % 20 == 4) {
                    packets[i]->ptsNs += 500000;
                    packets[i]->dtsNs += 500000;
                }
        if (mode == "tiny") {
            packets[4]->ptsNs = packets[3]->ptsNs + 11111;
            packets[4]->dtsNs = packets[3]->dtsNs + 11111;
        }
        const auto started = std::chrono::steady_clock::now();
        AsyncClipWriter writer(cfg);
        if (mode != "backlog") writer.start();
        auto submit = [&](std::uint64_t id) {
            const auto middle = packets.begin() + static_cast<std::ptrdiff_t>(packets.size() / 2);
            check(writer.beginClip(id, "h264", {packets.begin(), middle}), "begin rejected");
            for (auto it = middle; it != packets.end(); ++it) writer.pushPacket(id, *it);
            writer.endClip(id);
        };
        if (mode == "late_approval") {
            cfg.recordEnabled = 1;
            cfg.recordRingSec = 4;
            cfg.eventPreSec = 2;
            EncodedRecorder recorder(cfg, writer, "h264", 1);
            // The oversized prefix must never reach the muxer. Force a ring
            // rollover and then leave more than 8 MiB before the real video.
            for (int i = 0; i < 4; ++i) {
                auto prefix = std::make_shared<EncodedPacket>();
                prefix->data.resize(9U * 1024U * 1024U);
                prefix->keyframe = true;
                prefix->ptsNs = i * 1000000000LL;
                recorder.pushPacket(prefix);
                if (i == 0) {
                    check(recorder.stageEvent(99, 0), "could not stage oversized GOP");
                    check(!recorder.approveEvent(99, 0), "oversized GOP reached HTTP");
                    check(recorder.stageEvent(1, 0), "could not stage delayed approval");
                }
            }
            check(recorder.candidateHealthy(1), "rolling history dropped pending event");
            for (std::size_t i = 0; i < packets.size(); ++i) {
                auto packet = std::make_shared<EncodedPacket>(*packets[i]);
                packet->ptsNs += 4000000000LL;
                packet->dtsNs += 4000000000LL;
                recorder.pushPacket(packet);
                if (i == 42)
                    check(recorder.approveEvent(1, 6000000000LL), "late approval failed");
            }
            recorder.finish();
        } else if (mode == "event") {
            cfg.analysisTargetFps = 20.0;
            cfg.recordEnabled = 1;
            cfg.eventPreSec = cfg.eventPostSec = 2;
            cfg.recordRingSec = 4;
            cfg.recordSafetySec = 1;
            EventManager events(cfg);
            EncodedRecorder recorder(cfg, writer, "h264", 0);
            for (int i = 0; i < 160; ++i) {
                auto p = std::make_shared<EncodedPacket>(*packets[i % 80]);
                p->ptsNs += (i / 80) * 4000000000LL;
                p->dtsNs += (i / 80) * 4000000000LL;
                recorder.pushPacket(p);
                const bool motion = i == 15 || (i >= 65 && i <= 70);
                if (auto signal = events.process(motion, p->ptsNs, p->durationNs)) {
                    if (signal->type == EventSignal::Type::Start) recorder.startEvent(signal->eventId, signal->ptsNs);
                    else recorder.stopEvent(signal->eventId);
                }
            }
            recorder.finish();
        } else if (mode == "budget" || mode == "backlog" || mode == "ack_race") {
            if (mode == "backlog") {
                submit(1);
            } else if (mode == "ack_race") {
                submit(1);
                const auto root = fs::path(cfg.outputRoot).parent_path();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                while (!fs::exists(root / "ack-wait") && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                check(fs::exists(root / "ack-wait"), "receiver did not reach the acknowledgement barrier");
            }
            auto huge = std::make_shared<EncodedPacket>();
            huge->data.resize(33U * 1024U * 1024U);
            const auto begin = std::chrono::steady_clock::now();
            const std::uint64_t oversized = mode == "budget" ? 1 : 2;
            check(!writer.beginClip(oversized, "h264", {huge}), "unbounded packet accepted");
            check(std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(250),
                  "network enqueue blocked producer");
            if (mode == "ack_race") {
                check(writer.lostEvents() == 1, "backlog lost the earlier completing event");
                std::ofstream release(fs::path(cfg.outputRoot).parent_path() / "release-ack");
                check(release.good(), "cannot release acknowledgement barrier");
            } else {
                if (mode == "backlog") writer.start();
                submit(oversized + 1);
            }
        } else if (mode == "no_keyframe") {
            cfg.recordEnabled = 1;
            EncodedRecorder recorder(cfg, writer, "h264", 0);
            recorder.startEvent(1, 0);
            recorder.startEvent(1, 0);
            submit(2);
        } else if (mode == "abort") {
            check(writer.beginClip(1, "h264", packets), "abort fixture event rejected");
        } else {
            submit(1);
            if (mode == "recovery") {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                while (writer.lostEvents() == 0 && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                check(writer.lostEvents() > 0, "server failure was hidden");
                submit(2);
            }
        }
        writer.close();
        writer.close(); // Closing again must not repeat delivery outcomes.
        check(!writer.hasError(), "network failure killed the analysis worker");
        const bool clean = mode == "good" || mode == "event" || mode == "jitter" || mode == "tiny" ||
                           mode == "late_approval";
        const bool ready = clean ||
                           mode == "recovery" || mode == "budget" || mode == "backlog" ||
                           mode == "ack_race" || mode == "no_keyframe";
        const bool expectedUnconfirmed = mode == "ack_lost" || mode == "conflict";
        const unsigned losses = mode == "backlog" ? 2 : (clean ? 0 : 1);
        check(writer.sentEvents() == (ready ? 1U : 0U), "unexpected confirmed event count");
        check(writer.lostEvents() == losses, "missing or duplicate lost event outcome");
        if (mode != "stall")
            check(writer.unconfirmedEvents() == (expectedUnconfirmed ? 1U : 0U),
                  "unexpected unconfirmed event count");
        check(std::chrono::steady_clock::now() - started < std::chrono::seconds(12), "unbounded close");
        check(!fs::exists(cfg.outputRoot), "HTTP mode created a local video directory");
        std::cout << "PASS: HTTP " << mode << " confirmed=" << writer.sentEvents()
                  << " sender_failures=" << writer.lostEvents()
                  << " unconfirmed=" << writer.unconfirmedEvents() << " no local video files\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
