#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace voicestick {

// A minimal one-shot HTTP file server used to hand a firmware image to the
// device over the local network. Only listen on the selected LAN address.
// Requests that do not carry the token are rejected.
class LocalHttpServer {
public:
    LocalHttpServer() = default;
    ~LocalHttpServer();

    LocalHttpServer(const LocalHttpServer&) = delete;
    LocalHttpServer& operator=(const LocalHttpServer&) = delete;

    // Loads |file_path| into memory, starts the background server and writes the
    // reachable URL to |url| (ASCII). Returns false and fills |error| on failure.
    bool Start(const std::wstring& file_path, const std::string& device_ip, std::string* url, std::string* error);
    void Stop();

    bool running() const { return running_.load(); }

private:
    void ServeLoop();
    void HandleClient(std::uintptr_t client_socket);

    std::uintptr_t listen_socket_ = static_cast<std::uintptr_t>(~0ull);
    std::thread thread_;
    std::atomic<bool> running_{false};
    bool wsa_started_ = false;
    std::string expected_path_;
    std::vector<unsigned char> file_bytes_;
};

} // namespace voicestick
