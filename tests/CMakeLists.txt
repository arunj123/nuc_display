include(FetchContent)
FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG        v1.14.0
)
# For Windows: do not change the default runtime library
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Common test include directories
set(TEST_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}
)

# --- ThreadPool Tests ---
add_executable(test_utils test_utils.cpp)
target_include_directories(test_utils PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_utils GTest::gtest_main)
add_test(NAME UtilsTests COMMAND test_utils)

# --- Module Tests ---
# Note: Testing modules that depend on hardware (DRM, VA-API) is tricky.
# We will focus on logic and state for now.
add_executable(test_modules 
    test_modules.cpp 
    stubs_alsa.cpp
    ../src/modules/image_loader.cpp 
    ../src/modules/text_renderer.cpp
    ../src/modules/weather_module.cpp
    ../src/modules/news_module.cpp
    ../src/modules/config_module.cpp
    ../src/modules/config_validator.cpp
    ../src/modules/stock_module.cpp
    ../src/modules/input_module.cpp
    ../src/modules/http_server_module.cpp
    ../src/modules/container_reader.cpp
    ../src/core/renderer.cpp
)
target_include_directories(test_modules PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_modules 
    GTest::gmock_main
    ${FREETYPE_LIBRARIES}
    ${HARFBUZZ_LIBRARIES}
    ${LIBJPEG_LIBRARIES}
    ${LIBPNG_LIBRARIES}
    ${GLESv2_LIBRARIES}
    ${AVFORMAT_LIBRARIES}
    ${AVCODEC_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    nlohmann_json::nlohmann_json
    qrcodegen
)
add_test(NAME ModuleTests COMMAND test_modules)

# --- Video Decoding Tests ---
add_executable(test_video
    video_test.cpp
    ../src/modules/video_decoder.cpp
    ../src/modules/container_reader.cpp
    ../src/core/renderer.cpp
)
target_include_directories(test_video PRIVATE ${TEST_INCLUDE_DIRS})
if(PLATFORM_RPI)
    target_compile_definitions(test_video PRIVATE PLATFORM_RPI=1)
endif()
target_link_libraries(test_video 
    GTest::gtest_main
    ${AVFORMAT_LIBRARIES}
    ${AVCODEC_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    ${SWSCALE_LIBRARIES}
    ${SWRESAMPLE_LIBRARIES}
    ${ALSA_LIBRARIES}
    ${DRM_LIBRARIES}
    ${GLESv2_LIBRARIES}
    EGL
)
if(NOT PLATFORM_RPI)
    target_link_libraries(test_video ${VA_LIBRARIES} ${VA_DRM_LIBRARIES})
endif()

# Copy sample videos to build directory for testing
configure_file(sample_with_audio.mp4 sample_with_audio.mp4 COPYONLY)
configure_file(sample_no_audio.mp4 sample_no_audio.mp4 COPYONLY)

add_test(NAME VideoTests COMMAND test_video)

# --- VideoDecoder Logic Tests (Mocked) ---
add_executable(test_video_decoder
    test_video_decoder.cpp
    stubs_alsa.cpp
    ../src/modules/video_decoder.cpp
    ../src/modules/container_reader.cpp
    ../src/core/renderer.cpp
)
target_include_directories(test_video_decoder PRIVATE ${TEST_INCLUDE_DIRS})
if(PLATFORM_RPI)
    target_compile_definitions(test_video_decoder PRIVATE PLATFORM_RPI=1)
endif()
target_link_libraries(test_video_decoder 
    GTest::gmock_main
    ${AVFORMAT_LIBRARIES}
    ${AVCODEC_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    ${SWSCALE_LIBRARIES}
    ${SWRESAMPLE_LIBRARIES}
    ${DRM_LIBRARIES}
    ${GLESv2_LIBRARIES}
    EGL
)
if(NOT PLATFORM_RPI)
    target_link_libraries(test_video_decoder ${VA_LIBRARIES} ${VA_DRM_LIBRARIES})
endif()
add_test(NAME VideoDecoderTests COMMAND test_video_decoder)

# Integration test (on-target only, requires root + real hardware)
add_executable(test_integration test_integration.cpp)
target_include_directories(test_integration PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_features(test_integration PRIVATE cxx_std_23)
target_link_libraries(test_integration PRIVATE nlohmann_json::nlohmann_json)
# Not added to CTest — run manually on NUC: sudo ./test_integration
