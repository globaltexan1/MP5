// See https.h.

#include "update/https.h"

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

#include <string>
#include <vector>

namespace https {

#ifdef _WIN32
bool get(const std::string& url, const std::function<bool(const char*, size_t)>& receive, std::string& error,
         uint64_t* total, const wchar_t* extra_headers) {
    const std::wstring wide(url.begin(), url.end());
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256] = {}, path[2048] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    wchar_t extra[1024] = {};
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = static_cast<DWORD>(std::size(extra));
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        error = "not an https address";
        return false;
    }
    const std::wstring object = std::wstring(path) + extra;

    // GitHub's API wants a User-Agent; this one names the program only.
    HINTERNET session = WinHttpOpen(L"MarioParty5-PC-updater/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connection = session ? WinHttpConnect(session, host, parts.nPort, 0) : nullptr;
    HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                   : nullptr;
    auto close_all = [&] {
        if (request) WinHttpCloseHandle(request);
        if (connection) WinHttpCloseHandle(connection);
        if (session) WinHttpCloseHandle(session);
    };
    if (!request) {
        close_all();
        error = "no internet connection?";
        return false;
    }
    const bool sent = WinHttpSendRequest(request, extra_headers ? extra_headers : WINHTTP_NO_ADDITIONAL_HEADERS,
                                         extra_headers ? static_cast<DWORD>(-1L) : 0, WINHTTP_NO_REQUEST_DATA, 0, 0,
                                         0) &&
                      WinHttpReceiveResponse(request, nullptr);
    DWORD code = 0, size = sizeof(code);
    if (sent) {
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &code, &size, WINHTTP_NO_HEADER_INDEX);
    }
    if (!sent || code != 200) {
        close_all();
        error = !sent ? "no internet connection?" : code == 404 ? "not found (404)" : "the server answered " + std::to_string(code);
        return false;
    }
    if (total != nullptr) {
        wchar_t length[32] = {};
        DWORD bytes = sizeof(length);
        *total = WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, length, &bytes,
                                     WINHTTP_NO_HEADER_INDEX)
                     ? std::wcstoull(length, nullptr, 10)
                     : 0;
    }
    std::vector<char> buffer(1 << 16);
    for (;;) {
        DWORD read = 0;
        if (!WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            close_all();
            error = "the connection was lost";
            return false;
        }
        if (read == 0) break;
        if (!receive(buffer.data(), read)) {
            close_all();
            error = "stopped";
            return false;
        }
    }
    close_all();
    return true;
}
#else
bool get(const std::string&, const std::function<bool(const char*, size_t)>&, std::string& error, uint64_t*,
         const wchar_t*) {
    error = "updates are only made for Windows";
    return false;
}
#endif

bool get_text(const std::string& url, std::string& body, std::string& error, const wchar_t* extra_headers) {
    body.clear();
    return get(
        url,
        [&](const char* data, size_t size) {
            body.append(data, size);
            return body.size() < (8u << 20);
        },
        error, nullptr, extra_headers);
}

}  // namespace https
