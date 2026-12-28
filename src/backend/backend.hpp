#pragma once

#include "models/models.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mpdplayer {

  // Backend-agnostic connection/configuration handed to a backend at
  // startup and on reconnect/probe. `endpoint` is a single connection
  // string whose meaning is backend-specific (for MPD: `host:port`,
  // `[ipv6]:port`, or a Unix socket path; empty means the backend
  // default, localhost:6600 for MPD).
  struct BackendConfig {
    std::string endpoint;
    std::string password;
  };

  // What a backend can do, so the UI can enable/disable features per
  // backend instead of assuming every source is a full MPD server.
  struct BackendCapabilities {
    bool playlists = false; // stored playlists (list + management)
    bool outputs = false;   // audio output enumeration/toggling
    bool folders = false;   // directory browsing
    bool rescan = false;    // trigger a library rescan
    bool artwork = true;    // cover artwork fetching
    bool lyrics = false;    // embedded/sidecar/server lyrics for tracks
    bool albums = false;    // album catalog/browsing
    bool artists = false;   // artist catalog/browsing
    bool tracks = false;    // flat track catalog/browsing
    bool search = false;    // library search over the catalog
  };

  // One music source + playback backend (MPD today; local files and
  // Subsonic/Jellyfin-style servers are future implementations).
  // The UI/Application side only ever sees WorkerUpdate snapshots
  // (library/playback/artwork/playlists/outputs) and issues commands
  // through this interface; all transport specifics stay inside the
  // implementation. All request* methods are safe to call from the
  // UI thread; results arrive via the update callback.
  //
  // The method set mirrors the original MpdWorker API (behavior-
  // preserving extraction), but connection handling is generic:
  // BackendConfig + capabilities() instead of MPD-flavored
  // host/port/password parameters.
  class IMusicBackend {
  public:
    using UpdateCallback = std::function<void(WorkerUpdate)>;

    virtual ~IMusicBackend() = default;
    IMusicBackend(const IMusicBackend&) = delete;
    IMusicBackend& operator=(const IMusicBackend&) = delete;

    virtual void setUpdateCallback(UpdateCallback callback) = 0;
    [[nodiscard]] virtual BackendCapabilities capabilities() const = 0;
    // Configuration used by the first connection; call before start().
    virtual void configureBackend(BackendConfig config) = 0;
    // Switch configuration at runtime (disconnect old, connect new,
    // reload library+playback, post ConnectionResult with outcome).
    virtual void requestReconnect(BackendConfig config) = 0;
    // Health-check a candidate configuration on a throwaway
    // connection; the live session is untouched either way.
    virtual void probeEndpoint(BackendConfig config) = 0;
    virtual void start() = 0;
    virtual void stop() = 0;

    // Library / browsing
    virtual void requestLoad() = 0;
    virtual void requestRefresh() = 0;
    // Targeted stored-playlist metadata refresh (names/Last-Modified/
    // counts only, no library reload). Event-triggered calls are
    // never coalesced away; polling calls are.
    virtual void requestPlaylistSync(bool eventTriggered = false) = 0;
    virtual void startRescan() = 0;
    virtual void loadFolder(const std::string& path) = 0;
    virtual void loadPlaylistTracks(const std::string& name) = 0;
    virtual void loadOutputs() = 0;

    // Transport / queue
    virtual void togglePause() = 0;
    virtual void stopPlayback() = 0;
    // Best-effort pause of audible playback before this instance is
    // destroyed on a playback-source handover (the user is about to
    // play from a different source). Blocking: implementations wait
    // (bounded) for the pause to take effect. Default no-op for
    // backends whose stop() already silences output (local engine
    // process, simulated playback); server-side playback (MPD)
    // survives a disconnect and must be paused explicitly.
    virtual void pauseForHandover() {}
    virtual void setVolume(int volume) = 0;
    virtual void setShuffle(bool shuffle) = 0;
    virtual void setRepeatMode(int mode) = 0;
    virtual void setConsume(bool consume) = 0;
    virtual void setOutputEnabled(int id, bool enabled) = 0;
    virtual void playNext() = 0;
    virtual void playPrevious() = 0;
    virtual void seekCurrent(double seconds) = 0;
    virtual void playQueuePos(int pos) = 0;
    virtual void deleteQueuePos(int pos) = 0;
    virtual void moveQueuePos(int from, int to) = 0;
    virtual void clearQueue() = 0;
    // Replace the whole queue with `uris` and start at `startIndex`
    // (the one consistent Play semantics — see ROADMAP/spec).
    virtual void playContext(std::vector<std::string> uris, int startIndex) = 0;
    // Append URIs to the end of the queue without replacing it or
    // starting playback (the "Add to queue" menu action; duplicates
    // are kept, unplayable URIs are skipped).
    virtual void addToQueue(std::vector<std::string> uris) = 0;
    virtual void addPlaylistToQueue(const std::string& name) = 0;
    virtual void addFolderToQueue(const std::string& path) = 0;
    // Insert URIs at a queue position (used to undo deletions).
    virtual void insertQueueAt(int pos, std::vector<std::string> uris) = 0;
    // Replace the queue contents without playing (undo of a clear).
    virtual void replaceQueueNoPlay(std::vector<std::string> uris) = 0;
    virtual void playPlaylist(const std::string& name) = 0;
    // Replace the queue with the folder's recursive track list
    // (deterministic entry order), starting at `startUri` if given.
    virtual void playFolder(const std::string& path, const std::string& startUri = {}) = 0;

    // Stored-playlist management (server-side where applicable).
    // Mutations post a fresh Library update when done.
    virtual void createPlaylist(const std::string& name) = 0;
    virtual void deletePlaylist(const std::string& name) = 0;
    virtual void renamePlaylist(const std::string& from, const std::string& to) = 0;
    virtual void addTracksToPlaylist(const std::string& name, std::vector<std::string> uris) = 0;
    virtual void addFolderToPlaylist(const std::string& name, const std::string& path) = 0;
    virtual void removePlaylistTracks(const std::string& name, std::vector<int> positions) = 0;
    virtual void movePlaylistTrack(const std::string& name, int from, int to) = 0;
    virtual void clearPlaylist(const std::string& name) = 0;
    // Save the queue as a playlist: mode 0 = create (fail if the name
    // exists), 1 = append queue, 2 = replace contents.
    virtual void saveQueueAsPlaylist(const std::string& name, int mode) = 0;

    // Artwork
    virtual void fetchArtwork(const std::string& key, const std::string& uri, const std::string& realUri,
                              const std::filesystem::path& cachePath) = 0;
    // Lyrics for one track (embedded/sidecar/server); posts a Lyrics
    // update with lyricsUri echoing track.uri (ok=false when none).
    virtual void fetchLyrics(const Track& track) = 0;

  protected:
    IMusicBackend() = default;
  };

} // namespace mpdplayer
