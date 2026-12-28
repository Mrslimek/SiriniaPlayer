#pragma once

#include "backend/backend.hpp"
#include "backend/mpd/mpd_worker.hpp"

namespace mpdplayer {

  // IMusicBackend implementation backed by the existing MPD worker
  // (which also still owns the mock fallback used when no server
  // answers). Pure forwarding — behavior is unchanged from the
  // pre-refactor Application → MpdWorker wiring.
  class MpdBackend final : public IMusicBackend {
  public:
    MpdBackend() = default;
    ~MpdBackend() override = default;

    void setUpdateCallback(UpdateCallback callback) override;
    void configureEndpoint(std::string host, unsigned port, std::string password) override;
    void requestReconnect(std::string host, unsigned port, std::string password) override;
    void probeEndpoint(std::string host, unsigned port, std::string password) override;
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

  private:
    MpdWorker m_worker;
  };

} // namespace mpdplayer
