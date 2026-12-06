cmake_minimum_required(VERSION 3.20)
cmake_policy(SET CMP0135 NEW)
project(nuc_display VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Platform selection
option(PLATFORM_RPI "Build for Raspberry Pi (V4L2 M2M video backend)" OFF)

# Add compiler warnings
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Wpedantic")

find_package(PkgConfig REQUIRED)

include(FetchContent)
FetchContent_Declare(
    json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
)
FetchContent_MakeAvailable(json)

# QR Code Generator (Nayuki)
FetchContent_Declare(
    qrcodegen
    URL https://github.com/nayuki/QR-Code-generator/archive/refs/tags/v1.8.0.tar.gz
    URL_HASH SHA256=2ec0a4d33d6f521c942eeaf473d42d5fe139abcfa57d2beffe10c5cf7d34ae60
)
FetchContent_GetProperties(qrcodegen)
if(NOT qrcodegen_POPULATED)
    FetchContent_Populate(qrcodegen)
    add_library(qrcodegen STATIC
        ${qrcodegen_SOURCE_DIR}/cpp/qrcodegen.cpp
    )
    target_include_directories(qrcodegen PUBLIC ${qrcodegen_SOURCE_DIR}/cpp)
endif()

# Core Graphics (common to both platforms)
pkg_check_modules(DRM REQUIRED libdrm)
pkg_check_modules(GBM REQUIRED gbm)
pkg_check_modules(EGL REQUIRED egl)
pkg_check_modules(GLESv2 REQUIRED glesv2)

# Platform-specific: Hardware Video Acceleration
if(NOT PLATFORM_RPI)
    pkg_check_modules(VA REQUIRED libva)
    pkg_check_modules(VA_DRM REQUIRED libva-drm)
endif()

# FFmpeg for Video and Audio Containers
pkg_check_modules(AVFORMAT REQUIRED libavformat)
pkg_check_modules(AVCODEC REQUIRED libavcodec)
pkg_check_modules(SWSCALE REQUIRED libswscale)
pkg_check_modules(SWRESAMPLE REQUIRED libswresample)
pkg_check_modules(AVUTIL REQUIRED libavutil)

# Audio
pkg_check_modules(ALSA REQUIRED alsa)

# Fonts & Text
pkg_check_modules(FREETYPE REQUIRED freetype2)
pkg_check_modules(HARFBUZZ REQUIRED harfbuzz)

# Image Decoders
pkg_check_modules(LIBJPEG libjpeg)
if(NOT LIBJPEG_FOUND)
    # Buildroot's libjpeg doesn't ship a .pc file — find it directly
    find_library(LIBJPEG_LIBRARIES NAMES jpeg REQUIRED)
    find_path(LIBJPEG_INCLUDE_DIRS jpeglib.h REQUIRED)
endif()
pkg_check_modules(LIBPNG REQUIRED libpng)

# Networking
pkg_check_modules(CURL REQUIRED libcurl)

# Concurrency support
find_package(Threads REQUIRED)

include_directories(
    ${DRM_INCLUDE_DIRS}
    ${GBM_INCLUDE_DIRS}
    ${EGL_INCLUDE_DIRS}
    ${GLESv2_INCLUDE_DIRS}
    ${AVFORMAT_INCLUDE_DIRS}
    ${AVCODEC_INCLUDE_DIRS}
    ${SWSCALE_INCLUDE_DIRS}
    ${SWRESAMPLE_INCLUDE_DIRS}
    ${AVUTIL_INCLUDE_DIRS}
    ${ALSA_INCLUDE_DIRS}
    ${FREETYPE_INCLUDE_DIRS}
    ${HARFBUZZ_INCLUDE_DIRS}
    ${LIBJPEG_INCLUDE_DIRS}
    ${LIBPNG_INCLUDE_DIRS}
    ${CURL_INCLUDE_DIRS}
    src
    ${CMAKE_CURRENT_BINARY_DIR}
)

# Generate C++ Header for weather fragment shader
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/weather.frag"
)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/core/weather.frag" WEATHER_SHADER_CONTENT)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/weather_shader_gen.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/weather_shader_gen.hpp"
    @ONLY
)

# Generate C++ Header for Web Console HTML/CSS/JS asset
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/web/index.html"
)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/assets/web/index.html" WEB_CONSOLE_CONTENT)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/modules/web_console_gen.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/web_console_gen.hpp"
    @ONLY
)

if(NOT PLATFORM_RPI)
    include_directories(${VA_INCLUDE_DIRS})
endif()

# Coverage flags must be declared before targets are defined
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(STATUS "Debug build: enabling coverage flags")
    add_compile_options(--coverage)
    add_link_options(--coverage)
endif()

# Unified video decoder source (VA-API on NUC, V4L2 M2M on RPi via #ifdef PLATFORM_RPI)
set(VIDEO_DECODER_SRC src/modules/video_decoder.cpp)

# Core Source Files
set(SRC_FILES
    src/main.cpp
    src/core/display_manager.cpp
    src/core/renderer.cpp
    src/modules/image_loader.cpp
    src/modules/text_renderer.cpp
    ${VIDEO_DECODER_SRC}
    src/modules/container_reader.cpp
    src/modules/weather_module.cpp
    src/modules/config_module.cpp
    src/modules/config_validator.cpp
    src/modules/stock_module.cpp
    src/modules/screenshot_module.cpp
    src/modules/news_module.cpp
    src/modules/input_module.cpp
    src/modules/camera_module.cpp
    src/modules/performance_monitor.cpp
    src/modules/http_server_module.cpp
)

add_executable(nuc_display ${SRC_FILES})

# Propagate PLATFORM_RPI as a compile definition
if(PLATFORM_RPI)
    target_compile_definitions(nuc_display PRIVATE PLATFORM_RPI=1)
endif()

target_link_libraries(nuc_display
    ${DRM_LIBRARIES}
    ${GBM_LIBRARIES}
    ${EGL_LIBRARIES}
    ${GLESv2_LIBRARIES}
    ${AVFORMAT_LIBRARIES}
    ${AVCODEC_LIBRARIES}
    ${SWSCALE_LIBRARIES}
    ${SWRESAMPLE_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    ${ALSA_LIBRARIES}
    ${FREETYPE_LIBRARIES}
    ${HARFBUZZ_LIBRARIES}
    ${LIBJPEG_LIBRARIES}
    ${LIBPNG_LIBRARIES}
    ${CURL_LIBRARIES}
    nlohmann_json::nlohmann_json
    qrcodegen
    Threads::Threads
    m
)

if(NOT PLATFORM_RPI)
    target_link_libraries(nuc_display ${VA_LIBRARIES} ${VA_DRM_LIBRARIES})
endif()

# --- Testing and Coverage ---
enable_testing()


add_subdirectory(tests)

# Screenshot Tool
add_executable(screenshot_tool src/screenshot_tool.cpp)
