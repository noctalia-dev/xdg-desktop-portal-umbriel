#include "shortcuts/editor_ipc.h"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace xdpu::shortcuts {
  namespace {
    struct Socket {
      int fd = -1;
      ~Socket() {
        if (fd >= 0) {
          close(fd);
        }
      }
    };

    std::string socketPath() {
      if (const char* path = std::getenv("UMBRIEL_SOCKET"); path != nullptr && *path != '\0') {
        return path;
      }
      const char* runtime = std::getenv("XDG_RUNTIME_DIR");
      const char* display = std::getenv("WAYLAND_DISPLAY");
      if (runtime == nullptr || display == nullptr) {
        throw std::runtime_error("Umbriel session is unavailable");
      }
      return std::string(runtime) + "/umbriel-" + display + ".sock";
    }
  } // namespace

  nlohmann::json request(const std::string& command, const std::vector<std::string>& args) {
    const auto path = socketPath();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
      throw std::runtime_error("Umbriel socket path is too long");
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    Socket socket{::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    if (socket.fd < 0 || connect(socket.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
      throw std::runtime_error("Cannot connect to Umbriel");
    }
    const timeval timeout{.tv_sec = 2, .tv_usec = 0};
    setsockopt(socket.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(socket.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    const std::string message = nlohmann::json{{"cmd", command}, {"args", args}}.dump() + '\n';
    size_t offset = 0;
    while (offset < message.size()) {
      const auto size = send(socket.fd, message.data() + offset, message.size() - offset, MSG_NOSIGNAL);
      if (size < 0 && errno == EINTR) {
        continue;
      }
      if (size <= 0) {
        throw std::runtime_error("Could not send shortcut request");
      }
      offset += static_cast<size_t>(size);
    }
    std::string reply;
    std::array<char, 4096> buffer{};
    constexpr size_t kMaxReply = 16 * 1024 * 1024;
    while (reply.size() < kMaxReply && !reply.contains('\n')) {
      const auto size = recv(socket.fd, buffer.data(), buffer.size(), 0);
      if (size < 0 && errno == EINTR) {
        continue;
      }
      if (size <= 0) {
        break;
      }
      reply.append(buffer.data(), static_cast<size_t>(size));
    }
    const auto end = reply.find('\n');
    if (end == std::string::npos || end >= kMaxReply) {
      throw std::runtime_error("Incomplete shortcut response");
    }
    auto result = nlohmann::json::parse(reply.substr(0, end));
    if (result.contains("err")) {
      throw std::runtime_error(result.at("err").get<std::string>());
    }
    return result.at("ok");
  }
} // namespace xdpu::shortcuts
