#pragma once
// ZeroShader: Non-blocking Unix domain socket NDJSON broadcaster for OBS bridge & MCP consumers.

#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace zeroshader {

class JsonSocketServer {
public:
    explicit JsonSocketServer(const std::string& sock_path) : path_(sock_path) {
#if !defined(_WIN32)
        ::unlink(path_.c_str());
        listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listen_fd_ < 0) {
            throw std::runtime_error("socket(AF_UNIX) failed: " + std::string(std::strerror(errno)));
        }
        set_nonblock(listen_fd_);

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path_.size() >= sizeof(addr.sun_path)) {
            ::close(listen_fd_);
            throw std::runtime_error("Unix socket path too long: " + path_);
        }
        std::strncpy(addr.sun_path, path_.c_str(), sizeof(addr.sun_path) - 1);

        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(listen_fd_);
            throw std::runtime_error("bind(" + path_ + ") failed: " + std::string(std::strerror(errno)));
        }
        if (::listen(listen_fd_, 8) < 0) {
            ::close(listen_fd_);
            throw std::runtime_error("listen() failed: " + std::string(std::strerror(errno)));
        }
#else
        throw std::runtime_error("AF_UNIX --json-sock is POSIX-only; use --state-file on Windows");
#endif
    }

    ~JsonSocketServer() {
#if !defined(_WIN32)
        for (int fd : clients_) ::close(fd);
        if (listen_fd_ >= 0) ::close(listen_fd_);
        if (!path_.empty()) ::unlink(path_.c_str());
#endif
    }

    JsonSocketServer(const JsonSocketServer&) = delete;
    JsonSocketServer& operator=(const JsonSocketServer&) = delete;

    void broadcast(const std::string& line) {
#if !defined(_WIN32)
        while (true) {
            int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) break;
            set_nonblock(cfd);
            clients_.push_back(cfd);
        }
        if (clients_.empty()) return;

        std::vector<int> alive;
        alive.reserve(clients_.size());
        for (int fd : clients_) {
#ifdef MSG_NOSIGNAL
            int flags = MSG_NOSIGNAL | MSG_DONTWAIT;
#else
            int flags = MSG_DONTWAIT;
#endif
            ssize_t n = ::send(fd, line.data(), line.size(), flags);
            if (n == static_cast<ssize_t>(line.size()) || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                alive.push_back(fd);
            } else {
                ::close(fd);
            }
        }
        clients_.swap(alive);
#else
        (void)line;
#endif
    }

private:
#if !defined(_WIN32)
    static void set_nonblock(int fd) {
        int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    }
    int listen_fd_ = -1;
    std::vector<int> clients_;
#endif
    std::string path_;
};

}  // namespace zeroshader
