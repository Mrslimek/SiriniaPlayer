// Integration test for stored-playlist management against a *sandbox*
// MPD (tests/sandbox-mpd.sh, port 16600, throwaway state). Exercises
// the real worker+libmpdclient path: create playlist, add/remove/move
// tracks, rename, save-queue-as-playlist, delete — and verifies the
// Library/PlaylistTracks updates the UI would receive.
//
// Gated: without SIRINIA_TEST_MPD_PORT set the test passes trivially
// (skipped), so `meson test` stays green on machines with no sandbox.
// Run manually:
//   tests/sandbox-mpd.sh start
//   SIRINIA_TEST_MPD_PORT=16600 ./build/test_mpd_playlists
//   tests/sandbox-mpd.sh stop
//
// With MPD_SANDBOX_HTTPD=1 on the sandbox start and
// SIRINIA_TEST_HTTPD_PORT=18000 here, the HTTP-streaming section
// (enable httpd output, play, fetch FLAC bytes, play the stream URL
// back through the queue) also runs.

#include "core/deferred_call.h"
#include "backend/mpd/mpd_worker.hpp"
#include "test_harness.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace mpdplayer;

namespace {

  std::optional<LibrarySnapshot> g_library;
  std::optional<PlaybackSnapshot> g_playback;
  std::optional<std::vector<Track>> g_playlistTracks;
  std::string g_playlistTracksName;
  bool g_lastOperationOk = false;
  bool g_lastOperationSeen = false;
  std::string g_lastOperationLabel;
  bool g_playlistEventSeen = false;
  std::optional<std::vector<AudioOutputInfo>> g_outputs;
  std::optional<WorkerUpdate> g_probeResult;

  bool pumpUntil(const std::function<bool()>& done, int timeoutMs = 8000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
      for (auto& fn : DeferredCall::takePending()) {
        if (fn) {
          fn();
        }
      }
      if (done()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return done();
  }

  bool libraryHas(const std::string& name) {
    return g_library.has_value() &&
        std::ranges::any_of(g_library->playlists, [&name](const PlaylistInfo& info) { return info.name == name; });
  }

  int playlistTrackCount(const std::string& name) {
    if (!g_library.has_value()) {
      return -2;
    }
    for (const PlaylistInfo& info : g_library->playlists) {
      if (info.name == name) {
        return info.trackCount;
      }
    }
    return -2;
  }

  bool tracksAre(const std::string& name, const std::vector<std::string>& uris) {
    if (!g_playlistTracks.has_value() || g_playlistTracksName != name ||
        g_playlistTracks->size() != uris.size()) {
      return false;
    }
    for (std::size_t i = 0; i < uris.size(); ++i) {
      if ((*g_playlistTracks)[i].uri != uris[i]) {
        return false;
      }
    }
    return true;
  }

  bool hasOutput(int id, bool enabled) {
    return g_outputs.has_value() &&
        std::ranges::any_of(*g_outputs,
                            [id, enabled](const AudioOutputInfo& output) {
                              return output.id == id && output.enabled == enabled;
                            });
  }

  // Fetch the sandbox httpd stream (Phase C): connect like a phone or
  // mpv would, read until the FLAC magic has arrived and at least a
  // few KiB are buffered (headers precede the raw stream). Returns
  // true when both hold within the timeout.
  bool fetchStreamBytes(unsigned port, std::string& bytes, int timeoutMs = 15000) {
    bytes.clear();
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = ::htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    const std::string request = "GET /mpd.flac HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
    if (ok) {
      ok = ::send(fd, request.data(), request.size(), 0) == static_cast<ssize_t>(request.size());
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (ok && std::chrono::steady_clock::now() < deadline && bytes.size() < 8192) {
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLIN;
      if (::poll(&pfd, 1, 500) <= 0) {
        continue;
      }
      char buffer[4096];
      const ssize_t received = ::recv(fd, buffer, sizeof(buffer), 0);
      if (received <= 0) {
        break;
      }
      bytes.append(buffer, static_cast<std::size_t>(received));
      if (bytes.size() >= 1024 && bytes.find("fLaC") != std::string::npos) {
        break;
      }
    }
    ::close(fd);
    return bytes.size() >= 1024 && bytes.find("fLaC") != std::string::npos;
  }

} // namespace

int main() {
  const char* portEnv = std::getenv("SIRINIA_TEST_MPD_PORT");
  if (portEnv == nullptr || portEnv[0] == '\0') {
    std::printf("mpd-playlists: skipped (SIRINIA_TEST_MPD_PORT unset)\n");
    return 0;
  }
  const unsigned port = static_cast<unsigned>(std::atoi(portEnv));
  const char* hostEnv = std::getenv("SIRINIA_TEST_MPD_HOST");
  const std::string host = hostEnv != nullptr && hostEnv[0] != '\0' ? hostEnv : "127.0.0.1";

  MpdWorker worker;
  worker.setUpdateCallback([](WorkerUpdate update) {
    if (update.kind == WorkerUpdate::Kind::Library) {
      g_library = std::move(update.library);
    } else if (update.kind == WorkerUpdate::Kind::Playback) {
      g_playback = std::move(update.playback);
    } else if (update.kind == WorkerUpdate::Kind::PlaylistTracks) {
      g_playlistTracksName = update.playlistName;
      g_playlistTracks = std::move(update.playlistTracks);
    } else if (update.kind == WorkerUpdate::Kind::PlaylistMetadata) {
      if (update.playlistEvent) {
        g_playlistEventSeen = true;
      }
      if (g_library.has_value()) {
        g_library->playlists = std::move(update.playlistInfos);
      }
    } else if (update.kind == WorkerUpdate::Kind::PlaylistOperation) {
      g_lastOperationSeen = true;
      g_lastOperationOk = update.operationOk;
      g_lastOperationLabel = update.operationLabel;
    } else if (update.kind == WorkerUpdate::Kind::OutputsUpdate && update.outputsOk) {
      g_outputs = std::move(update.outputs);
    } else if (update.kind == WorkerUpdate::Kind::ConnectionProbeResult) {
      g_probeResult = std::move(update);
    }
  });
  worker.configureEndpoint(host, port, "");
  worker.start();
  worker.requestLoad();

  CHECK(pumpUntil([] { return g_library.has_value() && g_library->connected && !g_library->mock; }));
  if (!g_library.has_value() || g_library->allTracks.size() < 2) {
    std::fprintf(stderr, "sandbox library too small (need >= 2 fixture tracks)\n");
    worker.stop();
    return testharness::report("mpd-playlists");
  }
  const std::string uri0 = g_library->allTracks[0].uri;
  const std::string uri1 = g_library->allTracks[1].uri;
  const std::string uri2 = g_library->allTracks[2].uri;

  // Clean slate (previous runs share the sandbox state dir).
  worker.deletePlaylist("TestPL");
  worker.renamePlaylist("TestPL2", "TestPL"); // no-op if absent
  worker.deletePlaylist("SavedQ");
  CHECK(pumpUntil([] { return !libraryHas("TestPL") && !libraryHas("TestPL2") && !libraryHas("SavedQ"); }));

  worker.createPlaylist("TestPL");
  CHECK(pumpUntil([] { return libraryHas("TestPL"); }));

  worker.addTracksToPlaylist("TestPL", {uri0, uri1});
  worker.loadPlaylistTracks("TestPL");
  CHECK(pumpUntil([&] { return tracksAre("TestPL", {uri0, uri1}); }));
  // Counts come from playlistlength in the Library snapshot.
  CHECK(pumpUntil([&] { return playlistTrackCount("TestPL") == 2; }));
  CHECK(g_lastOperationSeen && g_lastOperationOk);

  // Remove the first track, then append it back and move it to front.
  worker.removePlaylistTracks("TestPL", {0});
  worker.loadPlaylistTracks("TestPL");
  CHECK(pumpUntil([&] { return tracksAre("TestPL", {uri1}); }));

  worker.addTracksToPlaylist("TestPL", {uri0});
  worker.movePlaylistTrack("TestPL", 1, 0);
  worker.loadPlaylistTracks("TestPL");
  CHECK(pumpUntil([&] { return tracksAre("TestPL", {uri0, uri1}); }));

  worker.renamePlaylist("TestPL", "TestPL2");
  CHECK(pumpUntil([] { return libraryHas("TestPL2") && !libraryHas("TestPL"); }));

  // Duplicate create must not clobber the existing playlist, and the
  // failure must be reported as an operation result (the channel the
  // UI shows for playlist errors, e.g. permission denied).
  worker.createPlaylist("TestPL2");
  worker.loadPlaylistTracks("TestPL2");
  CHECK(pumpUntil([&] { return tracksAre("TestPL2", {uri0, uri1}); }));
  CHECK(g_lastOperationSeen && !g_lastOperationOk && g_lastOperationLabel == "Create playlist");

  // PlayContext over dead entries: a failing add must not poison the
  // remaining adds via the sticky libmpdclient error — the good
  // tracks still land in the queue and playback starts at uri0.
  worker.playContext({"ghost-missing.mp3", uri0, uri1}, 1);
  CHECK(pumpUntil([&] {
    return g_playback.has_value() && g_playback->connected && !g_playback->mock &&
        g_playback->queue.size() == 2 && g_playback->queue[0].uri == uri0 &&
        g_playback->queue[1].uri == uri1 && g_playback->current.has_value() &&
        g_playback->current->uri == uri0;
  }));

  // Bulk add tracks to a playlist with a dead URI first: the good
  // URI after it must still be added.
  worker.addTracksToPlaylist("TestPL2", {"ghost-missing.mp3", uri0});
  worker.loadPlaylistTracks("TestPL2");
  CHECK(pumpUntil([&] { return tracksAre("TestPL2", {uri0, uri1, uri0}); }));

  // Folder -> playlist: recursive add of the sandbox root (alpha,
  // beta, gamma in sorted order).
  worker.addFolderToPlaylist("TestPL2", "");
  worker.loadPlaylistTracks("TestPL2");
  CHECK(pumpUntil([&] { return tracksAre("TestPL2", {uri0, uri1, uri0, uri0, uri1, uri2}); }));

  CHECK(pumpUntil([&] { return playlistTrackCount("TestPL2") == 6; }));

  // Cross-client sync: rename the playlist through a second,
  // independent connection (like another MPD client would). The
  // worker's idle stored_playlist subscription must deliver a
  // PlaylistMetadata update with the new name without any manual
  // sync request from here.
  {
    MpdClient external;
    std::string externalError;
    CHECK(external.connect(host, port, "", 2500, externalError));
    CHECK(external.renamePlaylist("TestPL2", "ExternallyRenamed", externalError));
    external.disconnect();
  }
  CHECK(pumpUntil([] { return libraryHas("ExternallyRenamed") && !libraryHas("TestPL2"); }, 12000));
  CHECK(g_playlistEventSeen);
  worker.renamePlaylist("ExternallyRenamed", "TestPL2");
  CHECK(pumpUntil([] { return libraryHas("TestPL2") && !libraryHas("ExternallyRenamed"); }));

  // Save the (possibly empty) server queue as a new playlist.
  worker.saveQueueAsPlaylist("SavedQ", 0);
  CHECK(pumpUntil([] { return libraryHas("SavedQ"); }));

  worker.clearPlaylist("TestPL2");
  worker.loadPlaylistTracks("TestPL2");
  CHECK(pumpUntil([&] { return g_playlistTracksName == "TestPL2" && g_playlistTracks->empty(); }));

  worker.deletePlaylist("TestPL2");
  worker.deletePlaylist("SavedQ");
  worker.deletePlaylist("ExternallyRenamed");
  CHECK(pumpUntil(
      [] { return !libraryHas("TestPL2") && !libraryHas("SavedQ") && !libraryHas("ExternallyRenamed"); }));

  // Baseline outputs load (null output id 0; an httpd output may also
  // be present when the sandbox was started with MPD_SANDBOX_HTTPD=1).
  worker.loadOutputs();
  CHECK(pumpUntil([] { return hasOutput(0, true); }));

  // Cross-client output sync: toggle the sandbox null output through
  // a second connection; the worker's idle output subscription must
  // deliver a fresh OutputsUpdate without any manual reload request.
  {
    MpdClient external;
    std::string externalError;
    CHECK(external.connect(host, port, "", 2500, externalError));
    g_outputs.reset();
    CHECK(external.setOutputEnabled(0, false, externalError));
    external.disconnect();
  }
  CHECK(pumpUntil([] { return hasOutput(0, false); }, 12000));
  {
    MpdClient external;
    std::string externalError;
    CHECK(external.connect(host, port, "", 2500, externalError));
    g_outputs.reset();
    CHECK(external.setOutputEnabled(0, true, externalError));
    external.disconnect();
  }
  CHECK(pumpUntil([] { return hasOutput(0, true); }, 12000));

  // HTTP streaming (Phase C), only when the sandbox was started with
  // an httpd output (MPD_SANDBOX_HTTPD=1) and its port is passed as
  // SIRINIA_TEST_HTTPD_PORT: enable the stream output through the
  // worker, play a track on loop, then fetch the stream like an
  // external player would and verify FLAC bytes arrive. Finally play
  // the sandbox's own stream URL through the queue (the C2 inbound
  // path) and confirm it becomes the current track.
  const char* httpdPortEnv = std::getenv("SIRINIA_TEST_HTTPD_PORT");
  if (httpdPortEnv != nullptr && httpdPortEnv[0] != '\0') {
    const unsigned httpdPort = static_cast<unsigned>(std::atoi(httpdPortEnv));
    worker.loadOutputs();
    CHECK(pumpUntil([] {
      return g_outputs.has_value() &&
          std::ranges::any_of(*g_outputs, [](const AudioOutputInfo& output) {
            return output.plugin == "httpd";
          });
    }));
    int httpdId = -1;
    if (g_outputs.has_value()) {
      for (const AudioOutputInfo& output : *g_outputs) {
        if (output.plugin == "httpd") {
          httpdId = output.id;
        }
      }
    }
    CHECK(httpdId >= 0);
    if (httpdId >= 0) {
      worker.setOutputEnabled(httpdId, true);
      CHECK(pumpUntil([&] { return hasOutput(httpdId, true); }, 12000));

      worker.setRepeatMode(2); // loop the 1-second fixture while fetching
      worker.playContext({uri0}, 0);
      CHECK(pumpUntil([&] {
        return g_playback.has_value() && g_playback->current.has_value() &&
            g_playback->current->uri == uri0 && g_playback->state == PlayState::Play;
      }));

      std::string streamBytes;
      const bool fetched = fetchStreamBytes(httpdPort, streamBytes);
      std::printf("mpd-playlists: fetched %zu stream bytes from httpd port %u\n", streamBytes.size(),
                  httpdPort);
      CHECK(fetched);

      // Inbound: the worker adds/plays the stream URL like any queue
      // URI (server-side curl input). Stream tracks report no finite
      // duration; playback must still come up with the URL current.
      const std::string streamUrl = std::format("http://127.0.0.1:{}/mpd.flac", httpdPort);
      worker.playContext({streamUrl}, 0);
      const bool inboundOk = pumpUntil(
          [&] {
            return g_playback.has_value() && g_playback->current.has_value() &&
                g_playback->current->uri == streamUrl;
          },
          15000);
      CHECK(inboundOk);
      if (g_playback.has_value() && g_playback->current.has_value()) {
        std::printf("mpd-playlists: stream track duration=%.3f total=%.3f\n",
                    g_playback->current->durationSeconds, g_playback->totalSeconds);
      }

      worker.setRepeatMode(0);
      worker.playContext({uri0}, 0);
      CHECK(pumpUntil([&] {
        return g_playback.has_value() && g_playback->current.has_value() &&
            g_playback->current->uri == uri0;
      }));
      worker.setOutputEnabled(httpdId, false);
      CHECK(pumpUntil([&] { return hasOutput(httpdId, false); }, 12000));
    }
  }

  // ProbeEndpoint health checks (Settings → Test connection): the
  // sandbox endpoint answers with a version; a dead port fails; and a
  // failed probe leaves the live session fully usable (the probe runs
  // on a throwaway connection).
  g_probeResult.reset();
  worker.probeEndpoint(host, port, "");
  CHECK(pumpUntil([] { return g_probeResult.has_value(); }));
  CHECK(g_probeResult.has_value() && g_probeResult->connectionOk);
  CHECK(g_probeResult.has_value() && !g_probeResult->connectionVersion.empty());
  CHECK(g_probeResult.has_value() && g_probeResult->connectionHost == host &&
        g_probeResult->connectionPort == port);

  g_probeResult.reset();
  worker.probeEndpoint("127.0.0.1", 1, "");
  CHECK(pumpUntil([] { return g_probeResult.has_value(); }, 15000));
  CHECK(g_probeResult.has_value() && !g_probeResult->connectionOk);
  CHECK(g_probeResult.has_value() && !g_probeResult->connectionError.empty());

  g_playback.reset();
  worker.requestRefresh();
  CHECK(pumpUntil([] { return g_playback.has_value() && g_playback->connected && !g_playback->mock; }));

  // Repeat modes: each UI mode lands on the server as the expected
  // (repeat, single) combination and reads back through status.
  const auto checkRepeatMode = [&](int mode, bool repeat, int single) {
    g_playback.reset();
    worker.setRepeatMode(mode);
    CHECK(pumpUntil([&] {
      return g_playback.has_value() && g_playback->repeat == repeat && g_playback->single == single;
    }));
  };
  checkRepeatMode(1, true, 0);  // repeat queue
  checkRepeatMode(2, true, 1);  // repeat one
  checkRepeatMode(3, false, 2); // stop after track (oneshot)
  checkRepeatMode(0, false, 0); // off

  worker.stop();
  return testharness::report("mpd-playlists");
}
