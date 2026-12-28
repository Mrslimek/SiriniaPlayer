#include "backend/mpd/mpd_endpoint.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>

namespace mpdplayer {

  ResolvedMpdEndpoint resolveMpdEndpoint(const std::optional<MpdEndpoint>& guiEndpoint,
                                         const std::optional<MpdEndpoint>& envEndpoint) {
    if (envEndpoint.has_value()) {
      return ResolvedMpdEndpoint{*envEndpoint, MpdEndpointSource::Environment};
    }
    if (guiEndpoint.has_value()) {
      return ResolvedMpdEndpoint{*guiEndpoint, MpdEndpointSource::Gui};
    }
    return ResolvedMpdEndpoint{MpdEndpoint{}, MpdEndpointSource::Default};
  }

  std::string trimField(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
      text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
      text.remove_suffix(1);
    }
    return std::string{text};
  }

  std::optional<unsigned> parseMpdPort(std::string_view text) {
    const std::string trimmed = trimField(text);
    if (trimmed.empty()) {
      return std::nullopt;
    }
    unsigned value = 0;
    const auto result = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    if (result.ec != std::errc() || result.ptr != trimmed.data() + trimmed.size() || value == 0 || value > 65535) {
      return std::nullopt;
    }
    return value;
  }

  bool isMpdSocketHost(std::string_view host) {
    return !host.empty() && (host.front() == '/' || host.front() == '@');
  }

  std::string displayMpdEndpoint(const std::string& host, unsigned port) {
    if (host.empty()) {
      return "—";
    }
    if (isMpdSocketHost(host) || port == 0) {
      return host;
    }
    return host + ":" + std::to_string(port);
  }

  std::string displayMpdEndpoint(const MpdEndpoint& endpoint) {
    return displayMpdEndpoint(endpoint.host, endpoint.port);
  }

  std::string connectionStringForEndpoint(const MpdEndpoint& endpoint) {
    if (endpoint.host.empty()) {
      return "localhost:6600";
    }
    if (isMpdSocketHost(endpoint.host) || endpoint.port == 0) {
      return endpoint.host;
    }
    std::string host = endpoint.host;
    if (host.front() != '[' && host.find(':') != std::string::npos) {
      host = "[" + host + "]";
    }
    return host + ":" + std::to_string(endpoint.port);
  }

  ConnectionStringParse parseMpdConnectionString(std::string_view text) {
    ConnectionStringParse result;
    const std::string trimmed = trimField(text);
    if (trimmed.empty()) {
      // Empty field = the default local server (the Settings field's
      // placeholder shows exactly this string).
      result.endpoint.host = "localhost";
      result.endpoint.port = 6600;
      return result;
    }
    if (trimmed.find_first_of(" \t\r\n") != std::string::npos) {
      result.error = "The connection string must not contain spaces.";
      return result;
    }
    if (isMpdSocketHost(trimmed)) {
      result.endpoint.host = trimmed;
      result.endpoint.port = 0;
      return result;
    }
    const auto finishPort = [&result](std::string_view portText) {
      if (portText.empty()) {
        result.error = "The port must be a number between 1 and 65535.";
        return false;
      }
      const auto port = parseMpdPort(portText);
      if (!port.has_value()) {
        result.error = "The port must be a number between 1 and 65535.";
        return false;
      }
      result.endpoint.port = *port;
      return true;
    };
    if (trimmed.front() == '[') {
      const std::size_t close = trimmed.find(']');
      if (close == std::string::npos || close == 1) {
        result.error = "Bracketed IPv6 addresses look like [::1]:6600.";
        return result;
      }
      result.endpoint.host = trimmed.substr(1, close - 1);
      const std::string_view rest = std::string_view{trimmed}.substr(close + 1);
      if (rest.empty()) {
        result.endpoint.port = 6600;
        return result;
      }
      if (rest.front() != ':' || !finishPort(rest.substr(1))) {
        if (result.error.empty()) {
          result.error = "Bracketed IPv6 addresses look like [::1]:6600.";
        }
        return result;
      }
      return result;
    }
    const std::size_t colonCount = static_cast<std::size_t>(std::count(trimmed.begin(), trimmed.end(), ':'));
    if (colonCount == 0) {
      result.endpoint.host = trimmed;
      result.endpoint.port = 6600;
      return result;
    }
    if (colonCount > 1) {
      // Bare IPv6 literal without brackets or port.
      result.endpoint.host = trimmed;
      result.endpoint.port = 6600;
      return result;
    }
    const std::size_t colon = trimmed.find(':');
    result.endpoint.host = trimmed.substr(0, colon);
    if (result.endpoint.host.empty()) {
      result.error = "Enter a host before the port (e.g. localhost:6600).";
      return result;
    }
    if (!finishPort(std::string_view{trimmed}.substr(colon + 1))) {
      return result;
    }
    return result;
  }

  bool isStreamOutputPlugin(std::string_view plugin) {
    const auto equalsIgnoreCase = [](std::string_view text, std::string_view expected) {
      if (text.size() != expected.size()) {
        return false;
      }
      for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char lowered = ('A' <= c && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        if (lowered != expected[i]) {
          return false;
        }
      }
      return true;
    };
    return equalsIgnoreCase(plugin, "httpd") || equalsIgnoreCase(plugin, "shout");
  }

  std::string outputPluginCaption(std::string_view plugin) {
    if (isStreamOutputPlugin(plugin)) {
      return "HTTP stream · " + std::string{plugin};
    }
    return std::string{plugin};
  }

  std::optional<std::string> streamUrlHint(const MpdEndpoint& endpoint, unsigned streamPort,
                                           std::string_view streamPath) {
    if (endpoint.host.empty() || isMpdSocketHost(endpoint.host) || streamPort == 0 || streamPort > 65535) {
      return std::nullopt;
    }
    std::string path = trimField(streamPath);
    while (!path.empty() && path.front() == '/') {
      path.erase(path.begin());
    }
    std::string host = endpoint.host;
    if (host.front() != '[' && host.find(':') != std::string::npos) {
      host = "[" + host + "]";
    }
    return "http://" + host + ":" + std::to_string(streamPort) + "/" + path;
  }

  bool isValidStreamUrl(std::string_view url) {
    std::size_t schemeLength = 0;
    if (url.starts_with("http://")) {
      schemeLength = 7;
    } else if (url.starts_with("https://")) {
      schemeLength = 8;
    } else {
      return false;
    }
    for (const char c : url) {
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        return false;
      }
    }
    const std::string_view rest = url.substr(schemeLength);
    const std::size_t hostEnd = rest.find_first_of("/?#");
    const std::string_view hostPart = rest.substr(0, hostEnd);
    return !hostPart.empty();
  }

  std::string findExecutableOnPath(const std::string& name, const std::string& pathEnv) {
    std::size_t start = 0;
    while (start <= pathEnv.size()) {
      const std::size_t colon = pathEnv.find(':', start);
      const std::string dir = pathEnv.substr(start, colon == std::string::npos ? std::string::npos : colon - start);
      if (!dir.empty()) {
        const std::filesystem::path candidate = std::filesystem::path(dir) / name;
        if (::access(candidate.c_str(), X_OK) == 0 && std::filesystem::is_regular_file(candidate)) {
          return candidate.string();
        }
      }
      if (colon == std::string::npos) {
        break;
      }
      start = colon + 1;
    }
    return "";
  }

  std::string findMpdExecutable(const std::string& pathEnv) {
    return findExecutableOnPath("mpd", pathEnv);
  }

  bool tcpEndpointResponds(const std::string& host, unsigned port, int timeoutMs) {
    if (host.empty() || port == 0 || timeoutMs <= 0) {
      return false;
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    const std::string portText = std::to_string(port);
    if (::getaddrinfo(host.c_str(), portText.c_str(), &hints, &addresses) != 0 || addresses == nullptr) {
      return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool responds = false;
    for (const addrinfo* addr = addresses; addr != nullptr && !responds; addr = addr->ai_next) {
      const int fd = ::socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
      if (fd < 0) {
        continue;
      }
      const int flags = ::fcntl(fd, F_GETFL, 0);
      if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        ::close(fd);
        continue;
      }
      const int connectResult = ::connect(fd, addr->ai_addr, addr->ai_addrlen);
      if (connectResult == 0) {
        responds = true;
      } else if (errno == EINPROGRESS) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                                      std::chrono::steady_clock::now())
                                   .count();
        if (remaining > 0) {
          pollfd pfd{};
          pfd.fd = fd;
          pfd.events = POLLOUT;
          if (::poll(&pfd, 1, static_cast<int>(remaining)) > 0 && (pfd.revents & POLLOUT) != 0) {
            int socketError = 0;
            socklen_t errorLength = sizeof(socketError);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &errorLength) == 0 && socketError == 0) {
              responds = true;
            }
          }
        }
      }
      ::close(fd);
    }
    ::freeaddrinfo(addresses);
    return responds;
  }

  std::vector<std::string> localMpdSocketCandidates(const std::string& runtimeDir, const std::string& homeDir) {
    std::vector<std::string> candidates;
    if (!runtimeDir.empty()) {
      candidates.push_back((std::filesystem::path(runtimeDir) / "mpd" / "socket").string());
    }
    if (!homeDir.empty()) {
      candidates.push_back((std::filesystem::path(homeDir) / ".mpd" / "socket").string());
    }
    return candidates;
  }

  bool isSocketFile(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
  }

  MpdLocalProbe probeLocalMpd(const std::string& pathEnv, const std::string& runtimeDir,
                              const std::string& homeDir, int tcpTimeoutMs) {
    MpdLocalProbe probe;
    probe.executablePath = findMpdExecutable(pathEnv);
    probe.installed = !probe.executablePath.empty();
    probe.tcpResponds = tcpEndpointResponds("localhost", 6600, tcpTimeoutMs);
    if (!probe.tcpResponds) {
      // "localhost" may resolve to ::1 first; the probe already walks all
      // addresses, but a server bound to IPv4 only is still covered above.
      probe.tcpResponds = tcpEndpointResponds("127.0.0.1", 6600, tcpTimeoutMs);
    }
    for (const std::string& candidate : localMpdSocketCandidates(runtimeDir, homeDir)) {
      if (isSocketFile(candidate)) {
        probe.socketExists = true;
        probe.socketPath = candidate;
        break;
      }
    }
    return probe;
  }

} // namespace mpdplayer
