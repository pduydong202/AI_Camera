#pragma once

#include "layer4/video_delivery.hpp"

#include <curl/curl.h>

namespace layer4 {

inline std::string eventUploadUrl(const VideoDeliveryConfig& config,
                                  std::uint64_t eventId, const char* extension) {
    return config.serverUrl + "/v1/events/" + config.deviceId + "/" + config.cameraId + "/" +
           config.sessionId + "/" + std::to_string(eventId) + extension;
}

inline void configureDirectHttp(CURL* handle, const std::string& url) {
    curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(handle, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(handle, CURLOPT_PROXY, ""); // Camera uploads bypass ambient proxies.
}

} // namespace layer4
