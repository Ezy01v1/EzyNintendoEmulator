// make_downloader (cover_art.hpp) on a Mac: the system's libcurl in place of WinHTTP.
#include <curl/curl.h>

#include <memory>
#include <string>
#include <string_view>

#include "cover_art.hpp"

namespace ezy::frontend {

namespace {

constexpr std::size_t kLargest = 8U << 20;

struct Close {
    void operator()(CURL* handle) const { curl_easy_cleanup(handle); }
};

std::string encode(std::string_view path) {
    static constexpr std::string_view kHex = "0123456789ABCDEF";
    std::string out;
    for (const char c : path) {
        const auto byte = static_cast<unsigned char>(c);
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                           std::string_view("/-_.~").find(c) != std::string_view::npos;
        if (plain) out += c;
        else (out += '%') += {kHex[byte >> 4], kHex[byte & 15]};
    }
    return out;
}

// Taking less than it was given stops the download.
std::size_t receive(const char* data, std::size_t size, std::size_t count, void* body) {
    auto& out = *static_cast<std::vector<std::uint8_t>*>(body);
    const std::size_t bytes = size * count;
    if (out.size() + bytes > kLargest) return 0;
    out.insert(out.end(), data, data + bytes);
    return bytes;
}

}  // namespace

Downloader make_downloader() {
    // One handle for all: it keeps the connection open between downloads.
    return [handle = std::shared_ptr<CURL>()](const std::string& path) mutable -> Download {
        if (!handle) {
            handle = std::shared_ptr<CURL>(curl_easy_init(), Close{});
            if (!handle) return {};
            curl_easy_setopt(handle.get(), CURLOPT_USERAGENT, "cover-fetcher/1.0");
            curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L);  // it runs on a thread
            curl_easy_setopt(handle.get(), CURLOPT_CONNECTTIMEOUT, 5L);
            curl_easy_setopt(handle.get(), CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(handle.get(), CURLOPT_LOW_SPEED_TIME, 5L);
            curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, receive);
        }
        Download out;
        const std::string url = "https://raw.githubusercontent.com" + encode(path);
        curl_easy_setopt(handle.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &out.body);
        const CURLcode result = curl_easy_perform(handle.get());
        if (result == CURLE_WRITE_ERROR) return {404, {}};  // too large to be a cover
        if (result != CURLE_OK) return {};
        long status = 0;
        curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &status);
        if (status != 200) out.body.clear();
        out.status = static_cast<int>(status);
        return out;
    };
}

}  // namespace ezy::frontend
