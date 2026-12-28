#pragma once

#include "backend/backend.hpp"
#include "models/models.hpp"
#include "backend/mpd/mpd_client.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mpdplayer {

  // Real MPD server worker: owns the single mpd_connection on its thread
  // and serializes every job. Results reach the UI through DeferredCall,
  // so the UI thread only ever applies finished WorkerUpdates. There is
  // no mock fallback here — MpdBackend composes MockBackend above this
  // worker when no server answers.
  class MpdWorker final : public IMusicBackend {
  public:
    using UpdateCallback = IMusicBackend::UpdateCallback;

    MpdWorker();
    ~MpdWorker() override;
    MpdWorker(const MpdWorker&) = delete;
    MpdWorker& operator=(const MpdWorker&) = delete;

    void setUpdateCallback(UpdateCallback callback) override;
    [[nodiscard]] BackendCapabilities capabilities() const override;
    void configureBackend(BackendConfig config) override;
    void requestReconnect(BackendConfig config) override;
    void probeEndpoint(BackendConfig config) override;
    // Endpoint used by the first connection; call before start(). The
    // application resolves it (environment > saved settings > default).
    void configureEndpoint(std::string host, unsigned port, std::string password);
    // Switch endpoints at runtime on the worker thread: disconnects the
    // old server, connects the new one, reloads library+playback, and
    // posts a ConnectionResult update with the outcome.
    void requestReconnect(std::string host, unsigned port, std::string password);
    // Health-check a candidate endpoint on a throwaway connection
    // (connect + password + status): the live session and endpoint are
    // untouched either way. Posts ConnectionProbeResult.
    void probeEndpoint(std::string host, unsigned port, std::string password);
    void start();
    void stop();

    // All request* methods are safe to call from the UI thread.
    void requestLoad();
    void requestRefresh();
    // Targeted stored-playlist metadata refresh (names/Last-Modified/
    // counts only, no library reload). Event-triggered calls (MPD
    // idle) are never coalesced away; polling calls are.
    void requestPlaylistSync(bool eventTriggered = false);
    void togglePause();
    void stopPlayback();
    void pauseForHandover();
    void setVolume(int volume);
    void setShuffle(bool shuffle);
    void setRepeatMode(int mode);
    void setConsume(bool consume);
    void startRescan();
    void loadOutputs();
    void setOutputEnabled(int id, bool enabled);
    void playNext();
    void playPrevious();
    void seekCurrent(double seconds);
    void playQueuePos(int pos);
    void deleteQueuePos(int pos);
    void moveQueuePos(int from, int to);
    void clearQueue();
    // Replace the whole queue with `uris` and start at `startIndex`
    // (the one consistent Play semantics — see ROADMAP/spec).
    void playContext(std::vector<std::string> uris, int startIndex);
    // Append URIs to the end of the queue without replacing it or
    // starting playback (the "Add to queue" menu action; duplicates
    // are kept, unplayable URIs are skipped).
    void addToQueue(std::vector<std::string> uris);
    // Append a whole playlist / a folder's recursive track list to
    // the queue (same resolution as playFolder, but appending).
    void addPlaylistToQueue(const std::string& name);
    void addFolderToQueue(const std::string& path);
    // Insert URIs at a queue position (append + move per URI, in
    // order); used to undo deletions. Playback is not started.
    void insertQueueAt(int pos, std::vector<std::string> uris);
    // Replace the queue contents without playing (used to undo a
    // queue clear; playback stays stopped).
    void replaceQueueNoPlay(std::vector<std::string> uris);
    void playPlaylist(const std::string& name);
    // Stored-playlist management (server-side, shared across clients).
    // Mutations post a fresh Library update when done.
    void createPlaylist(const std::string& name);
    void deletePlaylist(const std::string& name);
    void renamePlaylist(const std::string& from, const std::string& to);
    void addTracksToPlaylist(const std::string& name, std::vector<std::string> uris);
    // Append a folder's recursive track list to a stored playlist
    // (same resolution as playFolder/addFolderToQueue).
    void addFolderToPlaylist(const std::string& name, const std::string& path);
    void removePlaylistTracks(const std::string& name, std::vector<int> positions);
    void movePlaylistTrack(const std::string& name, int from, int to);
    void clearPlaylist(const std::string& name);
    // Save the server queue as a playlist: mode 0 = create (fail if
    // the name exists), 1 = append queue, 2 = replace contents.
    void saveQueueAsPlaylist(const std::string& name, int mode);
    void loadPlaylistTracks(const std::string& name);
    void loadFolder(const std::string& path);
    // Replace the queue with the folder's recursive track list
    // (deterministic entry order), starting at `startUri` if given.
    void playFolder(const std::string& path, const std::string& startUri = {});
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
      PauseForHandover,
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
    void idleLoop();
    void execute(const Job& job);
    void post(WorkerUpdate update);
    void postPlayback();
    void postLibrary();
    void postPlaylistMetadata(std::vector<PlaylistInfo> infos, bool eventTriggered);
    void postPlaylistOperation(const Job& job, bool ok, const std::string& error);
    void interruptIdle();
    [[nodiscard]] static bool isPlaylistMutation(JobKind kind);
    [[nodiscard]] static const char* playlistOperationLabel(JobKind kind);

    bool ensureRealConnection(std::string& error);
    void markDisconnected(const std::string& error);
    static bool readLocalArtwork(const std::string& uri, const std::string& realUri, std::vector<std::uint8_t>& out);

    bool resolveFolderTracks(const std::string& path, std::vector<std::string>& outUris, std::string& error);
    // Clear the queue, add every URI that MPD accepts (skipping bad
    // ones), and start at startIndex (adjusted for skipped adds).
    bool replaceQueueAndPlay(const std::vector<std::string>& uris, int startIndex, std::string& error);
    // Append every URI MPD accepts to the queue end (skipping bad
    // ones); returns how many were added. Never clears or plays.
    int appendUrisToQueue(const std::vector<std::string>& uris);

    UpdateCallback m_onUpdate;
    std::thread m_thread;
    std::thread m_idleThread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_refreshQueued{false};
    std::atomic<bool> m_playlistSyncQueued{false};
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<Job> m_jobs;
    // pauseForHandover() acknowledgment: set by the worker thread when
    // the priority pause job has been executed.
    std::mutex m_handoverMutex;
    std::condition_variable m_handoverCv;
    bool m_handoverAck = false;

    MpdClient m_client;
    bool m_connected = false;
    bool m_loggedConnect = false;
    // Endpoint fields are read by the idle thread too: guard them
    // with m_endpointMutex and bump m_endpointGeneration whenever
    // they change so a blocked idle recv can be interrupted.
    std::mutex m_endpointMutex;
    std::condition_variable m_idleCv;
    std::atomic<std::uint64_t> m_endpointGeneration{1};
    std::atomic<int> m_idleFd{-1};
    std::string m_host = "localhost";
    unsigned m_port = 6600;
    std::string m_password;
    std::string m_lastError;
  };

} // namespace mpdplayer
