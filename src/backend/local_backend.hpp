#pragma once

#include "backend/backend.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

namespace mpdplayer {

  // Local-files backend: scans one configured music folder (TagLib
  // metadata), serves library/folders/artwork from the in-memory
  // catalog, keeps the queue itself, and plays audio through an mpv
  // subprocess driven over its IPC socket (the same engine pattern as
  // LocalStreamPlayer, generalized to files). Playlists are standard
  // Extended M3U8 files in Sirinia's playlists directory, so other
  // players (mpv, VLC, foobar2000, ...) can open them directly.
  // Lyrics come from embedded tags and/or same-name .lrc sidecars.
  //
  // Threading mirrors MpdWorker/MockBackend: request* methods enqueue
  // jobs from the UI thread; one job thread owns all library/playback
  // state and the mpv IPC connection, posting WorkerUpdates through
  // DeferredCall. The thread also wakes every 100 ms to drain mpv
  // events (end-file drives track advance).
  class LocalBackend final : public IMusicBackend {
  public:
    LocalBackend();
    ~LocalBackend() override;
    LocalBackend(const LocalBackend&) = delete;
    LocalBackend& operator=(const LocalBackend&) = delete;

    void setUpdateCallback(UpdateCallback callback) override;
    [[nodiscard]] BackendCapabilities capabilities() const override;
    void configureBackend(BackendConfig config) override;
    void requestReconnect(BackendConfig config) override;
    void probeEndpoint(BackendConfig config) override;
    void start() override;
    void stop() override;

    void requestLoad() override;
    void requestRefresh() override;
    void requestPlaylistSync(bool eventTriggered = false) override;
    void startRescan() override;
    void loadFolder(const std::string& path) override;
    void loadPlaylistTracks(const std::string& name) override;
    void loadOutputs() override;

    void togglePause() override;
    void stopPlayback() override;
    void setVolume(int volume) override;
    void setShuffle(bool shuffle) override;
    void setRepeatMode(int mode) override;
    void setConsume(bool consume) override;
    void setOutputEnabled(int id, bool enabled) override;
    void playNext() override;
    void playPrevious() override;
    void seekCurrent(double seconds) override;
    void playQueuePos(int pos) override;
    void deleteQueuePos(int pos) override;
    void moveQueuePos(int from, int to) override;
    void clearQueue() override;
    void playContext(std::vector<std::string> uris, int startIndex) override;
    void addToQueue(std::vector<std::string> uris) override;
    void addPlaylistToQueue(const std::string& name) override;
    void addFolderToQueue(const std::string& path) override;
    void insertQueueAt(int pos, std::vector<std::string> uris) override;
    void replaceQueueNoPlay(std::vector<std::string> uris) override;
    void playPlaylist(const std::string& name) override;
    void playFolder(const std::string& path, const std::string& startUri = {}) override;

    void createPlaylist(const std::string& name) override;
    void deletePlaylist(const std::string& name) override;
    void renamePlaylist(const std::string& from, const std::string& to) override;
    void addTracksToPlaylist(const std::string& name, std::vector<std::string> uris) override;
    void addFolderToPlaylist(const std::string& name, const std::string& path) override;
    void removePlaylistTracks(const std::string& name, std::vector<int> positions) override;
    void movePlaylistTrack(const std::string& name, int from, int to) override;
    void clearPlaylist(const std::string& name) override;
    void saveQueueAsPlaylist(const std::string& name, int mode) override;

    void fetchArtwork(const std::string& key, const std::string& uri, const std::string& realUri,
                      const std::filesystem::path& cachePath) override;
    void fetchLyrics(const Track& track) override;

  private:
    enum class JobKind : std::uint8_t {
      Load,
      Refresh,
      Toggle,
      Stop,
      SetVolume,
      SetRandom,
      SetRepeatMode,
      SetConsume,
      StartRescan,
      LoadOutputs,
      SetOutputEnabled,
      Next,
      Previous,
      Seek,
      PlayPos,
      DeletePos,
      MovePos,
      Clear,
      PlayContext,
      AddToQueue,
      AddPlaylist,
      AddFolder,
      InsertAt,
      ReplaceNoPlay,
      PlayPlaylist,
      CreatePlaylist,
      DeletePlaylist,
      RenamePlaylist,
      AddTracksToPlaylist,
      AddFolderToPlaylist,
      RemovePlaylistTracks,
      MovePlaylistTrack,
      ClearPlaylist,
      SaveQueueAsPlaylist,
      LoadPlaylistTracks,
      SyncPlaylists,
      FetchArtwork,
      FetchLyrics,
      LoadFolder,
      PlayFolder,
      Reconnect,
      ProbeEndpoint,
    };

    struct Job {
      JobKind kind = JobKind::Refresh;
      std::string uri;
      std::string realUri;
      std::string name;
      std::string key;
      std::filesystem::path path;
      std::vector<std::string> uris;
      std::vector<int> positions;
      int a = 0;
      int b = 0;
      double seekSeconds = 0.0;
    };

    enum class PlaybackState : std::uint8_t { Stop, Play, Pause };

    struct EngineEvent {
      std::string event;
      std::string reason; // end-file only
    };

    void enqueue(Job job);
    void threadLoop();
    void execute(const Job& job);
    void post(WorkerUpdate update);
    void postLibrary();
    void postPlayback();
    void postPlaylistMetadata(std::vector<PlaylistInfo> infos, bool eventTriggered);
    void postPlaylistOperation(const Job& job, bool ok, const std::string& error);
    [[nodiscard]] static bool isPlaylistMutation(JobKind kind);
    [[nodiscard]] static const char* playlistOperationLabel(JobKind kind);

    // Configuration (written by configureBackend on the UI thread,
    // read by the job thread; guarded by m_configMutex).
    [[nodiscard]] std::string configuredMusicDir() const;
    void setConfiguredMusicDir(std::string dir);

    void scanLibrary();
    [[nodiscard]] bool buildLibrary(LibrarySnapshot& out) const;
    bool buildPlayback(PlaybackSnapshot& out);
    [[nodiscard]] std::optional<Track> findTrack(const std::string& uri) const;
    [[nodiscard]] std::filesystem::path trackFilePath(const Track& track) const;
    [[nodiscard]] std::vector<Track> folderTracksList(const std::string& path) const;
    void fillFolderListing(const std::string& path, FolderListing& out) const;

    // M3U8 playlist files.
    [[nodiscard]] std::filesystem::path playlistsDir() const;
    [[nodiscard]] static bool validPlaylistName(const std::string& name);
    [[nodiscard]] std::optional<std::filesystem::path> playlistFilePath(const std::string& name) const;
    [[nodiscard]] std::optional<std::vector<std::string>> readPlaylistEntries(
        const std::filesystem::path& path) const;
    bool writePlaylistEntries(const std::string& name, const std::vector<std::string>& entries, std::string& error);
    [[nodiscard]] std::string entryForTrack(const Track& track) const;
    [[nodiscard]] std::vector<Track> tracksForEntries(const std::vector<std::string>& entries) const;
    [[nodiscard]] std::optional<std::vector<Track>> playlistTracks(const std::string& name) const;
    void refreshPlaylistInfos();

    void handleFetchArtwork(const Job& job);
    void handleFetchLyrics(const Job& job);

    // mpv subprocess engine (job thread only).
    bool ensureEngine();
    void stopEngine();
    bool engineSend(const std::string& line);
    void engineLoadFile(const std::filesystem::path& path);
    void engineSetPaused(bool paused);
    void engineSeek(double seconds);
    void engineSetVolume(int volume);
    std::optional<double> engineQueryDouble(const char* property);
    void drainEngineEvents();
    void handleEngineEvent(const EngineEvent& event);

    // Playback state machine (job thread only).
    void playAtPosition(int pos, bool autoplay);
    void stopEnginePlayback();
    void advanceAfterEnd(const std::string& reason);
    [[nodiscard]] int randomOtherPosition() const;

    UpdateCallback m_onUpdate;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_refreshQueued{false};
    std::atomic<bool> m_playlistSyncQueued{false};
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<Job> m_jobs;

    mutable std::mutex m_configMutex;
    std::string m_musicDirInput;

    // Library state (job thread).
    bool m_ready = false;
    bool m_connected = false;
    bool m_updatingDb = false;
    std::string m_error;
    std::vector<Track> m_tracks;
    std::vector<Album> m_albums;
    std::vector<PlaylistInfo> m_playlistInfos;

    // Playback state (job thread).
    std::vector<Track> m_queue;
    int m_pos = -1;
    PlaybackState m_state = PlaybackState::Stop;
    double m_elapsed = 0.0;
    double m_engineDuration = 0.0;
    bool m_random = false;
    bool m_repeat = false;
    int m_single = 0; // 0 off, 1 on, 2 oneshot (MPD semantics)
    bool m_consume = false;
    int m_volume = 100;

    // mpv engine state (job thread).
    pid_t m_mpvPid = -1;
    int m_mpvFd = -1;
    std::string m_mpvSocketPath;
    std::string m_mpvBuffer;
    std::vector<EngineEvent> m_pendingEvents;
    bool m_mpvUnavailable = false;
    std::string m_engineError;
    int m_nextRequestId = 1;

    mutable std::mt19937 m_rng{std::random_device{}()};
  };

} // namespace mpdplayer
