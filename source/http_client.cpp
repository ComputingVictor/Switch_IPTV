#include "http_client.hpp"

#include <curl/curl.h>
#include <mutex>
#include <stdexcept>

namespace switchiptv {
namespace {

struct CurlGlobalGuard {
    CurlGlobalGuard() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~CurlGlobalGuard() { curl_global_cleanup(); }
};

void ensure_curl_initialized() {
    static CurlGlobalGuard guard;
    (void)guard;
}

size_t append_body(char* data, size_t size, size_t count, void* target) {
    static_cast<std::string*>(target)->append(data, size * count);
    return size * count;
}

int progress_callback(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* cancel = static_cast<const std::atomic<bool>*>(clientp);
    return (cancel && cancel->load()) ? 1 : 0;
}

} // namespace

HttpClient::HttpClient() {
    ensure_curl_initialized();
}

HttpClient::~HttpClient() = default;

std::string HttpClient::get(const std::string& url,
                            long timeout,
                            const std::atomic<bool>* cancel) const {
    if (cancel && cancel->load()) throw std::runtime_error("Request cancelled");
    CURL* curl = curl_easy_init();
    if (!curl) throw std::runtime_error("Could not initialize libcurl");
    std::string body;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, timeout);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);
    // Keep playlist/API requests compatible with providers that distinguish their
    // portal/download endpoint from the media player opening each stream.
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "SwitchIPTV/0.3");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    if (cancel) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(cancel));
    }
    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if (result == CURLE_ABORTED_BY_CALLBACK) throw std::runtime_error("Request cancelled");
    if (result != CURLE_OK) throw std::runtime_error(std::string("Network: ") + curl_easy_strerror(result));
    if (status >= 400) throw std::runtime_error("HTTP " + std::to_string(status));
    return body;
}

} // namespace switchiptv
