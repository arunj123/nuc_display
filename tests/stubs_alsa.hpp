#ifndef STUBS_ALSA_HPP
#define STUBS_ALSA_HPP

#include <alsa/asoundlib.h>
#include <curl/curl.h>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace nuc_display::tests::mock {

enum class PcmState {
    OPEN,
    SETUP,
    PREPARED,
    RUNNING,
    PAUSED,
    CLOSED
};

// Global mock state
struct AlsaMockState {
    bool fail_open = false;
    bool fail_set_params = false;
    bool simulate_underrun = false;
    int recover_fail_count = 0;

    PcmState state = PcmState::CLOSED;
    bool hw_params_any_called = false;
    int sw_start_threshold = 0;

    std::vector<int> written_frames;

    void reset() {
        fail_open = false;
        fail_set_params = false;
        simulate_underrun = false;
        recover_fail_count = 0;
        state = PcmState::CLOSED;
        hw_params_any_called = false;
        sw_start_threshold = 0;
        written_frames.clear();
    }
};

extern AlsaMockState g_alsa_mock;

// CURL mock state
struct CurlMockState {
    using WriteCallbackFn = size_t (*)(void*, size_t, size_t, void*);

    std::string last_user_agent;
    std::string current_url;
    WriteCallbackFn write_callback = nullptr;
    void* write_data = nullptr;
    long last_response_code = 200;

    std::vector<std::string> requested_urls;
    std::map<std::string, std::string> mock_responses;
    std::map<std::string, CURLcode> mock_errors;
    std::map<std::string, long> mock_http_codes;
    std::map<std::string, std::deque<std::string>> mock_response_queues;
    std::map<std::string, std::deque<CURLcode>> mock_error_queues;

    void reset() {
        last_user_agent.clear();
        current_url.clear();
        write_callback = nullptr;
        write_data = nullptr;
        last_response_code = 200;
        requested_urls.clear();
        mock_responses.clear();
        mock_errors.clear();
        mock_http_codes.clear();
        mock_response_queues.clear();
        mock_error_queues.clear();
    }
};

extern CurlMockState g_curl_mock;

} // namespace nuc_display::tests::mock

#endif // STUBS_ALSA_HPP
