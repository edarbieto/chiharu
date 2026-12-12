#include "link.hpp"

#include <curl/curl.h>

#include <poll.h>

namespace chiharu::tailscale {

namespace {

constexpr long connectTimeoutS = 10;

std::size_t collect(char* data, std::size_t size, std::size_t count, void* body)
{
    static_cast<std::string*>(body)->append(data, size * count);
    return size * count;
}

} // namespace

Link::~Link()
{
    close();
}

bool Link::open(const std::string& url, std::string& error)
{
    close();
    curl = curl_easy_init();
    if (!curl)
    {
        error = "curl_easy_init failed";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
    // The upgrades spoken over the link are HTTP/1.1; offered HTTP/2 in
    // TLS's ALPN, servers take it and ignore them.
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connectTimeoutS);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (auto result = curl_easy_perform(curl); result != CURLE_OK)
    {
        error = curl_easy_strerror(result);
        close();
        return false;
    }
    curl_socket_t active = CURL_SOCKET_BAD;
    curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &active);
    socket = static_cast<int>(active);
    return true;
}

void Link::close()
{
    if (curl)
        curl_easy_cleanup(curl);
    curl   = nullptr;
    socket = -1;
}

bool Link::wait(bool forWriting, int timeoutMs)
{
    pollfd entry{ socket, static_cast<short>(forWriting ? POLLOUT : POLLIN), 0 };
    return poll(&entry, 1, timeoutMs) > 0;
}

bool Link::sendAll(std::span<const std::uint8_t> data)
{
    while (curl && !data.empty())
    {
        std::size_t sent = 0;
        auto result      = curl_easy_send(curl, data.data(), data.size(), &sent);
        if (result == CURLE_AGAIN)
        {
            wait(true, 1000);
            continue;
        }
        if (result != CURLE_OK)
            return false;
        data = data.subspan(sent);
    }
    return curl != nullptr;
}

bool Link::sendAll(const std::string& text)
{
    return sendAll({ reinterpret_cast<const std::uint8_t*>(text.data()), text.size() });
}

long Link::receive(std::span<std::uint8_t> buffer, int timeoutMs)
{
    if (!curl)
        return -1;
    // TLS may hold decrypted bytes the socket no longer shows: read first,
    // wait only when there is nothing.
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        std::size_t got = 0;
        auto result     = curl_easy_recv(curl, buffer.data(), buffer.size(), &got);
        if (result == CURLE_OK)
            return got > 0 ? static_cast<long>(got) : -1;
        if (result != CURLE_AGAIN)
            return -1;
        if (attempt == 0 && !wait(false, timeoutMs))
            return 0;
    }
    return 0;
}

long Link::receiveNow(std::span<std::uint8_t> buffer)
{
    if (!curl)
        return -1;
    std::size_t got = 0;
    auto result     = curl_easy_recv(curl, buffer.data(), buffer.size(), &got);
    if (result == CURLE_AGAIN)
        return 0;
    if (result != CURLE_OK || got == 0)
        return -1;
    return static_cast<long>(got);
}

bool httpGet(const std::string& url, std::string& body, std::string& error)
{
    auto* curl = curl_easy_init();
    if (!curl)
    {
        error = "curl_easy_init failed";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connectTimeoutS);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    auto result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if (result != CURLE_OK)
    {
        error = curl_easy_strerror(result);
        return false;
    }
    if (status != 200)
    {
        error = "HTTP " + std::to_string(status);
        return false;
    }
    return true;
}

} // namespace chiharu::tailscale
