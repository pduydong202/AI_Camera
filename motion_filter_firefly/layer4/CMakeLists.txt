find_package(Threads REQUIRED)
pkg_check_modules(LAYER4_CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(LAYER4_GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-1.0 gstreamer-app-1.0)

add_library(layer4_video_delivery STATIC
  src/spool.cpp
  src/video_delivery.cpp
  src/http_upload.cpp
  src/snapshot_delivery.cpp)
target_include_directories(layer4_video_delivery PUBLIC include PRIVATE ../include)
target_compile_features(layer4_video_delivery PUBLIC cxx_std_17)
target_link_libraries(layer4_video_delivery PRIVATE PkgConfig::LAYER4_CURL PkgConfig::LAYER4_GSTREAMER Threads::Threads)
target_compile_options(layer4_video_delivery PRIVATE -Wall -Wextra -Wpedantic $<$<CONFIG:Release>:-O3>)
