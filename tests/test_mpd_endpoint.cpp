// Unit tests for the MPD endpoint resolution / local probe helpers
// (src/backend/mpd/mpd_endpoint.cpp) behind the first-launch setup dialog:
// precedence env > saved > default, port parsing, socket-host
// detection, executable lookup, and the TCP probe against real
// loopback sockets (listening vs. just-closed port).

#include "backend/mpd/mpd_endpoint.hpp"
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

  void testConnectionStrings() {
    const auto parse = [](const char* text) { return parseMpdConnectionString(text); };

    const auto plain = parse("localhost:6600");
    CHECK(plain.error.empty());
    CHECK_EQ_STR(plain.endpoint.host, "localhost");
    CHECK_EQ_INT(plain.endpoint.port, 6600);

    const auto remote = parse("192.168.1.202:6600");
    CHECK(remote.error.empty());
    CHECK_EQ_STR(remote.endpoint.host, "192.168.1.202");
    CHECK_EQ_INT(remote.endpoint.port, 6600);

    const auto noPort = parse("nas.local");
    CHECK(noPort.error.empty());
    CHECK_EQ_STR(noPort.endpoint.host, "nas.local");
    CHECK_EQ_INT(noPort.endpoint.port, 6600);

    const auto customPort = parse("  example.org:7700 ");
    CHECK(customPort.error.empty());
    CHECK_EQ_STR(customPort.endpoint.host, "example.org");
    CHECK_EQ_INT(customPort.endpoint.port, 7700);

    const auto socket = parse("/run/user/1000/mpd/socket");
    CHECK(socket.error.empty());
    CHECK_EQ_STR(socket.endpoint.host, "/run/user/1000/mpd/socket");
    CHECK_EQ_INT(socket.endpoint.port, 0);

    const auto bracketed = parse("[::1]:6600");
    CHECK(bracketed.error.empty());
    CHECK_EQ_STR(bracketed.endpoint.host, "::1");
    CHECK_EQ_INT(bracketed.endpoint.port, 6600);

    const auto bracketedNoPort = parse("[::1]");
    CHECK(bracketedNoPort.error.empty());
    CHECK_EQ_STR(bracketedNoPort.endpoint.host, "::1");
    CHECK_EQ_INT(bracketedNoPort.endpoint.port, 6600);

    const auto bareIpv6 = parse("::1");
    CHECK(bareIpv6.error.empty());
    CHECK_EQ_STR(bareIpv6.endpoint.host, "::1");
    CHECK_EQ_INT(bareIpv6.endpoint.port, 6600);

    // Empty input falls back to the default local server.
    const auto empty = parse("");
    CHECK(empty.error.empty());
    CHECK_EQ_STR(empty.endpoint.host, "localhost");
    CHECK_EQ_INT(empty.endpoint.port, 6600);
    const auto blank = parse("   ");
    CHECK(blank.error.empty());
    CHECK_EQ_STR(blank.endpoint.host, "localhost");
    CHECK_EQ_INT(blank.endpoint.port, 6600);
    CHECK(!parse(":6600").error.empty());
    CHECK(!parse("localhost:").error.empty());
    CHECK(!parse("localhost:abc").error.empty());
    CHECK(!parse("localhost:70000").error.empty());
    CHECK(!parse("[::1").error.empty());
    CHECK(!parse("[]:6600").error.empty());
    CHECK(!parse("local host:6600").error.empty());

    // Round-trip: formatter output parses back to the same endpoint.
    const MpdEndpoint endpoints[] = {
        {.host = "localhost", .port = 6600},
        {.host = "192.168.1.202", .port = 6600},
        {.host = "nas.local", .port = 7700},
        {.host = "::1", .port = 6600},
        {.host = "/run/user/1000/mpd/socket", .port = 0},
    };
    for (const MpdEndpoint& endpoint : endpoints) {
      const auto roundTrip = parseMpdConnectionString(connectionStringForEndpoint(endpoint));
      CHECK(roundTrip.error.empty());
      CHECK(roundTrip.endpoint.host == endpoint.host);
      CHECK(roundTrip.endpoint.port == endpoint.port);
    }
    CHECK_EQ_STR(connectionStringForEndpoint({.host = "::1", .port = 6600}), "[::1]:6600");
    CHECK_EQ_STR(connectionStringForEndpoint({.host = "", .port = 6600}), "localhost:6600");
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

    // Generic PATH lookup (used for the mpv health check in Settings).
    const fs::path fakeMpv = dir / "mpv";
    { std::ofstream out(fakeMpv); out << "#!/bin/sh\n"; }
    fs::permissions(fakeMpv, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read, ec);
    CHECK_EQ_STR(findExecutableOnPath("mpv", dir.string()), fakeMpv.string());
    CHECK_EQ_STR(findExecutableOnPath("mpd", dir.string()), fake.string());
    CHECK_EQ_STR(findExecutableOnPath("sirinia-no-such-tool", dir.string()), "");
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
  testConnectionStrings();
  testTrimField();
  testFindExecutable();
  testTcpProbe();
  testSocketCandidates();
  testStreamHelpers();
  return testharness::report("mpd-endpoint");
}
