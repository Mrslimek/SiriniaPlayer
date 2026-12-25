#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpdplayer {

  // One MPD server endpoint. `host` is a host name / IP, a Unix socket
  // path (starts with '/'), or an abstract socket (`@name`); for socket
  // hosts `port` is meaningless and kept at 0. libmpdclient implements
  // exactly these host forms (see mpd/settings.h).
  struct MpdEndpoint {
    std::string host = "localhost";
    unsigned port = 6600;
    std::string password;
    bool operator==(const MpdEndpoint&) const = default;
  };

  enum class MpdEndpointSource : std::uint8_t { Default, Gui, Environment };

  struct ResolvedMpdEndpoint {
    MpdEndpoint endpoint;
    MpdEndpointSource source = MpdEndpointSource::Default;
  };

  // Effective endpoint with precedence: environment (explicit launch
  // configuration, e.g. sandbox tests and shell wrappers) beats the
  // value saved in Sirinia's settings, which beats the localhost
  // default. Callers build the optionals: nullopt means "not set".
  [[nodiscard]] ResolvedMpdEndpoint resolveMpdEndpoint(const std::optional<MpdEndpoint>& guiEndpoint,
                                                         const std::optional<MpdEndpoint>& envEndpoint);

  [[nodiscard]] std::string trimField(std::string_view text);
  // Strict port parse: trimmed decimal digits, 1..65535. nullopt when invalid.
  [[nodiscard]] std::optional<unsigned> parseMpdPort(std::string_view text);
  [[nodiscard]] bool isMpdSocketHost(std::string_view host);
  // "host:port" for TCP hosts; the bare path for sockets; "—" when empty.
  [[nodiscard]] std::string displayMpdEndpoint(const std::string& host, unsigned port);
  [[nodiscard]] std::string displayMpdEndpoint(const MpdEndpoint& endpoint);

  // First executable named `mpd` on PATH (colon-separated), "" when absent.
  [[nodiscard]] std::string findMpdExecutable(const std::string& pathEnv);
  // Non-blocking TCP connect probe: true when something accepts a
  // connection on host:port within the timeout budget.
  [[nodiscard]] bool tcpEndpointResponds(const std::string& host, unsigned port, int timeoutMs);
  [[nodiscard]] std::vector<std::string> localMpdSocketCandidates(const std::string& runtimeDir,
                                                                   const std::string& homeDir);
  [[nodiscard]] bool isSocketFile(const std::string& path);

  struct MpdLocalProbe {
    bool installed = false;
    std::string executablePath;
    bool tcpResponds = false;
    bool socketExists = false;
    std::string socketPath;
  };

  // Everything the first-launch setup dialog needs to know about this
  // machine: a local mpd binary, the default TCP port, local sockets.
  [[nodiscard]] MpdLocalProbe probeLocalMpd(const std::string& pathEnv, const std::string& runtimeDir,
                                              const std::string& homeDir, int tcpTimeoutMs = 300);

} // namespace mpdplayer
