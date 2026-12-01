#include "motion_pipeline.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool valid, const char* message) {
    if (!valid)
        throw std::runtime_error(message);
}

void compare(const cv::Mat& a, const cv::Mat& b,
             const char* mismatch = "Configured sparse/full mask mismatch") {
    require(a.size() == b.size() && a.type() == b.type(), "Mask shape/type changed");
    require(cv::norm(a, b, cv::NORM_INF) == 0, mismatch);
}

cv::Mat makeLightingBackground(cv::Size size) {
    cv::Mat texture(size, CV_8U);
    for (int y = 0; y < size.height; ++y) {
        auto* row = texture.ptr<unsigned char>(y);
        for (int x = 0; x < size.width; ++x) {
            // Keep texture visible through either gain change, without clipping.
            row[x] = static_cast<unsigned char>(83 + 4 * ((x / 4 + 3 * (y / 3)) % 11));
        }
    }
    return texture;
}

cv::Mat relightLocally(const cv::Mat& texture, cv::Point center, double gainChange,
                      cv::Size radius = {13, 10}, double feather = 1.0 / 3.0) {
    cv::Mat frame = texture.clone();
    for (int y = 0; y < frame.rows; ++y) {
        const double dy = static_cast<double>(y - center.y) / radius.height;
        auto* row = frame.ptr<unsigned char>(y);
        for (int x = 0; x < frame.cols; ++x) {
            const double dx = static_cast<double>(x - center.x) / radius.width;
            const double strength = std::clamp((1.0 - dx * dx - dy * dy) / feather, 0.0, 1.0);
            row[x] = cv::saturate_cast<unsigned char>(row[x] * (1.0 + gainChange * strength));
        }
    }
    return frame;
}

void checkLocalizedLighting(Config cfg, double gainChange, cv::Range lumaRange = {0, 256}) {
    const cv::Size size(160, 96);
    cfg.startupWarmupSec = 0.0;
    cfg.eventMinValidRatio = 0.005;
    cfg.l1LearningRate = 0;
    cfg.l1OpenKernelSize = 3;
    cfg.l1IlluminationMode = 0;
    MotionPipeline original(cfg, 20, size, lumaRange);
    cfg.l1IlluminationMode = 1;
    MotionPipeline observe(cfg, 20, size, lumaRange);
    cfg.l1IlluminationMode = 2;
    MotionPipeline filter(cfg, 20, size, lumaRange);

    const auto encodeLuma = [lumaRange](const cv::Mat& fullRange) {
        cv::Mat encoded;
        fullRange.convertTo(encoded, CV_8U, (lumaRange.size() - 1) / 255.0, lumaRange.start);
        return encoded;
    };
    const cv::Mat texture = makeLightingBackground(size);
    const cv::Mat initial = encodeLuma(texture);
    for (auto* pipeline : {&original, &observe, &filter})
        pipeline->process(initial, 0);

    bool originalFired = false;
    for (int frameIndex = 1; frameIndex <= 8; ++frameIndex) {
        // The feathered patch straddles grid boundaries. Its area is a minority
        // of each nearby coarse tile, so a whole-tile median misses the change.
        const cv::Point center(90 + 2 * frameIndex, 47);
        const bool hasObject = frameIndex > 4;
        const cv::Rect object(center.x - 13 + frameIndex, center.y - 5, 14, 11);
        cv::Mat frame = relightLocally(texture, center, gainChange);
        if (hasObject)
            cv::rectangle(frame, object, cv::Scalar(22), cv::FILLED);
        frame = encodeLuma(frame);
        const auto pts = static_cast<std::int64_t>(frameIndex) * 50000000;
        cv::Mat baselineMasks[4], observedMasks[4], filteredMasks[4];
        const auto baseline = original.process(frame, pts, &baselineMasks[0], &baselineMasks[1],
                                               &baselineMasks[2], &baselineMasks[3]);
        const auto observed = observe.process(frame, pts, &observedMasks[0], &observedMasks[1],
                                              &observedMasks[2], &observedMasks[3]);
        const auto filtered = filter.process(frame, pts, &filteredMasks[0], &filteredMasks[1],
                                             &filteredMasks[2], &filteredMasks[3]);
        for (int stage = 0; stage < 4; ++stage)
            compare(baselineMasks[stage], observedMasks[stage], "Observation changed a pipeline mask");
        for (int stage = 0; stage < 3; ++stage)
            compare(baselineMasks[stage], filteredMasks[stage], "Illumination changed L1/L2/L3");
        require(baseline.hasValidMotion == observed.hasValidMotion &&
                    baseline.validPixels == observed.validPixels,
                "Observation changed the live event decision");
        require(observed.illuminationWouldSuppressMotion ==
                    (baseline.hasValidMotion && !filtered.hasValidMotion),
                "Observation disagrees with the experimental filter decision");
        cv::Mat added;
        cv::bitwise_not(baselineMasks[3], added);
        cv::bitwise_and(added, filteredMasks[3], added);
        require(cv::countNonZero(added) == 0 && (!filtered.hasValidMotion || baseline.hasValidMotion) &&
                    cv::countNonZero(filteredMasks[3]) == filtered.validPixels,
                "Illumination added foreground or reported an inconsistent mask");
        if (hasObject) {
            if (!filtered.hasValidMotion ||
                cv::countNonZero(filteredMasks[3](object)) * 5 < object.area() * 3)
                std::cerr << "Mixed gain=" << gainChange << " frame=" << frameIndex
                          << " motion=" << filtered.hasValidMotion
                          << " object_pixels=" << cv::countNonZero(filteredMasks[3](object))
                          << '/' << object.area() << '\n';
            require(filtered.hasValidMotion &&
                        cv::countNonZero(filteredMasks[3](object)) * 5 >= object.area() * 3,
                    "Filter lost most of a small object crossing the relit region");
        } else {
            originalFired |= baseline.hasValidMotion;
            if (filtered.hasValidMotion)
                std::cerr << "Localized gain=" << gainChange << " frame=" << frameIndex
                          << " baseline_valid=" << baseline.validPixels
                          << " filtered_valid=" << filtered.validPixels << '\n';
            require(!filtered.hasValidMotion, "Localized lighting still triggered a motion event");
        }
    }
    require(originalFired, "Localized test lighting did not trigger the original pipeline");
}

void checkBorderlineMotionWithLocalizedLighting(Config cfg) {
    const cv::Size size(160, 96);
    const cv::Mat texture = makeLightingBackground(size);
    const cv::Rect object(18, 28, 32, 25);
    cv::Mat frame = relightLocally(texture, cv::Point(92, 47), 0.42);
    cv::rectangle(frame, object, cv::Scalar(22), cv::FILLED);
    cfg.startupWarmupSec = 0.0;
    cfg.eventMinValidRatio = 0.005;
    cfg.l1LearningRate = 0;
    cfg.l1OpenKernelSize = 3;
    cfg.l1IlluminationMode = 1;
    MotionPipeline probe(cfg, 20, size);
    probe.process(texture, 0);
    const auto measured = probe.process(frame, 50000000);
    require(measured.hasValidMotion && measured.validIlluminationPixels > 0 &&
                measured.validIlluminationPixels * 3 < measured.validPixels,
            "Borderline fixture must have a small separate illumination component");

    // Place the event threshold between the original and light-subtracted areas.
    // This isolates the decision near the threshold from the synthetic pixel sizes.
    const double ratioAfterSubtraction =
        static_cast<double>(measured.validPixels - measured.validIlluminationPixels) / size.area();
    cfg.eventMinValidRatio = (measured.validRatio + ratioAfterSubtraction) / 2.0;
    MotionPipeline observe(cfg, 20, size);
    cfg.l1IlluminationMode = 2;
    MotionPipeline filter(cfg, 20, size);
    observe.process(texture, 0);
    filter.process(texture, 0);
    cv::Mat filteredMask;
    const auto observed = observe.process(frame, 50000000);
    const auto filtered = filter.process(frame, 50000000, nullptr, nullptr, nullptr, &filteredMask);
    require(observed.hasValidMotion && observed.validPixels == measured.validPixels &&
                ratioAfterSubtraction < cfg.eventMinValidRatio,
            "Borderline fixture must cross the threshold after ordinary light subtraction");
    require(filtered.hasValidMotion && !observed.illuminationWouldSuppressMotion &&
                cv::countNonZero(filteredMask(object)) * 5 >= object.area() * 3,
            "Small separate illumination component cancelled a borderline real event");
}

void checkWeakMotionAcrossSoftShadow(Config cfg) {
    const cv::Size size(320, 180);
    cfg.startupWarmupSec = 0;
    cfg.eventMinValidRatio = 0.005;
    cfg.l1LearningRate = 0;
    cfg.l1OpenKernelSize = 3;
    cfg.l1IlluminationMode = 0;
    MotionPipeline original(cfg, 20, size);
    cfg.l1IlluminationMode = 2;
    MotionPipeline filter(cfg, 20, size);

    cv::Mat texture(size, CV_8U);
    for (int y = 0; y < size.height; ++y) {
        auto* row = texture.ptr<unsigned char>(y);
        for (int x = 0; x < size.width; ++x)
            row[x] = static_cast<unsigned char>(70 + 5 * ((x / 7 + 3 * (y / 5)) % 17));
    }
    original.process(texture, 0);
    filter.process(texture, 0);
    for (int i = 1; i <= 16; ++i) {
        const cv::Point center(185 + 3 * i, 98);
        cv::Mat frame = relightLocally(texture, center, -0.42, {30, 20}, 3.0);
        const bool hasObject = i > 8;
        if (hasObject) {
            const cv::Rect object(center.x - 18 + i / 2, 88, 29, 22);
            cv::rectangle(frame, object, cv::Scalar(37), cv::FILLED);
        }
        const auto pts = static_cast<std::int64_t>(i) * 50000000;
        const auto baseline = original.process(frame, pts);
        const auto filtered = filter.process(frame, pts);
        require(baseline.hasValidMotion == hasObject, "Soft-shadow fixture must open only for the object");
        require(filtered.hasValidMotion == baseline.hasValidMotion,
                "Soft shadow hid a real object with weak foreground");
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "Expected config.yaml");
        auto cfg = loadConfig(argv[1]);
        cv::setNumThreads(1);
        const cv::Size size(160, 96);
        cfg.l1LearningRate = 0;
        cfg.l1OpenKernelSize = 1;
        MotionPipeline noOpening(cfg, 20, size);
        auto openedCfg = cfg;
        openedCfg.l1OpenKernelSize = 3;
        MotionPipeline opening(openedCfg, 20, size);
        const cv::Mat black = cv::Mat::zeros(size, CV_8U);
        noOpening.process(black, 0);
        opening.process(black, 0);
        cv::Mat dot = black.clone();
        dot.at<unsigned char>(48, 80) = 255;
        cv::Mat rawMask, openedMask;
        noOpening.process(dot, 50000000, &rawMask);
        opening.process(dot, 50000000, &openedMask);
        require(cv::countNonZero(rawMask) == 1, "YAML kernel=1 must keep isolated foreground");
        require(cv::countNonZero(openedMask) == 0,
                "Default kernel=3 must remove isolated foreground");

        auto lightCfg = cfg;
        lightCfg.startupWarmupSec = 0.0;
        lightCfg.l1OpenKernelSize = 3;
        lightCfg.l1IlluminationMode = 0;
        MotionPipeline original(lightCfg, 20, size);
        lightCfg.l1IlluminationMode = 1;
        MotionPipeline observe(lightCfg, 20, size);
        lightCfg.l1IlluminationMode = 2;
        MotionPipeline filter(lightCfg, 20, size);
        cv::Mat texture(size, CV_8U);
        for (int y = 0; y < texture.rows; ++y)
            for (int x = 0; x < texture.cols; ++x)
                texture.at<unsigned char>(y, x) = 55 + 5 * ((x / 4 + y / 3) % 12);
        for (auto* pipeline : {&original, &observe, &filter})
            pipeline->process(texture, 0);
        cv::Mat relit = texture.clone();
        relit(cv::Rect(0, 0, 96, 96)) += 25;
        const auto baselineLight = original.process(relit, 50000000);
        const auto observedLight = observe.process(relit, 50000000);
        const auto filteredLight = filter.process(relit, 50000000);
        require(baselineLight.hasValidMotion && observedLight.hasValidMotion &&
                    baselineLight.validPixels == observedLight.validPixels,
                "Observation mode changed the event decision");
        require(observedLight.l1IlluminationPixels > 0 &&
                    filteredLight.l1IlluminationPixels == observedLight.l1IlluminationPixels &&
                    observedLight.illuminationWouldSuppressMotion && !filteredLight.hasValidMotion &&
                    filteredLight.l1Pixels == baselineLight.l1Pixels &&
                    filteredLight.l2RepeatEvidencePixels == baselineLight.l2RepeatEvidencePixels,
                "Lighting evidence must affect only the final decision in filter mode");
        // Real structure changes inside the same illuminated region must survive.
        cv::rectangle(relit, cv::Rect(45, 31, 13, 13), cv::Scalar(18), cv::FILLED);
        cv::Mat filteredMask;
        const auto baselineMixed = original.process(relit, 100000000);
        const auto mixed = filter.process(relit, 100000000, nullptr, nullptr, nullptr, &filteredMask);
        require(mixed.hasValidMotion && filteredMask.at<unsigned char>(37, 51) == 255,
                "Filter removed local object during simultaneous illumination change");
        require(mixed.validPixels == cv::countNonZero(filteredMask) &&
                    mixed.validPixels <= baselineMixed.validPixels &&
                    mixed.l3RainNoisePixels == baselineMixed.l3RainNoisePixels,
                "Lighting must not add foreground or change the L3 evidence");

        checkLocalizedLighting(cfg, 0.42);
        checkLocalizedLighting(cfg, -0.42);
        checkLocalizedLighting(cfg, 0.42, {16, 236});
        checkLocalizedLighting(cfg, -0.42, {16, 236});
        checkBorderlineMotionWithLocalizedLighting(cfg);
        checkWeakMotionAcrossSoftShadow(cfg);

        cfg.l1HistoryFrames = 37;
        cfg.l2HistoryFrames = 0;
        MotionPipeline coupled(cfg, 20, size);
        require(coupled.mogHistory() == 37 && coupled.l2HistoryFrames() == 37,
                "History coupling lost");
        cfg.l2HistoryFrames = 19;
        cfg.l2RepeatNeighborhoodSize = 5;
        cfg.l3LocationNeighborhoodSize = 5;
        cfg.componentConnectivity = 4;
        cfg.analysisSparseL3Enabled = 1;
        MotionPipeline sparse(cfg, 20, size);
        cfg.analysisSparseL3Enabled = 0;
        MotionPipeline full(cfg, 20, size);
        require(sparse.l2HistoryFrames() == 19, "Independent L2 history ignored");
        // Changes of neighborhood size must also hold at image/ROI boundaries.
        for (int index = 0; index < 180; ++index) {
            cv::Mat frame = black.clone();
            if (index > 4 && index % 30 < 24) {
                const int x = (index * 3) % (size.width - 12);
                cv::rectangle(frame, cv::Rect(x, index % (size.height - 10), 12, 10),
                              cv::Scalar(240), cv::FILLED);
            }
            cv::Mat a[4], b[4];
            const auto pts = static_cast<std::int64_t>(index) * 50000000;
            const auto ra = sparse.process(frame, pts, &a[0], &a[1], &a[2], &a[3]);
            const auto rb = full.process(frame, pts, &b[0], &b[1], &b[2], &b[3]);
            for (int mask = 0; mask < 4; ++mask)
                compare(a[mask], b[mask]);
            require(ra.hasValidMotion == rb.hasValidMotion && ra.validPixels == rb.validPixels &&
                        ra.l3RainNoisePixels == rb.l3RainNoisePixels,
                    "Configured sparse/full result mismatch");
        }
        std::cout << "PASS: configured morphology/history, localized illumination, and "
                     "180-frame nondefault neighborhood ROI parity\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
