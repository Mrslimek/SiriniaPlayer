#include "backend/mpd/mpd_worker.hpp"

#include "core/deferred_call.h"
#include "core/log.h"
#include "backend/mpd/mpd_endpoint.hpp"

#include <mpd/client.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <cstdlib>
#include <fstream>
#include <random>
#include <sys/socket.h>
#include <unordered_set>
#include <utility>

namespace mpdplayer {

  namespace {
    constexpr Logger kLog("mpd-worker");

    // BackendConfig -> MPD host/port (password travels separately).
    // An empty endpoint parses to the localhost:6600 default; an
    // invalid one falls back to it too (callers validate via probe).
    std::pair<std::string, unsigned> endpointForConfig(const BackendConfig& config) {
      const ConnectionStringParse parsed = parseMpdConnectionString(config.endpoint);
      if (!parsed.error.empty()) {
        kLog.warn("invalid MPD endpoint '{}' ({}); using localhost:6600", config.endpoint, parsed.error);
        return {"localhost", 6600};
      }
      return {parsed.endpoint.host, parsed.endpoint.port};
    }
  }

  bool MpdWorker::isPlaylistMutation(JobKind kind) {
    switch (kind) {
    case JobKind::CreatePlaylist:
    case JobKind::DeletePlaylist:
    case JobKind::RenamePlaylist:
    case JobKind::AddTracksToPlaylist:
    case JobKind::AddFolderToPlaylist:
    case JobKind::RemovePlaylistTracks:
    case JobKind::MovePlaylistTrack:
    case JobKind::ClearPlaylist:
    case JobKind::SaveQueueAsPlaylist:
      return true;
    default:
      return false;
    }
  }

  const char* MpdWorker::playlistOperationLabel(JobKind kind) {
    switch (kind) {
    case JobKind::CreatePlaylist:
      return "Create playlist";
    case JobKind::DeletePlaylist:
      return "Delete playlist";
    case JobKind::RenamePlaylist:
      return "Rename playlist";
    case JobKind::AddTracksToPlaylist:
    case JobKind::AddFolderToPlaylist:
      return "Add tracks to playlist";
    case JobKind::RemovePlaylistTracks:
      return "Remove tracks from playlist";
    case JobKind::MovePlaylistTrack:
      return "Move track in playlist";
    case JobKind::ClearPlaylist:
      return "Clear playlist";
    case JobKind::SaveQueueAsPlaylist:
      return "Save queue as playlist";
    default:
      return "Playlist operation";
    }
  }

  MpdWorker::MpdWorker() = default;

  MpdWorker::~MpdWorker() { stop(); }

  void MpdWorker::setUpdateCallback(UpdateCallback callback) { m_onUpdate = std::move(callback); }

  BackendCapabilities MpdWorker::capabilities() const {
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

  void MpdWorker::configureBackend(BackendConfig config) {
    const auto [host, port] = endpointForConfig(config);
    configureEndpoint(host, port, std::move(config.password));
  }

  void MpdWorker::requestReconnect(BackendConfig config) {
    const auto [host, port] = endpointForConfig(config);
    requestReconnect(host, port, std::move(config.password));
  }

  void MpdWorker::probeEndpoint(BackendConfig config) {
    const auto [host, port] = endpointForConfig(config);
    probeEndpoint(host, port, std::move(config.password));
  }

  void MpdWorker::configureEndpoint(std::string host, unsigned port, std::string password) {
    {
      std::scoped_lock lock(m_endpointMutex);
      m_host = std::move(host);
      m_port = port;
      m_password = std::move(password);
    }
    m_endpointGeneration.fetch_add(1);
  }

  void MpdWorker::requestReconnect(std::string host, unsigned port, std::string password) {
    // Job fields: uri = host, name = password, a = port.
    enqueue(Job{.kind = JobKind::Reconnect, .uri = std::move(host), .name = std::move(password), .a = static_cast<int>(port)});
  }

  void MpdWorker::probeEndpoint(std::string host, unsigned port, std::string password) {
    // Job fields: uri = host, name = password, a = port.
    enqueue(Job{.kind = JobKind::ProbeEndpoint, .uri = std::move(host), .name = std::move(password),
                .a = static_cast<int>(port)});
  }

  void MpdWorker::start() {
    if (m_running.load()) {
      return;
    }
    m_running.store(true);
    m_thread = std::thread([this] { threadLoop(); });
    m_idleThread = std::thread([this] { idleLoop(); });
  }

  void MpdWorker::stop() {
    {
      std::scoped_lock lock(m_queueMutex);
      m_running.store(false);
      // Drop queued work: the thread must not drain e.g. a backlog of
      // artwork fetches before noticing the stop (join would hang).
      m_jobs.clear();
    }
    m_queueCv.notify_all();
    m_endpointGeneration.fetch_add(1);
    interruptIdle();
    // Wake a command blocked in a socket read (e.g. mpd_recv_binary
    // mid-readpicture) so the join below returns promptly.
    m_client.interrupt();
    m_idleCv.notify_all();
    if (m_thread.joinable()) {
      m_thread.join();
    }
    if (m_idleThread.joinable()) {
      m_idleThread.join();
    }
    m_client.disconnect();
    m_connected = false;
  }

  void MpdWorker::enqueue(Job job) {
    {
      std::scoped_lock lock(m_queueMutex);
      if (!m_running.load()) {
        return;
      }
      m_jobs.push_back(std::move(job));
    }
    m_queueCv.notify_one();
  }

  void MpdWorker::requestLoad() { enqueue(Job{.kind = JobKind::Load}); }

  void MpdWorker::requestRefresh() {
    if (m_refreshQueued.exchange(true)) {
      return;
    }
    enqueue(Job{.kind = JobKind::Refresh});
  }

  void MpdWorker::requestPlaylistSync(bool eventTriggered) {
    if (eventTriggered) {
      // Idle events are never coalesced away: a same-second reorder
      // can leave the metadata signature unchanged, and the UI needs
      // the event flag to reload the open detail anyway.
      enqueue(Job{.kind = JobKind::SyncPlaylists, .a = 1});
      return;
    }
    if (m_playlistSyncQueued.exchange(true)) {
      return;
    }
    enqueue(Job{.kind = JobKind::SyncPlaylists, .a = 0});
  }

  void MpdWorker::togglePause() { enqueue(Job{.kind = JobKind::Toggle}); }
  void MpdWorker::stopPlayback() { enqueue(Job{.kind = JobKind::Stop}); }

  void MpdWorker::pauseForHandover() {
    if (!m_running.load()) {
      return;
    }
    {
      std::scoped_lock lock(m_handoverMutex);
      m_handoverAck = false;
    }
    {
      // Priority: ahead of queued artwork/refresh work, so the pause
      // lands promptly even with a fetch backlog behind the current job.
      std::scoped_lock lock(m_queueMutex);
      if (!m_running.load()) {
        return;
      }
      m_jobs.push_front(Job{.kind = JobKind::PauseForHandover});
    }
    m_queueCv.notify_one();
    std::unique_lock lock(m_handoverMutex);
    (void)m_handoverCv.wait_for(lock, std::chrono::milliseconds(1500),
                                [this] { return m_handoverAck; });
  }
  void MpdWorker::setVolume(int volume) { enqueue(Job{.kind = JobKind::SetVolume, .a = volume}); }
  void MpdWorker::setShuffle(bool shuffle) { enqueue(Job{.kind = JobKind::SetRandom, .a = shuffle ? 1 : 0}); }
  void MpdWorker::setRepeatMode(int mode) { enqueue(Job{.kind = JobKind::SetRepeatMode, .a = mode}); }
  void MpdWorker::setConsume(bool consume) { enqueue(Job{.kind = JobKind::SetConsume, .a = consume ? 1 : 0}); }
  void MpdWorker::startRescan() { enqueue(Job{.kind = JobKind::StartRescan}); }
  void MpdWorker::loadOutputs() { enqueue(Job{.kind = JobKind::LoadOutputs}); }
  void MpdWorker::setOutputEnabled(int id, bool enabled) {
    enqueue(Job{.kind = JobKind::SetOutputEnabled, .a = id, .b = enabled ? 1 : 0});
  }
  void MpdWorker::playNext() { enqueue(Job{.kind = JobKind::Next}); }
  void MpdWorker::playPrevious() { enqueue(Job{.kind = JobKind::Previous}); }
  void MpdWorker::seekCurrent(double seconds) { enqueue(Job{.kind = JobKind::Seek, .seekSeconds = seconds}); }
  void MpdWorker::playQueuePos(int pos) { enqueue(Job{.kind = JobKind::PlayPos, .a = pos}); }
  void MpdWorker::deleteQueuePos(int pos) { enqueue(Job{.kind = JobKind::DeletePos, .a = pos}); }
  void MpdWorker::moveQueuePos(int from, int to) { enqueue(Job{.kind = JobKind::MovePos, .a = from, .b = to}); }
  void MpdWorker::clearQueue() { enqueue(Job{.kind = JobKind::Clear}); }
  void MpdWorker::playContext(std::vector<std::string> uris, int startIndex) {
    enqueue(Job{.kind = JobKind::PlayContext, .uris = std::move(uris), .a = startIndex});
  }
  void MpdWorker::addToQueue(std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::AddToQueue, .uris = std::move(uris)});
  }
  void MpdWorker::addPlaylistToQueue(const std::string& name) {
    enqueue(Job{.kind = JobKind::AddPlaylist, .name = name});
  }
  void MpdWorker::addFolderToQueue(const std::string& path) {
    enqueue(Job{.kind = JobKind::AddFolder, .uri = path});
  }
  void MpdWorker::insertQueueAt(int pos, std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::InsertAt, .uris = std::move(uris), .a = pos});
  }
  void MpdWorker::replaceQueueNoPlay(std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::ReplaceNoPlay, .uris = std::move(uris)});
  }
  void MpdWorker::playPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::PlayPlaylist, .name = name}); }
  void MpdWorker::createPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::CreatePlaylist, .name = name}); }
  void MpdWorker::deletePlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::DeletePlaylist, .name = name}); }
  void MpdWorker::renamePlaylist(const std::string& from, const std::string& to) {
    // Job fields: uri = old name, name = new name.
    enqueue(Job{.kind = JobKind::RenamePlaylist, .uri = from, .name = to});
  }
  void MpdWorker::addTracksToPlaylist(const std::string& name, std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::AddTracksToPlaylist, .name = name, .uris = std::move(uris)});
  }
  void MpdWorker::addFolderToPlaylist(const std::string& name, const std::string& path) {
    enqueue(Job{.kind = JobKind::AddFolderToPlaylist, .uri = path, .name = name});
  }
  void MpdWorker::removePlaylistTracks(const std::string& name, std::vector<int> positions) {
    enqueue(Job{.kind = JobKind::RemovePlaylistTracks, .name = name, .positions = std::move(positions)});
  }
  void MpdWorker::movePlaylistTrack(const std::string& name, int from, int to) {
    enqueue(Job{.kind = JobKind::MovePlaylistTrack, .name = name, .a = from, .b = to});
  }
  void MpdWorker::clearPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::ClearPlaylist, .name = name}); }
  void MpdWorker::saveQueueAsPlaylist(const std::string& name, int mode) {
    enqueue(Job{.kind = JobKind::SaveQueueAsPlaylist, .name = name, .a = mode});
  }
  void MpdWorker::loadPlaylistTracks(const std::string& name) {
    enqueue(Job{.kind = JobKind::LoadPlaylistTracks, .name = name});
  }
  void MpdWorker::loadFolder(const std::string& path) { enqueue(Job{.kind = JobKind::LoadFolder, .uri = path}); }
  void MpdWorker::playFolder(const std::string& path, const std::string& startUri) {
    enqueue(Job{.kind = JobKind::PlayFolder, .uri = path, .name = startUri});
  }
  void MpdWorker::fetchArtwork(const std::string& key, const std::string& uri, const std::string& realUri,
                               const std::filesystem::path& cachePath) {
    enqueue(Job{.kind = JobKind::FetchArtwork, .uri = uri, .realUri = realUri, .key = key, .path = cachePath});
  }

  void MpdWorker::fetchLyrics(const Track& track) { enqueue(Job{.kind = JobKind::FetchLyrics, .uri = track.uri}); }

  void MpdWorker::threadLoop() {
    for (;;) {
      Job job;
      {
        std::unique_lock lock(m_queueMutex);
        m_queueCv.wait(lock, [this] { return !m_running.load() || !m_jobs.empty(); });
        if (!m_running.load() && m_jobs.empty()) {
          return;
        }
        if (m_jobs.empty()) {
          continue;
        }
        job = std::move(m_jobs.front());
        m_jobs.pop_front();
      }
      if (job.kind == JobKind::Refresh) {
        m_refreshQueued.store(false);
      }
      if (job.kind == JobKind::SyncPlaylists) {
        m_playlistSyncQueued.store(false);
      }
      execute(job);
    }
  }

  void MpdWorker::interruptIdle() {
    const int fd = m_idleFd.load();
    if (fd >= 0) {
      (void)::shutdown(fd, SHUT_RDWR);
    }
  }

  void MpdWorker::idleLoop() {
    // Dedicated connection subscribed to stored-playlist changes.
    // The command connection stays on the job thread; this thread
    // only enqueues SyncPlaylists jobs (event-triggered) and never
    // touches m_client. Endpoint changes bump the generation and
    // shut down the idle socket to wake a blocked recv.
    MpdClient client;
    const auto waitInterruptible = [this](std::chrono::milliseconds duration, std::uint64_t generation) {
      std::unique_lock lock(m_endpointMutex);
      m_idleCv.wait_for(lock, duration, [this, generation] {
        return !m_running.load() || m_endpointGeneration.load() != generation;
      });
    };
    while (m_running.load()) {
      std::string host;
      unsigned port = 6600;
      std::string password;
      std::uint64_t generation = 0;
      {
        std::scoped_lock lock(m_endpointMutex);
        host = m_host;
        port = m_port;
        password = m_password;
        generation = m_endpointGeneration.load();
      }
      std::string error;
      if (!client.connect(host, port, password, 2500, error)) {
        m_idleFd.store(-1);
        client.disconnect();
        waitInterruptible(std::chrono::seconds(5), generation);
        continue;
      }
      m_idleFd.store(client.socketFd());
      while (m_running.load() && m_endpointGeneration.load() == generation) {
        std::string idleError;
        if (!client.sendIdleSubscriptions(idleError)) {
          break;
        }
        const unsigned mask = client.recvIdle();
        if (!m_running.load() || m_endpointGeneration.load() != generation) {
          break;
        }
        if ((mask & MPD_IDLE_STORED_PLAYLIST) != 0) {
          enqueue(Job{.kind = JobKind::SyncPlaylists, .a = 1});
        }
        if ((mask & MPD_IDLE_OUTPUT) != 0) {
          // Another client changed the outputs list: refetch so the
          // cached list (settings toggles, devices popup) stays true.
          enqueue(Job{.kind = JobKind::LoadOutputs});
        }
        if (mask == 0) {
          break;
        }
      }
      m_idleFd.store(-1);
      client.disconnect();
      if (m_running.load() && m_endpointGeneration.load() == generation) {
        waitInterruptible(std::chrono::seconds(1), generation);
      }
    }
    m_idleFd.store(-1);
  }

  void MpdWorker::postPlaylistMetadata(std::vector<PlaylistInfo> infos, bool eventTriggered) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::PlaylistMetadata;
    update.playlistInfos = std::move(infos);
    update.playlistEvent = eventTriggered;
    post(std::move(update));
  }

  void MpdWorker::postPlaylistOperation(const Job& job, bool ok, const std::string& error) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::PlaylistOperation;
    update.operationOk = ok;
    update.operationLabel = playlistOperationLabel(job.kind);
    update.operationPlaylist = job.kind == JobKind::RenamePlaylist ? job.uri : job.name;
    update.operationError = ok ? std::string{} : (error.empty() ? std::string{"MPD command failed"} : error);
    post(std::move(update));
  }

  void MpdWorker::post(WorkerUpdate update) {
    auto callback = m_onUpdate;
    if (!callback) {
      return;
    }
    DeferredCall::callLater([callback = std::move(callback), update = std::move(update)]() mutable {
      callback(std::move(update));
    });
  }

  bool MpdWorker::ensureRealConnection(std::string& error) {
    if (m_connected && m_client.connected() && !m_client.hasError()) {
      return true;
    }
    m_client.disconnect();
    m_connected = false;
    std::string host;
    unsigned port = 6600;
    std::string password;
    {
      std::scoped_lock lock(m_endpointMutex);
      host = m_host;
      port = m_port;
      password = m_password;
    }
    if (m_client.connect(host, port, password, 2500, error)) {
      m_connected = true;
      m_lastError.clear();
      if (!m_loggedConnect) {
        kLog.info("connected to MPD at {}", displayMpdEndpoint(host, port));
        m_loggedConnect = true;
      }
      return true;
    }
    m_lastError = error;
    return false;
  }

  bool MpdWorker::readLocalArtwork(const std::string& uri, const std::string& realUri,
                                   std::vector<std::uint8_t>& out) {
    std::filesystem::path file(realUri);
    if (file.empty()) {
      // listallinfo (library) songs carry no RealUri, unlike queue songs.
      // Reconstruct the path under the conventional music directory.
      if (uri.empty() || uri.contains("://")) {
        return false;
      }
      std::filesystem::path musicDir;
      if (const char* env = std::getenv("MPD_MUSIC_DIR"); env != nullptr && env[0] != '\0') {
        musicDir = env;
      } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        musicDir = std::filesystem::path(home) / "Music";
      } else {
        return false;
      }
      file = musicDir / uri;
    }
    const std::filesystem::path dirs[] = {file.parent_path(), file.parent_path().parent_path()};
    const char* names[] = {"cover.jpg", "cover.jpeg", "cover.png", "cover.webp", "folder.jpg", "folder.png",
                           "album.jpg", "album.png", "art.jpg", "front.jpg"};
    for (const auto& dir : dirs) {
      if (dir.empty()) {
        continue;
      }
      for (const char* name : names) {
        const auto candidate = dir / name;
        std::error_code ec;
        const auto size = std::filesystem::file_size(candidate, ec);
        if (ec || size == 0 || size > 8U * 1024U * 1024U) {
          continue;
        }
        std::ifstream in(candidate, std::ios::binary);
        if (!in) {
          continue;
        }
        out.resize(static_cast<std::size_t>(size));
        if (in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()))) {
          return true;
        }
      }
    }
    return false;
  }

  void MpdWorker::markDisconnected(const std::string& error) {
    m_connected = false;
    m_lastError = error;
    m_client.disconnect();
  }

  void MpdWorker::postPlayback() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Playback;
    std::string error;
    PlaybackSnapshot snapshot;
    if (m_connected && m_client.fetchPlayback(snapshot, error)) {
      update.playback = std::move(snapshot);
    } else {
      markDisconnected(error.empty() ? m_lastError : error);
      update.playback.connected = false;
      update.playback.error = m_lastError;
    }
    post(std::move(update));
  }

  void MpdWorker::postLibrary() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Library;
    std::string error;
    LibrarySnapshot snapshot;
    if (m_connected && m_client.fetchLibrary(snapshot, error)) {
      update.library = std::move(snapshot);
    } else {
      markDisconnected(error.empty() ? m_lastError : error);
      update.library.connected = false;
      update.library.error = m_lastError;
    }
    post(std::move(update));
  }

  void MpdWorker::execute(const Job& job) {
    std::string error;

    if (job.kind == JobKind::PauseForHandover) {
      // Pause only: server-side playback would otherwise keep sounding
      // after this instance disconnects (handover to another source).
      // Never connected / already errored: nothing audible to pause
      // from this session — acknowledge immediately.
      if (m_connected && m_client.connected() && !m_client.hasError()) {
        std::string pauseError;
        (void)m_client.setPaused(true, pauseError);
      }
      {
        std::scoped_lock lock(m_handoverMutex);
        m_handoverAck = true;
      }
      m_handoverCv.notify_all();
      return;
    }

    if (job.kind == JobKind::Load) {
      if (ensureRealConnection(error)) {
        postLibrary();
        postPlayback();
      } else {
        kLog.warn("MPD unavailable ({})", error);
        m_connected = false;
        m_lastError = error;
        postLibrary();
        postPlayback();
      }
      return;
    }

    if (job.kind == JobKind::Reconnect) {
      // Switch endpoints in place (setup dialog / connection change):
      // drop the old session, then connect to the new endpoint. On
      // failure post a ConnectionResult first so the dialog can report
      // the error, then disconnected snapshots (MpdBackend composes
      // the mock fallback above this worker).
      {
        std::scoped_lock lock(m_endpointMutex);
        m_host = job.uri;
        m_port = job.a > 0 ? static_cast<unsigned>(job.a) : 0;
        m_password = job.name;
      }
      m_endpointGeneration.fetch_add(1);
      interruptIdle();
      m_idleCv.notify_all();
      m_client.disconnect();
      m_connected = false;
      m_loggedConnect = false;
      WorkerUpdate result;
      result.kind = WorkerUpdate::Kind::ConnectionResult;
      result.connectionHost = m_host;
      result.connectionPort = m_port;
      if (ensureRealConnection(error)) {
        result.connectionOk = true;
        post(result);
        postLibrary();
        postPlayback();
      } else {
        kLog.warn("reconnect to {} failed ({})", displayMpdEndpoint(m_host, m_port), error);
        m_connected = false;
        m_lastError = error;
        result.connectionOk = false;
        result.connectionError = error;
        post(result);
        postLibrary();
        postPlayback();
      }
      return;
    }

    if (job.kind == JobKind::FetchLyrics) {
      // libmpdclient exposes no lyrics channel; MPD reports
      // capabilities.lyrics = false, so this always misses.
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::Lyrics;
      update.lyricsUri = job.uri;
      update.lyricsOk = false;
      post(std::move(update));
      return;
    }

    if (job.kind == JobKind::ProbeEndpoint) {
      // Settings health check: throwaway connection (hello + password
      // + status round-trip) against the candidate endpoint. The live
      // session/endpoint are deliberately untouched, so a
      // typo'd address cannot break the current connection.
      WorkerUpdate result;
      result.kind = WorkerUpdate::Kind::ConnectionProbeResult;
      result.connectionHost = job.uri;
      result.connectionPort = job.a > 0 ? static_cast<unsigned>(job.a) : 0;
      MpdClient probeClient;
      std::string probeError;
      PlaybackSnapshot snapshot;
      if (probeClient.connect(job.uri, result.connectionPort, job.name, 2500, probeError) &&
          probeClient.fetchPlayback(snapshot, probeError)) {
        result.connectionOk = true;
        result.connectionVersion = snapshot.serverVersion;
      } else {
        result.connectionError = probeError.empty() ? "connection failed" : probeError;
      }
      probeClient.disconnect();
      post(std::move(result));
      return;
    }

    if (job.kind == JobKind::FetchArtwork) {
      if (!m_connected) {
        return;
      }
      std::error_code ec;
      if (std::filesystem::is_regular_file(job.path, ec) && std::filesystem::file_size(job.path, ec) > 0 && !ec) {
        WorkerUpdate update;
        update.kind = WorkerUpdate::Kind::Artwork;
        update.artKey = job.key;
        update.artPath = job.path.string();
        update.artOk = true;
        post(std::move(update));
        return;
      }
      std::vector<std::uint8_t> bytes;
      // Embedded metadata art first (`readpicture`): most files carry their
      // cover inside the file, which `albumart` does not return. A failed
      // picture command leaves a sticky server error on the connection, so
      // reconnect before falling through to the external-file lookup.
      bool ok = m_client.fetchEmbeddedArtwork(job.uri, bytes, error) && !bytes.empty();
      if (!ok && m_running.load()) {
        std::string reconnectError;
        (void)ensureRealConnection(reconnectError);
        ok = m_client.fetchArtwork(job.uri, bytes, error) && !bytes.empty();
      }
      if (!ok) {
        // Covers kept in a parent album folder (CD1/, CD2/, ...) are found
        // through RealUri / the music directory.
        ok = readLocalArtwork(job.uri, job.realUri, bytes);
      }
      if (m_client.hasError() && m_running.load()) {
        // A failed albumart leaves a sticky server error on the connection;
        // reconnect now so later jobs start clean.
        std::string reconnectError;
        (void)ensureRealConnection(reconnectError);
      }
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::Artwork;
      update.artKey = job.key;
      update.artOk = false;
      if (ok && !bytes.empty()) {
        std::filesystem::create_directories(job.path.parent_path(), ec);
        const auto tmpPath = job.path.string() + ".tmp";
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (out) {
          out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
          out.close();
          if (out) {
            std::filesystem::rename(tmpPath, job.path, ec);
            if (!ec) {
              update.artOk = true;
              update.artPath = job.path.string();
            }
          }
        }
      } else {
        kLog.debug("no artwork for {}: {}", job.uri, error);
      }
      post(std::move(update));
      return;
    }

    if (job.kind == JobKind::SyncPlaylists) {
      // Targeted stored-playlist metadata refresh for cross-client
      // sync (idle-triggered or periodic reconciliation). Skips
      // silently while disconnected (the Refresh/reconnect paths
      // own recovery).
      if (!m_connected) {
        return;
      }
      if (m_client.hasError()) {
        std::string reconnectError;
        if (!ensureRealConnection(reconnectError)) {
          return;
        }
      }
      std::vector<PlaylistInfo> infos;
      std::string syncError;
      if (m_client.fetchPlaylistsMetadata(infos, syncError)) {
        postPlaylistMetadata(std::move(infos), job.a != 0);
      } else {
        kLog.debug("playlist sync failed: {}", syncError);
      }
      return;
    }

    // Everything below needs a live session.
    if (!ensureRealConnection(error)) {
      markDisconnected(error);
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::Playback;
      update.playback.connected = false;
      update.playback.error = error;
      post(std::move(update));
      if (job.kind == JobKind::LoadOutputs || job.kind == JobKind::SetOutputEnabled) {
        WorkerUpdate outputsUpdate;
        outputsUpdate.kind = WorkerUpdate::Kind::OutputsUpdate;
        outputsUpdate.outputsOk = false;
        post(std::move(outputsUpdate));
      }
      if (isPlaylistMutation(job.kind)) {
        postPlaylistOperation(job, false, error);
      }
      return;
    }

    // Real MPD: run the command, then report fresh playback state.
    bool ok = true;
    switch (job.kind) {
    case JobKind::Toggle:
      ok = m_client.togglePause(error);
      break;
    case JobKind::Stop:
      ok = m_client.stop(error);
      break;
    case JobKind::SetVolume:
      ok = m_client.setVolume(job.a, error);
      break;
    case JobKind::SetRandom:
      ok = m_client.setRandom(job.a != 0, error);
      break;
    case JobKind::SetRepeatMode:
      ok = m_client.setRepeatMode(job.a, error);
      break;
    case JobKind::SetConsume:
      ok = m_client.setConsumeState(job.a, error);
      break;
    case JobKind::StartRescan:
      ok = m_client.startRescan(error);
      break;
    case JobKind::LoadOutputs: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::OutputsUpdate;
      update.outputsOk = m_client.fetchOutputs(update.outputs, error);
      if (!update.outputsOk) {
        kLog.warn("failed to fetch audio outputs: {}", error);
      }
      post(std::move(update));
      return;
    }
    case JobKind::SetOutputEnabled: {
      if (!m_client.setOutputEnabled(static_cast<unsigned>(job.a), job.b != 0, error)) {
        kLog.warn("failed to change audio output {}: {}", job.a, error);
      }
      // Always re-fetch authoritative states (also resets a toggle
      // whose change was rejected, e.g. by server permissions).
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::OutputsUpdate;
      update.outputsOk = m_client.fetchOutputs(update.outputs, error);
      post(std::move(update));
      return;
    }
    case JobKind::Next:
      ok = m_client.playNext(error);
      break;
    case JobKind::Previous:
      ok = m_client.playPrevious(error);
      break;
    case JobKind::Seek:
      ok = m_client.seekCurrent(job.seekSeconds, error);
      break;
    case JobKind::PlayPos:
      ok = job.a >= 0 && m_client.playPos(static_cast<unsigned>(job.a), error);
      break;
    case JobKind::DeletePos:
      ok = job.a >= 0 && m_client.deletePos(static_cast<unsigned>(job.a), error);
      break;
    case JobKind::MovePos:
      ok = job.a >= 0 && job.b >= 0 && m_client.movePos(static_cast<unsigned>(job.a), static_cast<unsigned>(job.b), error);
      break;
    case JobKind::Clear:
      ok = m_client.clearQueue(error);
      break;
    case JobKind::PlayContext:
      ok = replaceQueueAndPlay(job.uris, job.a, error);
      break;
    case JobKind::AddToQueue:
      appendUrisToQueue(job.uris);
      break;
    case JobKind::AddPlaylist: {
      std::vector<Track> tracks;
      ok = m_client.fetchPlaylistTracks(job.name, tracks, error);
      if (ok) {
        std::vector<std::string> uris;
        uris.reserve(tracks.size());
        for (const auto& track : tracks) {
          uris.push_back(track.uri);
        }
        appendUrisToQueue(uris);
      }
      break;
    }
    case JobKind::AddFolder: {
      std::vector<std::string> uris;
      ok = resolveFolderTracks(job.uri, uris, error);
      if (ok) {
        appendUrisToQueue(uris);
      }
      break;
    }
    case JobKind::InsertAt: {
      // No add-at-position in libmpdclient: append each URI, then
      // move it to the insertion slot (queue length fetched fresh
      // so appends land at known positions).
      PlaybackSnapshot snapshot;
      std::string fetchError;
      if (!m_client.fetchPlayback(snapshot, fetchError)) {
        ok = false;
        error = fetchError;
        break;
      }
      const int queueLength = static_cast<int>(snapshot.queue.size());
      const int target = std::clamp(job.a, 0, queueLength);
      int added = 0;
      for (const auto& uri : job.uris) {
        if (appendUrisToQueue({uri}) == 1) {
          const int src = queueLength + added;
          std::string moveError;
          if (!m_client.movePos(static_cast<unsigned>(src), static_cast<unsigned>(target + added), moveError)) {
            kLog.warn("failed to insert '{}' at {}: {}", uri, target + added, moveError);
          }
          ++added;
        }
      }
      break;
    }
    case JobKind::ReplaceNoPlay:
      ok = m_client.clearQueue(error);
      if (ok) {
        appendUrisToQueue(job.uris);
      }
      break;
    case JobKind::PlayPlaylist:
      ok = m_client.clearQueue(error) && m_client.loadPlaylist(job.name, error) && m_client.playPos(0, error);
      break;
    case JobKind::CreatePlaylist: {
      if (m_client.playlistExists(job.name)) {
        ok = false;
        error = std::format("Playlist '{}' already exists", job.name);
        break;
      }
      // No "create empty playlist" command: with an empty queue,
      // `save NAME create` writes an empty playlist; otherwise add
      // the first queued track and delete it again (playlistadd
      // creates the playlist; the queue itself is untouched).
      PlaybackSnapshot snapshot;
      std::string fetchError;
      if (!m_client.fetchPlayback(snapshot, fetchError)) {
        ok = false;
        error = fetchError;
        break;
      }
      if (snapshot.queue.empty()) {
        ok = m_client.saveQueueAsPlaylist(job.name, 0, error);
      } else {
        ok = m_client.addToPlaylist(job.name, snapshot.queue.front().uri, error) &&
            m_client.deleteFromPlaylist(job.name, 0, error);
      }
      break;
    }
    case JobKind::DeletePlaylist:
      ok = m_client.deletePlaylist(job.name, error);
      break;
    case JobKind::RenamePlaylist:
      ok = m_client.renamePlaylist(job.uri, job.name, error);
      break;
    case JobKind::AddTracksToPlaylist: {
      int added = 0;
      std::string lastError;
      for (const std::string& uri : job.uris) {
        if (m_client.addToPlaylist(job.name, uri, lastError)) {
          ++added;
        }
      }
      ok = added > 0 || job.uris.empty();
      if (!ok) {
        error = lastError;
      }
      break;
    }
    case JobKind::AddFolderToPlaylist: {
      std::vector<std::string> uris;
      ok = resolveFolderTracks(job.uri, uris, error);
      if (ok) {
        int added = 0;
        std::string lastError;
        for (const std::string& uri : uris) {
          if (m_client.addToPlaylist(job.name, uri, lastError)) {
            ++added;
          }
        }
        ok = added > 0 || uris.empty();
        if (!ok) {
          error = lastError;
        }
      }
      break;
    }
    case JobKind::RemovePlaylistTracks: {
      std::vector<int> positions = job.positions;
      std::ranges::sort(positions, std::greater{});
      int removed = 0;
      std::string lastError;
      for (const int pos : positions) {
        if (pos >= 0 && m_client.deleteFromPlaylist(job.name, static_cast<unsigned>(pos), lastError)) {
          ++removed;
        }
      }
      ok = removed > 0 || job.positions.empty();
      if (!ok) {
        error = lastError;
      }
      break;
    }
    case JobKind::MovePlaylistTrack:
      ok = job.a >= 0 && job.b >= 0 &&
          m_client.moveInPlaylist(job.name, static_cast<unsigned>(job.a), static_cast<unsigned>(job.b), error);
      break;
    case JobKind::ClearPlaylist:
      ok = m_client.clearPlaylist(job.name, error);
      break;
    case JobKind::SaveQueueAsPlaylist:
      ok = m_client.saveQueueAsPlaylist(job.name, job.a, error);
      break;
    case JobKind::LoadPlaylistTracks: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::PlaylistTracks;
      update.playlistName = job.name;
      update.playlistTracks.clear();
      (void)m_client.fetchPlaylistTracks(job.name, update.playlistTracks, error);
      post(std::move(update));
      return;
    }
    case JobKind::LoadFolder: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::FolderListingUpdate;
      update.folder.path = job.uri;
      update.folderOk = m_client.fetchFolderListing(job.uri, update.folder, error);
      if (!update.folderOk) {
        update.folderError = error;
        kLog.warn("failed to load folder '{}': {}", job.uri.empty() ? std::string{"<root>"} : job.uri, error);
      }
      post(std::move(update));
      return;
    }
    case JobKind::PlayFolder: {
      std::vector<std::string> uris;
      ok = resolveFolderTracks(job.uri, uris, error);
      if (ok) {
        int start = 0;
        if (!job.name.empty()) {
          for (std::size_t i = 0; i < uris.size(); ++i) {
            if (uris[i] == job.name) {
              start = static_cast<int>(i);
              break;
            }
          }
        }
        ok = replaceQueueAndPlay(uris, start, error);
      }
      break;
    }
    case JobKind::Refresh:
    case JobKind::Load:
    case JobKind::FetchLyrics: // handled above
    case JobKind::FetchArtwork:
    case JobKind::SyncPlaylists: // handled above
    case JobKind::Reconnect:     // handled above
    case JobKind::ProbeEndpoint: // handled above
      break;
    }
    if (!ok) {
      kLog.warn("MPD command failed: {}", error);
    }
    if (isPlaylistMutation(job.kind)) {
      postPlaylistOperation(job, ok, error);
    }
    // Playlist mutations change server-side state other views show:
    // refresh the library (names +, via the app, the open detail).
    switch (job.kind) {
    case JobKind::CreatePlaylist:
    case JobKind::DeletePlaylist:
    case JobKind::RenamePlaylist:
    case JobKind::AddTracksToPlaylist:
    case JobKind::AddFolderToPlaylist:
    case JobKind::RemovePlaylistTracks:
    case JobKind::MovePlaylistTrack:
    case JobKind::ClearPlaylist:
    case JobKind::SaveQueueAsPlaylist:
      postLibrary();
      break;
    default:
      break;
    }
    postPlayback();
  }

  // Recursive folder resolution for Play: entries (subfolders and
  // tracks alike) are processed in alphabetical name order, recursing
  // into a directory when it is reached. Duplicates are dropped.
  bool MpdWorker::resolveFolderTracks(const std::string& path, std::vector<std::string>& outUris,
                                      std::string& error) {
    outUris.clear();
    std::unordered_set<std::string> seen;
    const std::function<bool(const std::string&)> walk = [&](const std::string& dir) -> bool {
      FolderListing listing;
      if (!m_client.fetchFolderListing(dir, listing, error)) {
        return false;
      }
      struct Entry {
        std::string name;
        bool isDirectory;
        std::string value;
      };
      std::vector<Entry> entries;
      for (const auto& sub : listing.subfolders) {
        const auto slash = sub.find_last_of('/');
        entries.push_back({slash == std::string::npos ? sub : sub.substr(slash + 1), true, sub});
      }
      for (const auto& track : listing.tracks) {
        const auto slash = track.uri.find_last_of('/');
        entries.push_back({slash == std::string::npos ? track.uri : track.uri.substr(slash + 1), false, track.uri});
      }
      std::ranges::sort(entries, [](const Entry& a, const Entry& b) { return a.name < b.name; });
      for (const auto& entry : entries) {
        if (entry.isDirectory) {
          if (!walk(entry.value)) {
            return false;
          }
        } else if (seen.insert(entry.value).second) {
          outUris.push_back(entry.value);
        }
      }
      return true;
    };
    return walk(path);
  }

  int MpdWorker::appendUrisToQueue(const std::vector<std::string>& uris) {
    int added = 0;
    bool loggedFailure = false;
    for (const auto& uri : uris) {
      std::string addError;
      if (m_client.addUri(uri, addError)) {
        ++added;
      } else if (!loggedFailure) {
        // Same resilience as PlayContext: one bad/missing file must
        // not abort the whole addition.
        loggedFailure = true;
        kLog.warn("skipping unplayable track '{}': {}", uri, addError);
      }
    }
    return added;
  }

  bool MpdWorker::replaceQueueAndPlay(const std::vector<std::string>& uris, int startIndex, std::string& error) {
    if (uris.empty()) {
      return true;
    }
    if (!m_client.clearQueue(error)) {
      return false;
    }
    int added = 0;
    int failuresBeforeStart = 0;
    bool loggedFailure = false;
    for (std::size_t i = 0; i < uris.size(); ++i) {
      std::string addError;
      if (m_client.addUri(uris[i], addError)) {
        ++added;
      } else {
        // One bad/missing file must not abort the whole context:
        // skip it (adjusting the start position) and keep going.
        if (static_cast<int>(i) < startIndex) {
          ++failuresBeforeStart;
        }
        if (!loggedFailure) {
          loggedFailure = true;
          kLog.warn("skipping unplayable track '{}': {}", uris[i], addError);
        }
      }
    }
    if (added == 0) {
      kLog.warn("no tracks could be added to the queue");
      return true;
    }
    const int start = std::clamp(startIndex - failuresBeforeStart, 0, added - 1);
    return m_client.playPos(static_cast<unsigned>(start), error);
  }

} // namespace mpdplayer
