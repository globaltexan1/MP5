#pragma once
// A plain HTTPS GET with WinHTTP (redirects followed), for the updater: GitHub's API and its
// release downloads.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace https {

// Gets `url`. `receive` gets the body in pieces (return false to stop); `total` is the size the
// server announced (0: not given). Returns false with `error` set when it failed.
bool get(const std::string& url, const std::function<bool(const char* data, size_t size)>& receive,
         std::string& error, uint64_t* total = nullptr, const wchar_t* extra_headers = nullptr);

// The whole body as a string (small replies: the API's JSON).
bool get_text(const std::string& url, std::string& body, std::string& error,
              const wchar_t* extra_headers = nullptr);

}  // namespace https
