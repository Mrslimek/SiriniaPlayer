#pragma once

#include "backend/backend.hpp"
#include "backend/mock_backend.hpp"
#include "backend/mpd/mpd_worker.hpp"

#include <memory>
#include <string>

namespace mpdplayer {

  // IMusicBackend implementation backed by a real MPD server. When no
  // server answers (initial load or reconnect fails), it falls back to
  // MockBackend exactly like the pre-refactor worker did, so every UI
  // control keeps working offline; a later successful reconnect
  // switches back to the real server. ProbeEndpoint always runs
  // against the real worker (throwaway connection, live session —
  // mock or real — untouched). All commands route to the active
  // backend; stale real-worker updates are dropped while mock is
  // active (except probe/reconnect results).
  class MpdBackend final : public IMusicBackend {
  public:
    MpdBackend();
    ~MpdBackend() override;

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
    void pauseForHandover() override;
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
    [[nodiscard]] IMusicBackend* activeBackend();
    void forward(WorkerUpdate update);
    void onRealUpdate(WorkerUpdate update);
    void onMockUpdate(WorkerUpdate update);
    void activateMock(const std::string& error);
    void ensureRealStarted();

    MpdWorker m_real;
    std::unique_ptr<MockBackend> m_mock;
    IMusicBackend* m_active = nullptr;
    UpdateCallback m_callback;
    bool m_started = false;
    bool m_expectingLoadResult = false;
    bool m_reconnectPending = false;
    // Both child dispatchers capture this guard so DeferredCall
    // deliveries queued before destruction become no-ops afterwards.
    std::shared_ptr<void> m_aliveGuard = std::make_shared<int>(0);
  };

} // namespace mpdplayer
