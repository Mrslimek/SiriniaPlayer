#pragma once

#include "backend/backend.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mpdplayer {

  // Built-in demo/offline backend: a fixed fake library with mutable
  // queue/playlists/outputs, no server and no audio. Used as the
  // fallback when no MPD server answers (see MpdBackend) and usable
  // standalone. Commands run on its own job thread and report through
  // DeferredCall exactly like MpdWorker does, so the UI cannot tell
  // the difference. Extracted from MpdWorker's former mock mode (P1b);
  // state survives stop/start and re-activation.
  class MockBackend final : public IMusicBackend {
  public:
    MockBackend();
    ~MockBackend() override;
    MockBackend(const MockBackend&) = delete;
    MockBackend& operator=(const MockBackend&) = delete;

    // Error shown in snapshots (e.g. why the real server failed).
    // Set by MpdBackend on activation, before requestLoad().
    void setFallbackError(std::string error);
    [[nodiscard]] const std::string& fallbackError() const { return m_error; }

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
      Reconnect,     // never enqueued; kept for parity with MpdWorker jobs
      ProbeEndpoint, // never enqueued; kept for parity with MpdWorker jobs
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

    void ensureInitialized();
    [[nodiscard]] bool buildLibrary(LibrarySnapshot& out) const;
    bool buildPlayback(PlaybackSnapshot& out);
    [[nodiscard]] std::optional<Track> findTrack(const std::string& uri) const;
    bool playlistTracks(const std::string& name, std::vector<Track>& out) const;
    void syncPlaylistInfos();
    std::vector<Track>* playlistStore(const std::string& name);
    [[nodiscard]] bool folderListing(const std::string& path, FolderListing& out) const;
    [[nodiscard]] bool folderTracks(const std::string& path, std::vector<Track>& out) const;

    UpdateCallback m_onUpdate;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_refreshQueued{false};
    std::atomic<bool> m_playlistSyncQueued{false};
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<Job> m_jobs;

    std::string m_error;
    bool m_ready = false;
    LibrarySnapshot m_library;
    // Mutable stored-playlist store (name -> tracks), seeded in
    // ensureInitialized; mutations keep m_library.playlists in sync.
    std::vector<std::pair<std::string, std::vector<Track>>> m_playlists;
    std::vector<Track> m_queue;
    int m_pos = -1;
    bool m_playing = false;
    int m_volume = 50;
    bool m_random = false;
    bool m_repeat = false;
    int m_singleState = 0; // 0 off, 1 on, 2 oneshot
    int m_updateTicks = 0;
    std::vector<AudioOutputInfo> m_outputs;
    bool m_consume = false;
    double m_elapsed = 0.0;
    std::chrono::steady_clock::time_point m_lastTick{};
  };

} // namespace mpdplayer
