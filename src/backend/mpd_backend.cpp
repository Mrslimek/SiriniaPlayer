#include "backend/mpd_backend.hpp"

#include "backend/mpd/mpd_endpoint.hpp"
#include "core/log.h"

#include <utility>

namespace mpdplayer {

  namespace {

    constexpr Logger kLog("mpd-backend");

    // BackendConfig -> MPD host/port (password travels separately).
    // An empty endpoint parses to the localhost:6600 default; an
    // invalid one falls back to it too (callers validate via probe).
    std::pair<std::string, unsigned> endpointFor(const BackendConfig& config) {
      const ConnectionStringParse parsed = parseMpdConnectionString(config.endpoint);
      if (!parsed.error.empty()) {
        kLog.warn("invalid MPD endpoint '{}' ({}); using localhost:6600", config.endpoint, parsed.error);
        return {"localhost", 6600};
      }
      return {parsed.endpoint.host, parsed.endpoint.port};
    }

  } // namespace

  void MpdBackend::setUpdateCallback(UpdateCallback callback) {
    m_worker.setUpdateCallback(std::move(callback));
  }

  BackendCapabilities MpdBackend::capabilities() const {
    return BackendCapabilities{.playlists = true, .outputs = true, .folders = true, .rescan = true, .artwork = true};
  }

  void MpdBackend::configureBackend(BackendConfig config) {
    const auto [host, port] = endpointFor(config);
    m_worker.configureEndpoint(std::move(host), port, std::move(config.password));
  }

  void MpdBackend::requestReconnect(BackendConfig config) {
    const auto [host, port] = endpointFor(config);
    m_worker.requestReconnect(std::move(host), port, std::move(config.password));
  }

  void MpdBackend::probeEndpoint(BackendConfig config) {
    const auto [host, port] = endpointFor(config);
    m_worker.probeEndpoint(std::move(host), port, std::move(config.password));
  }

  void MpdBackend::start() { m_worker.start(); }
  void MpdBackend::stop() { m_worker.stop(); }

  void MpdBackend::requestLoad() { m_worker.requestLoad(); }
  void MpdBackend::requestRefresh() { m_worker.requestRefresh(); }
  void MpdBackend::requestPlaylistSync(bool eventTriggered) { m_worker.requestPlaylistSync(eventTriggered); }
  void MpdBackend::startRescan() { m_worker.startRescan(); }
  void MpdBackend::loadFolder(const std::string& path) { m_worker.loadFolder(path); }
  void MpdBackend::loadPlaylistTracks(const std::string& name) { m_worker.loadPlaylistTracks(name); }
  void MpdBackend::loadOutputs() { m_worker.loadOutputs(); }

  void MpdBackend::togglePause() { m_worker.togglePause(); }
  void MpdBackend::stopPlayback() { m_worker.stopPlayback(); }
  void MpdBackend::setVolume(int volume) { m_worker.setVolume(volume); }
  void MpdBackend::setShuffle(bool shuffle) { m_worker.setShuffle(shuffle); }
  void MpdBackend::setRepeatMode(int mode) { m_worker.setRepeatMode(mode); }
  void MpdBackend::setConsume(bool consume) { m_worker.setConsume(consume); }
  void MpdBackend::setOutputEnabled(int id, bool enabled) { m_worker.setOutputEnabled(id, enabled); }
  void MpdBackend::playNext() { m_worker.playNext(); }
  void MpdBackend::playPrevious() { m_worker.playPrevious(); }
  void MpdBackend::seekCurrent(double seconds) { m_worker.seekCurrent(seconds); }
  void MpdBackend::playQueuePos(int pos) { m_worker.playQueuePos(pos); }
  void MpdBackend::deleteQueuePos(int pos) { m_worker.deleteQueuePos(pos); }
  void MpdBackend::moveQueuePos(int from, int to) { m_worker.moveQueuePos(from, to); }
  void MpdBackend::clearQueue() { m_worker.clearQueue(); }
  void MpdBackend::playContext(std::vector<std::string> uris, int startIndex) {
    m_worker.playContext(std::move(uris), startIndex);
  }
  void MpdBackend::addToQueue(std::vector<std::string> uris) { m_worker.addToQueue(std::move(uris)); }
  void MpdBackend::addPlaylistToQueue(const std::string& name) { m_worker.addPlaylistToQueue(name); }
  void MpdBackend::addFolderToQueue(const std::string& path) { m_worker.addFolderToQueue(path); }
  void MpdBackend::insertQueueAt(int pos, std::vector<std::string> uris) {
    m_worker.insertQueueAt(pos, std::move(uris));
  }
  void MpdBackend::replaceQueueNoPlay(std::vector<std::string> uris) {
    m_worker.replaceQueueNoPlay(std::move(uris));
  }
  void MpdBackend::playPlaylist(const std::string& name) { m_worker.playPlaylist(name); }
  void MpdBackend::playFolder(const std::string& path, const std::string& startUri) {
    m_worker.playFolder(path, startUri);
  }

  void MpdBackend::createPlaylist(const std::string& name) { m_worker.createPlaylist(name); }
  void MpdBackend::deletePlaylist(const std::string& name) { m_worker.deletePlaylist(name); }
  void MpdBackend::renamePlaylist(const std::string& from, const std::string& to) {
    m_worker.renamePlaylist(from, to);
  }
  void MpdBackend::addTracksToPlaylist(const std::string& name, std::vector<std::string> uris) {
    m_worker.addTracksToPlaylist(name, std::move(uris));
  }
  void MpdBackend::addFolderToPlaylist(const std::string& name, const std::string& path) {
    m_worker.addFolderToPlaylist(name, path);
  }
  void MpdBackend::removePlaylistTracks(const std::string& name, std::vector<int> positions) {
    m_worker.removePlaylistTracks(name, std::move(positions));
  }
  void MpdBackend::movePlaylistTrack(const std::string& name, int from, int to) {
    m_worker.movePlaylistTrack(name, from, to);
  }
  void MpdBackend::clearPlaylist(const std::string& name) { m_worker.clearPlaylist(name); }
  void MpdBackend::saveQueueAsPlaylist(const std::string& name, int mode) {
    m_worker.saveQueueAsPlaylist(name, mode);
  }

  void MpdBackend::fetchArtwork(const std::string& key, const std::string& uri, const std::string& realUri,
                                const std::filesystem::path& cachePath) {
    m_worker.fetchArtwork(key, uri, realUri, cachePath);
  }

} // namespace mpdplayer
