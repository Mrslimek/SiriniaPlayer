// Unit tests for the MPD endpoint resolution / local probe helpers
// (src/mpd/mpd_endpoint.cpp) behind the first-launch setup dialog:
// precedence env > saved > default, port parsing, socket-host
// detection, executable lookup, and the TCP probe against real
// loopback sockets (listening vs. just-closed port).

#include "mpd/mpd_endpoint.hpp"
#include "test_harness.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

using namespace mpdplayer;

namespace {

  void testResolutionPrecedence() {
    const auto gui = MpdEndpoint{.host = "nas.local", .port = 7700, .password = "secret"};
    const auto env = MpdEndpoint{.host = "127.0.0.1", .port = 16600, .password = ""};

    const ResolvedMpdEndpoint neither = resolveMpdEndpoint(std::nullopt, std::nullopt);
    CHECK(neither.source == MpdEndpointSource::Default);
    CHECK_EQ_STR(neither.endpoint.host, "localhost");
    CHECK_EQ_INT(neither.endpoint.port, 6600);

    const ResolvedMpdEndpoint guiOnly = resolveMpdEndpoint(gui, std::nullopt);
    CHECK(guiOnly.source == MpdEndpointSource::Gui);
    CHECK(guiOnly.endpoint == gui);

    const ResolvedMpdEndpoint envOnly = resolveMpdEndpoint(std::nullopt, env);
    CHECK(envOnly.source == MpdEndpointSource::Environment);
    CHECK(envOnly.endpoint == env);

    // Environment wins over the saved GUI value (sandbox launches,
    // shell wrappers) — the settings UI states this explicitly.
    const ResolvedMpdEndpoint both = resolveMpdEndpoint(gui, env);
    CHECK(both.source == MpdEndpointSource::Environment);
    CHECK(both.endpoint == env);
  }

  void testPortParsing() {
    CHECK(parseMpdPort("6600").value_or(0) == 6600);
    CHECK(parseMpdPort(" 6600 ").value_or(0) == 6600);
    CHECK(parseMpdPort("1").value_or(0) == 1);
    CHECK(parseMpdPort("65535").value_or(0) == 65535);
    CHECK(!parseMpdPort("").has_value());
    CHECK(!parseMpdPort("abc").has_value());
    CHECK(!parseMpdPort("6600x").has_value());
    CHECK(!parseMpdPort("0").has_value());
    CHECK(!parseMpdPort("65536").has_value());
    CHECK(!parseMpdPort("-1").has_value());
  }

  void testSocketHostsAndDisplay() {
    CHECK(isMpdSocketHost("/run/user/1000/mpd/socket"));
    CHECK(isMpdSocketHost("@mpd-abstract"));
    CHECK(!isMpdSocketHost("localhost"));
    CHECK(!isMpdSocketHost("192.168.1.10"));
    CHECK(!isMpdSocketHost(""));

    CHECK_EQ_STR(displayMpdEndpoint("localhost", 6600), "localhost:6600");
    CHECK_EQ_STR(displayMpdEndpoint("nas.local", 7700), "nas.local:7700");
    CHECK_EQ_STR(displayMpdEndpoint("/run/user/1000/mpd/socket", 0), "/run/user/1000/mpd/socket");
    CHECK_EQ_STR(displayMpdEndpoint("/run/user/1000/mpd/socket", 6600), "/run/user/1000/mpd/socket");
    CHECK_EQ_STR(displayMpdEndpoint("", 6600), "—");
    CHECK_EQ_STR(displayMpdEndpoint(MpdEndpoint{.host = "example.org", .port = 6601}), "example.org:6601");
  }

  void testTrimField() {
    CHECK_EQ_STR(trimField("  localhost\t"), "localhost");
    CHECK_EQ_STR(trimField("no spaces"), "no spaces");
    CHECK_EQ_STR(trimField("  "), "");
    CHECK_EQ_STR(trimField(""), "");
  }

  void testFindExecutable() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "sirinia-endpoint-test-bin";
    fs::create_directories(dir, ec);
    const fs::path fake = dir / "mpd";
    {
      std::ofstream out(fake);
      out << "#!/bin/sh\n";
    }
    fs::permissions(fake, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read, ec);

    CHECK_EQ_STR(findMpdExecutable(dir.string() + ":/nonexistent"), fake.string());
    CHECK_EQ_STR(findMpdExecutable("/nonexistent"), "");
    CHECK_EQ_STR(findMpdExecutable(""), "");
    fs::remove_all(dir, ec);
  }

  // Bind a loopback listener on an ephemeral port; returns {fd, port}
  // or {-1, 0}. The caller closes the fd (port then refuses connects).
  std::pair<int, unsigned> makeLoopbackListener() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return {-1, 0};
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || ::listen(fd, 4) != 0) {
      ::close(fd);
      return {-1, 0};
    }
    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
      ::close(fd);
      return {-1, 0};
    }
    return {fd, static_cast<unsigned>(::ntohs(address.sin_port))};
  }

  void testTcpProbe() {
    const auto [fd, port] = makeLoopbackListener();
    CHECK(fd >= 0 && port != 0);
    if (fd < 0) {
      return;
    }
    CHECK(tcpEndpointResponds("127.0.0.1", port, 500));
    ::close(fd);
    // Just-closed listener port: connection refused, probe says false.
    CHECK(!tcpEndpointResponds("127.0.0.1", port, 500));
    CHECK(!tcpEndpointResponds("127.0.0.1", 0, 500));
    CHECK(!tcpEndpointResponds("", 6600, 500));
  }

  void testSocketCandidates() {
    const auto candidates = localMpdSocketCandidates("/run/user/1000", "/home/tester");
    CHECK(candidates.size() == 2);
    if (candidates.size() == 2) {
      CHECK_EQ_STR(candidates[0], "/run/user/1000/mpd/socket");
      CHECK_EQ_STR(candidates[1], "/home/tester/.mpd/socket");
    }
    CHECK(localMpdSocketCandidates("", "").empty());
    CHECK(!isSocketFile("/definitely/not/a/socket"));
  }

  void testStreamHelpers() {
    CHECK(isStreamOutputPlugin("httpd"));
    CHECK(isStreamOutputPlugin("shout"));
    CHECK(isStreamOutputPlugin("HTTPD"));
    CHECK(!isStreamOutputPlugin("pulse"));
    CHECK(!isStreamOutputPlugin("alsa"));
    CHECK(!isStreamOutputPlugin(""));

    CHECK_EQ_STR(outputPluginCaption("httpd"), "HTTP stream · httpd");
    CHECK_EQ_STR(outputPluginCaption("shout"), "HTTP stream · shout");
    CHECK_EQ_STR(outputPluginCaption("pulse"), "pulse");

    const MpdEndpoint host{.host = "nas.local", .port = 6600};
    CHECK_EQ_STR(streamUrlHint(host, 8000, "mpd.flac").value_or(""), "http://nas.local:8000/mpd.flac");
    CHECK_EQ_STR(streamUrlHint(host, 8000, "/mpd.flac").value_or(""), "http://nas.local:8000/mpd.flac");
    CHECK_EQ_STR(streamUrlHint(host, 18000, "mpd.flac").value_or(""), "http://nas.local:18000/mpd.flac");
    CHECK_EQ_STR(streamUrlHint(host, 8000, "").value_or(""), "http://nas.local:8000/");
    CHECK(!streamUrlHint(host, 0, "mpd.flac").has_value());
    CHECK(!streamUrlHint(host, 65536, "mpd.flac").has_value());
    CHECK(!streamUrlHint(MpdEndpoint{.host = "/run/user/1000/mpd/socket", .port = 0}, 8000, "mpd.flac")
               .has_value());
    CHECK(!streamUrlHint(MpdEndpoint{.host = "@mpd-abstract", .port = 0}, 8000, "mpd.flac").has_value());
    CHECK(!streamUrlHint(MpdEndpoint{.host = "", .port = 6600}, 8000, "mpd.flac").has_value());
    CHECK_EQ_STR(streamUrlHint(MpdEndpoint{.host = "::1", .port = 6600}, 8000, "mpd.flac").value_or(""),
                 "http://[::1]:8000/mpd.flac");

    CHECK(isValidStreamUrl("http://radio.example/stream"));
    CHECK(isValidStreamUrl("https://radio.example/stream.mp3?x=1"));
    CHECK(isValidStreamUrl("http://127.0.0.1:18000/mpd.flac"));
    CHECK(isValidStreamUrl("http://localhost:8000/"));
    CHECK(!isValidStreamUrl(""));
    CHECK(!isValidStreamUrl("http://"));
    CHECK(!isValidStreamUrl("http:///path"));
    CHECK(!isValidStreamUrl("https://"));
    CHECK(!isValidStreamUrl("ftp://radio.example/stream"));
    CHECK(!isValidStreamUrl("radio.example/stream"));
    CHECK(!isValidStreamUrl("http://radio.example/my stream"));
    CHECK(!isValidStreamUrl(" http://radio.example/stream"));
    CHECK(!isValidStreamUrl("http://radio.example/stream "));
  }

} // namespace

int main() {
  testResolutionPrecedence();
  testPortParsing();
  testSocketHostsAndDisplay();
  testTrimField();
  testFindExecutable();
  testTcpProbe();
  testSocketCandidates();
  testStreamHelpers();
  return testharness::report("mpd-endpoint");
}
