#include "config.hpp"
#include "redact.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;

void check(bool v, const char* why) {
    if (!v)
        throw std::runtime_error(why);
}

std::string replace(const std::string& text, const std::string& key, const std::string& value) {
    std::istringstream in(text);
    std::string line, out;
    bool found = false;
    while (std::getline(in, line)) {
        if (line.rfind(key + ":", 0) == 0) {
            found = true;
            if (!value.empty())
                out += key + ": " + value + '\n';
        } else
            out += line + '\n';
    }
    check(found, "Fixture key not found");
    return out;
}

int main(int argc, char** argv) {
    try {
        check(argc == 3, "Usage: test_config config.yaml temporary_dir");
        const auto good = loadConfig(argv[1]);
        const auto cameras = loadCameras(argv[1]);
        check(good.analysisTargetFps > 0 && !cameras.empty(), "Valid config failed");
        std::ifstream f(argv[1]);
        std::ostringstream content;
        content << f.rdbuf();
        const auto text = content.str();
        const fs::path dir = argv[2];
        fs::create_directories(dir);
        const auto governorPath = dir / "governor.yaml";
        {
            std::ofstream out(governorPath);
            out << replace(replace(replace(text, "governor_enabled", ""),
                                   "governor_soc_limit_c", ""), "governor_ram_limit_pct", "");
        }
        const auto legacyGovernor = loadConfig(governorPath.string());
        check(legacyGovernor.governorEnabled && legacyGovernor.governorSocLimitC == 75 &&
              legacyGovernor.governorRamLimitPct == 85, "Missing Layer 0 defaults");
        {
            std::ofstream out(governorPath);
            out << replace(replace(replace(text, "governor_enabled", "0"),
                                   "governor_soc_limit_c", "70"), "governor_ram_limit_pct", "80");
        }
        const auto modified = loadConfig(governorPath.string());
        check(!modified.governorEnabled && modified.governorSocLimitC == 70 &&
              modified.governorRamLimitPct == 80, "Layer 0 configuration ignored");
        const auto layer3_path = dir / "layer3_rate.yaml";
        {
            std::ofstream out(layer3_path);
            out << replace(text, "layer3_sample_fps", "");
        }
        check(loadConfig(layer3_path.string()).layer3SampleFps == 5.0,
              "Legacy Layer 3 sampling default changed");
        {
            std::ofstream out(layer3_path);
            out << replace(text, "layer3_sample_fps", "7.5");
        }
        const auto configured = loadConfig(layer3_path.string());
        std::ostringstream settings;
        writeRuntimeSettings(configured, settings);
        check(configured.layer3SampleFps == 7.5 &&
                  settings.str().find("layer3_sample_fps\t7.5\n") != std::string::npos,
              "Layer 3 sampling rate is not configurable or logged");
        const fs::path legacyPath = dir / "legacy_illumination.yaml";
        {
            std::ofstream out(legacyPath);
            const bool hasLegacyKey = text.rfind("l1_illumination_mode:", 0) == 0 ||
                                      text.find("\nl1_illumination_mode:") != std::string::npos;
            out << (hasLegacyKey ? replace(text, "l1_illumination_mode", "2")
                                 : text + "\nl1_illumination_mode: 2\n");
        }
        const auto legacy = loadConfig(legacyPath.string());
        check(legacy.l1OpenKernelSize == good.l1OpenKernelSize &&
                  legacy.l2HistoryFrames == good.l2HistoryFrames &&
                  legacy.l3LocationNeighborhoodSize == good.l3LocationNeighborhoodSize &&
                  legacy.eventMinValidRatio == good.eventMinValidRatio &&
                  legacy.recordDestination == good.recordDestination,
              "Retired illumination mode changed the loaded configuration");
        unsigned rejected = 0;
        auto reject = [&](const std::string& value, bool camera = false) {
            const auto path = dir / ("bad" + std::to_string(rejected) + ".yaml");
            {
                std::ofstream out(path);
                out << value;
            }
            bool failed = false;
            try {
                loadConfig(path.string());
                if (camera)
                    loadCameras(path.string());
            } catch (const std::exception&) {
                failed = true;
            }
            check(failed, "Invalid config was accepted");
            ++rejected;
        };
        reject(replace(text, "analysis_target_fps", ""));
        reject(replace(text, "analysis_target_fps", ".Nan"));
        reject(replace(text, "governor_enabled", "2"));
        reject(replace(text, "l4_store_forward_enabled", "2"));
        reject(replace(text, "l4_spool_root", "\"relative\""));
        reject(replace(text, "l4_spool_max_mib", "0"));
        reject(replace(text, "l4_upload_concurrency", "0"));
        reject(replace(text, "l4_retry_max_sec", "1"));
        reject(replace(text, "governor_soc_limit_c", ".Nan"));
        reject(replace(text, "governor_ram_limit_pct", "100"));
        reject(replace(text, "governor_ram_limit_pct", "-1"));
        reject(replace(text, "layer3_sample_fps", "0"));
        reject(replace(text, "analysis_max_width", "854.5"));
        reject(replace(text, "record_enabled", "0.5"));
        reject(replace(text, "record_enabled", "2"));
        reject(replace(text, "stats_interval_sec", "0"));
        reject(replace(text, "rtsp_retry_max_sec", "0.5"));
        reject(replace(text, "main_cpu_list", "\"4-3\""));
        reject(replace(text, "l1_history_frames", "0"));
        reject(replace(text, "l1_var_threshold", "0.0"));
        reject(replace(text, "l1_learning_rate", "1.1"));
        reject(replace(text, "l1_opencl_enabled", "2"));
        reject(replace(text, "l1_open_kernel_size", "2"));
        reject(replace(text, "l2_history_frames", "-1"));
        reject(replace(text, "l2_repeat_neighborhood_size", "0"));
        reject(replace(text, "l3_location_neighborhood_size", "4"));
        reject(replace(text, "component_connectivity", "6"));
        reject(replace(text, "rtsp_watchdog_poll_ms", "0"));
        reject(replace(text, "rtsp_retry_multiplier", "0.5"));
        reject(replace(text, "source_poll_timeout_ms", "20000"));
        reject(replace(text, "offline_sampling_tolerance_ms", "50.0"));
        reject(replace(
            replace(replace(text, "gst_queue_max_buffers", "0"), "gst_queue_max_bytes", "0"),
            "gst_queue_max_time_ms", "0"));
        reject(replace(text, "writer_appsrc_max_bytes", "0"));
        reject(replace(text, "writer_eos_timeout_sec", "20.0"));
        reject(replace(text, "record_destination", "\"ftp\""));
        reject(replace(text, "record_device_id", "\"../bad\""));
        reject(replace(text, "record_token_env", "\"BAD-NAME\""));
        reject(replace(text, "record_ring_max_mib", "0"));
        reject(replace(text, "writer_queue_max_mib", "1025"));
        reject(replace(text, "http_buffer_max_mib", "0"));
        reject(replace(text, "http_fragment_ms", "0"));
        reject(replace(text, "http_timeout_sec", "1.0"));
        reject(replace(text, "rtsp_shutdown_timeout_sec", "20.0"));
        reject(replace(text, "validation_enabled", "1"));
        reject(replace(text, "status_interval_sec", "0"));
        reject(replace(text, "system_sample_interval_sec", "0"));
        reject(replace(text, "affinity_snapshot_after_sec", "-1"));
        reject(replace(text, "launcher_poll_ms", "11000"));
        reject(replace(text, "evidence_sample_clip_count", "-1"));
        reject(replace(text, "evidence_sample_max_mib", "-1"));
        reject(text + "typo_key: 1\n");
        reject(text + "analysis_target_fps: 20.0\n");
        const std::string duplicate = "  - { id: " + cameras[0].id +
                                      ", url_env: TEST_RTSP, codec: h264, gop_hint_sec: 0.0 }\n";
        reject(text + duplicate, true);
        reject(text + "  - { id: extra, url_env: TEST_RTSP, codec: invalid, gop_hint_sec: 0.0 }\n",
               true);
        check(redactUris("rtsp://alice:secret@host/cam") == "rtsp://***@host/cam",
              "URI credentials leaked");
        check(redactUris("rtsp://host/cam") == "rtsp://host/cam", "Plain URI changed");
        const auto masked = redactUris("one rtsp://a:secret@host/cam two rtsps://b:other@host/cam");
        check(masked.find("secret") == std::string::npos &&
                  masked.find("other") == std::string::npos,
              "Multiple credentials leaked");
        std::cout << "PASS: config/camera schema and legacy key, " << rejected
                  << " invalid cases rejected, URL credentials redacted\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
