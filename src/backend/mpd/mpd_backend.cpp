#include "backend/mpd/mpd_backend.hpp"

#include <utility>

namespace mpdplayer {

  MpdBackend::MpdBackend() : m_active(&m_real) {
    m_real.setUpdateCallback([this, guard = std::weak_ptr<void>(m_aliveGuard)](WorkerUpdate update) mutable {
      if (guard.lock() != nullptr) {
        onRealUpdate(std::move(update));
      }
    });
  }

  MpdBackend::~MpdBackend() { stop(); }

  void MpdBackend::setUpdateCallback(UpdateCallback callback) { m_callback = std::move(callback); }

  BackendCapabilities MpdBackend::capabilities() const {
    return BackendCapabilities{.playlists = true,
                               .outputs = true,
                               .folders = true,
                               .rescan = true,
                               .artwork = true,
                               .albums = true,
                               .artists = true,
                               .tracks = true,
                               .search = true};
  }

  void MpdBackend::configureBackend(BackendConfig config) { m_real.configureBackend(std::move(config)); }

  void MpdBackend::requestReconnect(BackendConfig config) {
    ensureRealStarted();
    m_expectingLoadResult = false;
    m_reconnectPending = true;
    m_real.requestReconnect(std::move(config));
  }

  void MpdBackend::probeEndpoint(BackendConfig config) {
    ensureRealStarted();
    m_real.probeEndpoint(std::move(config));
  }

  void MpdBackend::start() {
    if (m_started) {
      return;
    }
    m_started = true;
    m_real.start();
    if (m_mock != nullptr) {
      m_mock->start();
    }
  }

  void MpdBackend::stop() {
    m_started = false;
    m_expectingLoadResult = false;
    m_reconnectPending = false;
    m_real.stop();
    if (m_mock != nullptr) {
      m_mock->stop();
    }
  }

  void MpdBackend::ensureRealStarted() {
    if (!m_started) {
      m_started = true;
      m_real.start();
      if (m_mock != nullptr) {
        m_mock->start();
      }
    }
  }

  IMusicBackend* MpdBackend::activeBackend() {
    return m_active != nullptr ? m_active : static_cast<IMusicBackend*>(&m_real);
  }

  void MpdBackend::forward(WorkerUpdate update) {
    if (m_callback != nullptr) {
      m_callback(std::move(update));
    }
  }

  void MpdBackend::activateMock(const std::string& error) {
    m_expectingLoadResult = false;
    m_reconnectPending = false;
    if (m_mock == nullptr) {
      m_mock = std::make_unique<MockBackend>();
      m_mock->setUpdateCallback([this, guard = std::weak_ptr<void>(m_aliveGuard)](WorkerUpdate update) mutable {
        if (guard.lock() != nullptr) {
          onMockUpdate(std::move(update));
        }
      });
    }
    m_mock->setFallbackError(error);
    m_active = m_mock.get();
    m_mock->start();
    m_mock->requestLoad();
  }

  void MpdBackend::onRealUpdate(WorkerUpdate update) {
    using Kind = WorkerUpdate::Kind;
    if (update.kind == Kind::ConnectionProbeResult) {
      // Probes always run against the real worker and are forwarded
      // even while the mock fallback is active.
      forward(std::move(update));
      return;
    }
    if (m_expectingLoadResult && update.kind == Kind::Library) {
      m_expectingLoadResult = false;
      if (!update.library.connected && !update.library.mock) {
        // Initial load found no server: compose the mock fallback
        // (its snapshots replace the real disconnected ones).
        activateMock(update.library.error);
        return;
      }
    }
    if (m_reconnectPending && update.kind == Kind::ConnectionResult) {
      const bool ok = update.connectionOk;
      const std::string error = update.connectionError;
      m_reconnectPending = false;
      m_expectingLoadResult = false;
      forward(std::move(update));
      if (ok) {
        m_active = &m_real;
      } else {
        activateMock(error);
      }
      return;
    }
    if (m_active != static_cast<IMusicBackend*>(&m_real)) {
      // Stale real-worker update while the mock fallback is active.
      return;
    }
    forward(std::move(update));
  }

  void MpdBackend::onMockUpdate(WorkerUpdate update) {
    if (m_active == m_mock.get()) {
      forward(std::move(update));
    }
  }

  void MpdBackend::requestLoad() {
    if (m_mock != nullptr && m_active == m_mock.get()) {
      m_mock->requestLoad();
      return;
    }
    m_expectingLoadResult = true;
    m_real.requestLoad();
  }

  void MpdBackend::requestRefresh() { activeBackend()->requestRefresh(); }
  void MpdBackend::requestPlaylistSync(bool eventTriggered) { activeBackend()->requestPlaylistSync(eventTriggered); }
  void MpdBackend::startRescan() { activeBackend()->startRescan(); }
  void MpdBackend::loadFolder(const std::string& path) { activeBackend()->loadFolder(path); }
  void MpdBackend::loadPlaylistTracks(const std::string& name) { activeBackend()->loadPlaylistTracks(name); }
  void MpdBackend::loadOutputs() { activeBackend()->loadOutputs(); }

  void MpdBackend::togglePause() { activeBackend()->togglePause(); }
  void MpdBackend::stopPlayback() { activeBackend()->stopPlayback(); }
  void MpdBackend::pauseForHandover() { activeBackend()->pauseForHandover(); }
  void MpdBackend::setVolume(int volume) { activeBackend()->setVolume(volume); }
  void MpdBackend::setShuffle(bool shuffle) { activeBackend()->setShuffle(shuffle); }
  void MpdBackend::setRepeatMode(int mode) { activeBackend()->setRepeatMode(mode); }
  void MpdBackend::setConsume(bool consume) { activeBackend()->setConsume(consume); }
  void MpdBackend::setOutputEnabled(int id, bool enabled) { activeBackend()->setOutputEnabled(id, enabled); }
  void MpdBackend::playNext() { activeBackend()->playNext(); }
  void MpdBackend::playPrevious() { activeBackend()->playPrevious(); }
  void MpdBackend::seekCurrent(double seconds) { activeBackend()->seekCurrent(seconds); }
  void MpdBackend::playQueuePos(int pos) { activeBackend()->playQueuePos(pos); }
  void MpdBackend::deleteQueuePos(int pos) { activeBackend()->deleteQueuePos(pos); }
  void MpdBackend::moveQueuePos(int from, int to) { activeBackend()->moveQueuePos(from, to); }
  void MpdBackend::clearQueue() { activeBackend()->clearQueue(); }
  void MpdBackend::playContext(std::vector<std::string> uris, int startIndex) {
    activeBackend()->playContext(std::move(uris), startIndex);
  }
  void MpdBackend::addToQueue(std::vector<std::string> uris) { activeBackend()->addToQueue(std::move(uris)); }
  void MpdBackend::addPlaylistToQueue(const std::string& name) { activeBackend()->addPlaylistToQueue(name); }
  void MpdBackend::addFolderToQueue(const std::string& path) { activeBackend()->addFolderToQueue(path); }
  void MpdBackend::insertQueueAt(int pos, std::vector<std::string> uris) {
    activeBackend()->insertQueueAt(pos, std::move(uris));
  }
  void MpdBackend::replaceQueueNoPlay(std::vector<std::string> uris) {
    activeBackend()->replaceQueueNoPlay(std::move(uris));
  }
  void MpdBackend::playPlaylist(const std::string& name) { activeBackend()->playPlaylist(name); }
  void MpdBackend::playFolder(const std::string& path, const std::string& startUri) {
    activeBackend()->playFolder(path, startUri);
  }

  void MpdBackend::createPlaylist(const std::string& name) { activeBackend()->createPlaylist(name); }
  void MpdBackend::deletePlaylist(const std::string& name) { activeBackend()->deletePlaylist(name); }
  void MpdBackend::renamePlaylist(const std::string& from, const std::string& to) {
    activeBackend()->renamePlaylist(from, to);
  }
  void MpdBackend::addTracksToPlaylist(const std::string& name, std::vector<std::string> uris) {
    activeBackend()->addTracksToPlaylist(name, std::move(uris));
  }
  void MpdBackend::addFolderToPlaylist(const std::string& name, const std::string& path) {
    activeBackend()->addFolderToPlaylist(name, path);
  }
  void MpdBackend::removePlaylistTracks(const std::string& name, std::vector<int> positions) {
    activeBackend()->removePlaylistTracks(name, std::move(positions));
  }
  void MpdBackend::movePlaylistTrack(const std::string& name, int from, int to) {
    activeBackend()->movePlaylistTrack(name, from, to);
  }
  void MpdBackend::clearPlaylist(const std::string& name) { activeBackend()->clearPlaylist(name); }
  void MpdBackend::saveQueueAsPlaylist(const std::string& name, int mode) {
    activeBackend()->saveQueueAsPlaylist(name, mode);
  }

  void MpdBackend::fetchArtwork(const std::string& key, const std::string& uri, const std::string& realUri,
                                const std::filesystem::path& cachePath) {
    activeBackend()->fetchArtwork(key, uri, realUri, cachePath);
  }
  void MpdBackend::fetchLyrics(const Track& track) { activeBackend()->fetchLyrics(track); }

} // namespace mpdplayer
