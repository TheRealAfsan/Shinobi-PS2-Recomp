// LOCAL PATCH (online co-op, 2026-11-29): tiny HTTPS client (WinHTTP, part of Windows) for the lobby Worker
// (tools/online/worker): POST /room, GET /room/<code>, PUT /room/<code>/guest, GET /room/<code>/guest.
#include "ps2_net_http.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

#include <cstdio>
#include <cstdlib>

namespace ps2x::net
{
    namespace
    {
        std::wstring widen(const std::string &s)
        {
            if (s.empty())
                return {};
#if defined(_WIN32)
            const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
            return w;
#else
            return std::wstring(s.begin(), s.end());
#endif
        }
    }

    HttpResult httpRequest(const std::string &method, const std::string &url, const std::string &body, int timeoutMs,
                           const std::string &extraHeaders)
    {
        HttpResult result;
#if defined(_WIN32)
        const std::wstring wurl = widen(url);
        URL_COMPONENTS parts{};
        parts.dwStructSize = sizeof(parts);
        wchar_t host[256] = {}, path[1024] = {};
        parts.lpszHostName = host;
        parts.dwHostNameLength = 256;
        parts.lpszUrlPath = path;
        parts.dwUrlPathLength = 1024;
        if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts))
        {
            result.error = "bad lobby address";
            return result;
        }
        HINTERNET session = WinHttpOpen(L"ShinobiOnline/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session)
        {
            result.error = "no HTTP session";
            return result;
        }
        WinHttpSetTimeouts(session, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
        HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
        HINTERNET request = connect ? WinHttpOpenRequest(connect, widen(method).c_str(), path, nullptr, WINHTTP_NO_REFERER,
                                                         WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                         parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                                    : nullptr;
        const std::wstring headers = L"Content-Type: text/plain\r\n" + widen(extraHeaders);
        if (request &&
            WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(-1L),
                               body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char *>(body.data()),
                               static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) &&
            WinHttpReceiveResponse(request, nullptr))
        {
            DWORD status = 0, size = sizeof(status);
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &status, &size, WINHTTP_NO_HEADER_INDEX);
            result.status = static_cast<int>(status);
            for (;;)
            {
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(request, &available) || available == 0)
                    break;
                std::string chunk(available, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0)
                    break;
                result.body.append(chunk.data(), read);
                if (result.body.size() > 65536u)
                    break;
            }
        }
        else
            result.error = "the lobby could not be reached";
        if (request)
            WinHttpCloseHandle(request);
        if (connect)
            WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
#else
        result.error = "not on this platform";
#endif
        return result;
    }

    std::string jsonField(const std::string &json, const std::string &key)
    {
        const std::string needle = "\"" + key + "\":\"";
        const size_t at = json.find(needle);
        if (at == std::string::npos)
            return {};
        const size_t start = at + needle.size();
        const size_t end = json.find('"', start);
        return end == std::string::npos ? std::string() : json.substr(start, end - start);
    }

    bool lobbyTurn(const std::string &lobbyIn, std::string &host, unsigned short &port, std::string &user, std::string &pass,
                   int timeoutMs)
    {
        std::string lobby = lobbyIn;
        while (!lobby.empty() && lobby.back() == '/')
            lobby.pop_back();
        if (lobby.empty())
            return false;
        const HttpResult r = httpRequest("GET", lobby + "/turn", {}, timeoutMs);
        if (r.status != 200)
            return false;
        host = jsonField(r.body, "host");
        user = jsonField(r.body, "username");
        pass = jsonField(r.body, "credential");
        port = 3478;
        const size_t at = r.body.find("\"port\":");
        if (at != std::string::npos)
        {
            const int p = std::atoi(r.body.c_str() + at + 7);
            if (p > 0 && p < 65536)
                port = static_cast<unsigned short>(p);
        }
        return !host.empty() && !user.empty() && !pass.empty();
    }
}
