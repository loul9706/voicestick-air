#include "http_server.h"
#include "ota_network.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace voicestick {

namespace {

std::string RandomToken() {
    std::random_device rd;
    std::mt19937_64 gen((static_cast<std::uint64_t>(rd()) << 32) ^ rd());
    std::uniform_int_distribution<int> dist(0, 15);
    static const char kHex[] = "0123456789abcdef";
    std::string token;
    token.reserve(16);
    for (int i = 0; i < 16; ++i) token.push_back(kHex[dist(gen)]);
    return token;
}

bool FindLocalIpv4(const std::string& device_ip, in_addr* local) {
    in_addr device{};
    if (inet_pton(AF_INET, device_ip.c_str(), &device) != 1) return false;
    ULONG size = 0;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &size) != ERROR_BUFFER_OVERFLOW) {
        return false;
    }
    std::vector<unsigned char> buffer(size);
    auto* addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, addresses, &size) != NO_ERROR) {
        return false;
    }

    // A virtual Ethernet adapter can also have a private address and a gateway.
    // Match the Stick's actual subnet, then prefer the lower interface metric.
    unsigned best_prefix = 0;
    ULONG best_metric = 0;
    for (auto* a = addresses; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
            a->IfType == IF_TYPE_TUNNEL || a->IfType == IF_TYPE_PPP) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET ||
                u->DadState != IpDadStatePreferred) continue;
            const auto addr = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr)->sin_addr;
            const unsigned prefix = u->OnLinkPrefixLength;
            if (!OtaSubnetMatches(ntohl(addr.s_addr), ntohl(device.s_addr), prefix)) continue;
            if (prefix < best_prefix || (prefix == best_prefix && a->Ipv4Metric >= best_metric)) continue;
            *local = addr;
            best_prefix = prefix;
            best_metric = a->Ipv4Metric;
        }
    }
    return best_prefix != 0;
}

bool ReadFileBytes(const std::wstring& path, std::vector<unsigned char>* out, std::string* error) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (error) *error = "无法打开固件文件。";
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart <= 0) {
        CloseHandle(handle);
        if (error) *error = "固件文件为空。";
        return false;
    }
    out->resize(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = ReadFile(handle, out->data(), static_cast<DWORD>(out->size()), &read, nullptr);
    CloseHandle(handle);
    if (!ok || read != out->size()) {
        if (error) *error = "读取固件文件失败。";
        return false;
    }
    return true;
}

bool SendAll(SOCKET socket, const char* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        const int chunk = static_cast<int>(std::min<std::size_t>(size - sent, 1 << 20));
        const int n = send(socket, data + sent, chunk, 0);
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

LocalHttpServer::~LocalHttpServer() { Stop(); }

bool LocalHttpServer::Start(const std::wstring& file_path, const std::string& device_ip, std::string* url, std::string* error) {
    Stop();
    if (!ReadFileBytes(file_path, &file_bytes_, error)) return false;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (error) *error = "初始化网络失败。";
        return false;
    }
    wsa_started_ = true;

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        if (error) *error = "无法创建网络套接字。";
        WSACleanup();
        wsa_started_ = false;
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    char local_ip[INET_ADDRSTRLEN]{};
    if (!FindLocalIpv4(device_ip, &addr.sin_addr) ||
        !inet_ntop(AF_INET, &addr.sin_addr, local_ip, sizeof(local_ip))) {
        if (error) *error = "电脑没有与设备 IP（" + device_ip + "）同网段的可用地址。请连接同一局域网或改用蓝牙更新。";
        closesocket(listener);
        WSACleanup();
        wsa_started_ = false;
        return false;
    }
    addr.sin_port = 0;
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        if (error) *error = "无法绑定网络端口。";
        closesocket(listener);
        WSACleanup();
        wsa_started_ = false;
        return false;
    }
    if (listen(listener, SOMAXCONN) == SOCKET_ERROR) {
        if (error) *error = "无法监听网络端口。";
        closesocket(listener);
        WSACleanup();
        wsa_started_ = false;
        return false;
    }

    sockaddr_in bound{};
    int bound_len = sizeof(bound);
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&bound), &bound_len) == SOCKET_ERROR) {
        if (error) *error = "无法获取网络端口。";
        closesocket(listener);
        WSACleanup();
        wsa_started_ = false;
        return false;
    }
    const int port = ntohs(bound.sin_port);

    const std::string token = RandomToken();
    expected_path_ = "/" + token + ".bin";
    listen_socket_ = static_cast<std::uintptr_t>(listener);
    running_.store(true);
    if (url) *url = "http://" + std::string(local_ip) + ":" + std::to_string(port) + expected_path_;
    thread_ = std::thread(&LocalHttpServer::ServeLoop, this);
    return true;
}

void LocalHttpServer::Stop() {
    running_.store(false);
    const auto listener = static_cast<SOCKET>(listen_socket_);
    if (listener != INVALID_SOCKET) {
        closesocket(listener);
        listen_socket_ = static_cast<std::uintptr_t>(~0ull);
    }
    if (thread_.joinable()) thread_.join();
    if (wsa_started_) {
        WSACleanup();
        wsa_started_ = false;
    }
    file_bytes_.clear();
    file_bytes_.shrink_to_fit();
}

void LocalHttpServer::ServeLoop() {
    const SOCKET listener = static_cast<SOCKET>(listen_socket_);
    while (running_.load()) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listener, &read_set);
        timeval timeout{};
        timeout.tv_sec = 0;
        timeout.tv_usec = 200000;
        const int ready = select(0, &read_set, nullptr, nullptr, &timeout);
        if (!running_.load()) break;
        if (ready <= 0) continue;
        const SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        HandleClient(static_cast<std::uintptr_t>(client));
        closesocket(client);
    }
}

void LocalHttpServer::HandleClient(std::uintptr_t client_socket) {
    const SOCKET client = static_cast<SOCKET>(client_socket);
    const int nodelay = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
               sizeof(nodelay));
    const int sndbuf = 1 << 20;  // 1 MiB: keep the pipe full for fast bulk transfer.
    setsockopt(client, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf),
               sizeof(sndbuf));
    const DWORD io_timeout_ms = 10000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&io_timeout_ms),
               sizeof(io_timeout_ms));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&io_timeout_ms),
               sizeof(io_timeout_ms));
    char buffer[8192] = {0};
    const int received = recv(client, buffer, sizeof(buffer) - 1, 0);
    if (received <= 0) return;

    std::string request(buffer, static_cast<std::size_t>(received));
    std::string method;
    std::string path;
    {
        const auto line_end = request.find("\r\n");
        const std::string request_line =
            line_end == std::string::npos ? request : request.substr(0, line_end);
        const auto first_space = request_line.find(' ');
        if (first_space == std::string::npos) return;
        method = request_line.substr(0, first_space);
        const auto second_space = request_line.find(' ', first_space + 1);
        path = request_line.substr(first_space + 1,
                                   second_space == std::string::npos
                                       ? std::string::npos
                                       : second_space - first_space - 1);
    }
    const auto query = path.find('?');
    if (query != std::string::npos) path = path.substr(0, query);

    if (method != "GET" || path != expected_path_) {
        const char* not_found =
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        SendAll(client, not_found, std::strlen(not_found));
        return;
    }

    const std::string header =
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
        std::to_string(file_bytes_.size()) + "\r\nConnection: close\r\n\r\n";
    if (!SendAll(client, header.data(), header.size())) return;
    if (!file_bytes_.empty()) {
        SendAll(client, reinterpret_cast<const char*>(file_bytes_.data()), file_bytes_.size());
    }
}

} // namespace voicestick
