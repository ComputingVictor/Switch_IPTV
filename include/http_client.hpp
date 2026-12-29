#pragma once

#include <atomic>
#include <string>

namespace switchiptv {

class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    std::string get(const std::string& url,
                    long timeout_seconds = 30,
                    const std::atomic<bool>* cancel = nullptr) const;
};

} // namespace switchiptv
