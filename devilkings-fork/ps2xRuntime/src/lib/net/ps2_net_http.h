#pragma once
// LOCAL PATCH (online co-op): HTTPS requests to the lobby Worker (ps2_net_http.cpp).
#include <string>

namespace ps2x::net
{
    struct HttpResult
    {
        int status = 0;     // HTTP status, 0 = no answer
        std::string body;
        std::string error;  // set when there was no answer
    };

    // extraHeaders: "Name: value\r\n" lines (the room token when renewing a room)
    HttpResult httpRequest(const std::string &method, const std::string &url, const std::string &body = {},
                           int timeoutMs = 8000, const std::string &extraHeaders = {});
    // "key":"value" from a flat JSON answer ("" if missing)
    std::string jsonField(const std::string &json, const std::string &key);

    // (2026-11-29) relay (TURN) credentials from the lobby's GET /turn, when the lobby has a relay set up: fills host,
    // port, user, pass and returns true. Blocks up to timeoutMs.
    bool lobbyTurn(const std::string &lobby, std::string &host, unsigned short &port, std::string &user, std::string &pass,
                   int timeoutMs = 5000);
}
