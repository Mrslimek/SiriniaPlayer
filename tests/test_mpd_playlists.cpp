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

#include "core/deferred_call.h"
#include "mpd/mpd_worker.hpp"
#include "test_harness.hpp"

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

  // Baseline outputs load (single null output in the sandbox).
  worker.loadOutputs();
  CHECK(pumpUntil([] { return g_outputs.has_value() && g_outputs->size() == 1 && (*g_outputs)[0].enabled; }));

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
  CHECK(pumpUntil([] { return g_outputs.has_value() && g_outputs->size() == 1 && !(*g_outputs)[0].enabled; }, 12000));
  {
    MpdClient external;
    std::string externalError;
    CHECK(external.connect(host, port, "", 2500, externalError));
    g_outputs.reset();
    CHECK(external.setOutputEnabled(0, true, externalError));
    external.disconnect();
  }
  CHECK(pumpUntil([] { return g_outputs.has_value() && g_outputs->size() == 1 && (*g_outputs)[0].enabled; }, 12000));

  worker.stop();
  return testharness::report("mpd-playlists");
}
