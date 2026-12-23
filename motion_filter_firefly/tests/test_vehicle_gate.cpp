#include "layer3/vehicle_detector.hpp"
#include "layer3/vehicle_gate.hpp"
#include "layer3/vehicle_motion_crop.hpp"
#include "recorder.hpp"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

std::mutex detectorMutex;
std::condition_variable detectorChanged;
int detectorCalls = 0;
int releasedCalls = 0;

void release(int count) {
    {
        const std::lock_guard<std::mutex> lock(detectorMutex);
        releasedCalls = count;
    }
    detectorChanged.notify_all();
}

void require(bool success, const char* message) {
    if (!success)
        throw std::runtime_error(message);
}

void checkMotionCrop() {
    const float saturated = (127 - (-128)) * 0.00392157F;
    require(saturated > 1.0F && layer3::detectionConfidence(saturated) == 1.0F,
            "INT8 saturation lost the strongest detection");
    require(layer3::detectionConfidence(0.8F) == 0.8F &&
            layer3::detectionConfidence(std::numeric_limits<float>::infinity()) == 0.0F &&
            layer3::detectionConfidence(std::numeric_limits<float>::quiet_NaN()) == 0.0F,
            "Invalid class confidence");
    const cv::Size size(854, 480);
    const cv::Rect fullFrame(cv::Point(), size);
    cv::Mat mask(size, CV_8UC1, cv::Scalar(0));
    require(layer3::vehicleDetectionRegion(mask, size) == fullFrame, "Empty motion should use the full frame");

    const cv::Rect motion(790, 200, 40, 22);
    mask(motion).setTo(255);
    mask(cv::Rect(100, 300, 8, 8)).setTo(255);
    const auto region = layer3::vehicleDetectionRegion(mask, size);
    require(region == cv::Rect(630, 99, 224, 224), "Expected padded crop around the largest region at the right edge");

    const layer3::VehicleDetection detection{2, 0.8F, 0.75F, 0.5F, 0.9375F, 0.625F};
    const auto match = layer3::findVehicleMotionMatchInRegion(mask, {detection}, region, false);
    require(match && match->box == cv::Rect(798, 211, 42, 28), "Expected a matching snapshot box in full-frame coordinates");
    require(std::abs(match->detection.left * size.width - 798) < 0.001F &&
            std::abs(match->detection.top * size.height - 211) < 0.001F &&
            std::abs(match->detection.right * size.width - 840) < 0.001F &&
            std::abs(match->detection.bottom * size.height - 239) < 0.001F,
            "Expected normalized box in full-frame coordinates");

    mask(motion).setTo(0);
    require(!layer3::findVehicleMotionMatchInRegion(mask, {detection}, region, false),
            "Motion outside the crop must not approve the detected vehicle");
    mask(cv::Rect(10, 20, 600, 20)).setTo(255);
    require(layer3::vehicleDetectionRegion(mask, size) == fullFrame, "A square must not cut off wide motion");
    mask.setTo(0);
    const cv::Rect vehicle(300, 200, 220, 40);
    mask(cv::Rect(300, 200, 45, 40)).setTo(255);
    mask(cv::Rect(475, 205, 45, 30)).setTo(255);
    const auto merged = layer3::vehicleDetectionRegion(mask, size);
    require((merged & vehicle) == vehicle && merged != fullFrame, "Split motion truncated the vehicle");
}

void waitUntilCalled(int count) {
    std::unique_lock<std::mutex> lock(detectorMutex);
    require(detectorChanged.wait_for(lock, 2s, [&] { return detectorCalls >= count; }),
            "Detector was not called");
}

std::string eventTable(const fs::path& directory) {
    std::ifstream input(directory / "layer3_events.csv");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

} // namespace

namespace layer3 {

// A controllable detector exercises the real worker and recorder handoff without an NPU.
struct VehicleDetector::Impl {};
VehicleDetector::VehicleDetector(const std::string&, int, bool) {}
VehicleDetector::~VehicleDetector() = default;
const char* VehicleDetector::modelFamily() const noexcept { return "test"; }
std::vector<VehicleDetection> VehicleDetector::detect(const cv::Mat& rgb) {
    std::unique_lock<std::mutex> lock(detectorMutex);
    const auto call = ++detectorCalls;
    detectorChanged.notify_all();
    detectorChanged.wait(lock, [call] { return releasedCalls >= call; });
    if (call <= 2)
        return {{2, 0.95F, 0.0F, 0.0F, 1.0F, 1.0F}};
    if (call == 5 && rgb.size() == cv::Size(640, 320))
        return {{2, 0.9F, 0.05F, 0.1F, 0.075F, 0.15F}};
    return {};
}

} // namespace layer3

int main(int argc, char** argv) {
    try {
        require(argc == 2, "Expected a temporary output directory");
        checkMotionCrop();
        const fs::path output = argv[1];
        Config cfg{};
        cfg.outputRoot = output.string();
        cfg.recordEnabled = 1;
        cfg.recordRingSec = 5;
        cfg.writerQueueMaxMessages = 16;

        AsyncClipWriter writer(cfg);
        EncodedRecorder recorder(cfg, writer, "h264", 1);
        auto keyframe = std::make_shared<EncodedPacket>();
        keyframe->keyframe = true;
        keyframe->data = {0};
        recorder.pushPacket(keyframe);

        const cv::Mat y(8, 8, CV_8UC1, cv::Scalar(128));
        const cv::Mat uv(4, 4, CV_8UC2, cv::Scalar(128, 128));
        const cv::Mat zero(8, 8, CV_8UC1, cv::Scalar(0));
        cv::Mat motion = zero.clone();
        motion(cv::Rect(2, 2, 4, 4)).setTo(cv::Scalar(255));
        {
            layer3::VehicleGate gate(cfg, recorder, -1);
            gate.startEvent(1, 0);
            gate.observeFrame(0, y, uv, zero, 0);
            gate.observeFrame(100000000, y, uv, motion, 16);
            // Match at the end of the event while stopEvent is draining the result.
            std::thread unblock([] {
                std::this_thread::sleep_for(5ms);
                release(1);
            });
            gate.stopEvent(1, 110000000);
            unblock.join();

            gate.startEvent(2, 200000000);
            gate.observeFrame(200000000, y, uv, motion, 16);
            gate.stopEvent(2, 300000000);

            gate.startEvent(3, 400000000);
            release(3);
            for (int frame = 0; frame < 5; ++frame) {
                gate.observeFrame(400000000 + frame * 40000000, y, uv, motion, 16);
                std::this_thread::sleep_for(5ms);
            }
            waitUntilCalled(3);
            gate.stopEvent(3, 600000000);

            cv::Mat wideY(320, 640, CV_8UC1, cv::Scalar(128));
            cv::Mat wideUV(160, 320, CV_8UC2, cv::Scalar(128, 128));
            cv::Mat split(320, 640, CV_8UC1, cv::Scalar(0));
            split(cv::Rect(550, 200, 30, 20)).setTo(255);
            split(cv::Rect(32, 32, 16, 16)).setTo(255);
            release(10);
            gate.startEvent(4, 700000000);
            gate.observeFrame(700000000, wideY, wideUV, split, cv::countNonZero(split));
            gate.stopEvent(4, 800000000);
            split(cv::Rect(32, 32, 16, 16)).setTo(0);
            split(cv::Rect(32, 32, 3, 5)).setTo(255);
            gate.startEvent(5, 900000000);
            gate.observeFrame(900000000, wideY, wideUV, split, cv::countNonZero(split));
            gate.stopEvent(5, 1000000000);
            require(detectorCalls == 6, "Noise below 16 pixels triggered another inference");
            gate.startEvent(6, 1100000000);
            gate.observeFrame(1100000000, y, uv, motion, 16);
            waitUntilCalled(7);
            gate.setSampleFps(2.0);
            for (int frame = 1; frame <= 8; ++frame) {
                gate.observeFrame(1100000000 + frame * 50000000, y, uv, motion, 16);
                std::this_thread::sleep_for(5ms);
            }
            gate.setSampleFps(5.0);
            gate.observeFrame(1550000000, y, uv, motion, 16);
            gate.stopEvent(6, 1600000000);
        }
        const auto table = eventTable(output);
        require(table.find("4,approved,vehicle_overlaps_motion,1\n") != std::string::npos,
                "Full-frame retry did not recover the second motion region as one sample");
        require(detectorCalls == 8 && table.find("6,insufficient,too_few_inferences,2\n") != std::string::npos,
                "Dynamic Layer 3 interval lost the last sample or ignored recovery");
        require(table.find("1,approved,vehicle_overlaps_motion,1\n") != std::string::npos,
                "Empty mask consumed the sampling slot or stop discarded the last match");
        require(table.find("2,insufficient,inference_timeout,0\n") != std::string::npos,
                "Missing bounded timeout verdict");
        require(table.find("3,insufficient,too_few_inferences,1\n") != std::string::npos,
                "Late result was applied to the following event");
        std::cout << "PASS: motion crop geometry, eligible frames, final inference drain and stale result isolation\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
