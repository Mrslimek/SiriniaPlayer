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
    }
    m_queueCv.notify_all();
    m_endpointGeneration.fetch_add(1);
    interruptIdle();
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
      m_mock = false;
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
    if (m_mock) {
      PlaybackSnapshot snapshot;
      if (mockPlayback(snapshot)) {
        update.playback = std::move(snapshot);
        post(std::move(update));
        return;
      }
    }
    PlaybackSnapshot snapshot;
    if (m_connected && m_client.fetchPlayback(snapshot, error)) {
      update.playback = std::move(snapshot);
    } else {
      markDisconnected(error.empty() ? m_lastError : error);
      update.playback.connected = false;
      update.playback.mock = m_mock;
      update.playback.error = m_lastError;
    }
    post(std::move(update));
  }

  void MpdWorker::postLibrary() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Library;
    std::string error;
    if (m_mock) {
      LibrarySnapshot snapshot;
      if (mockLibrary(snapshot)) {
        update.library = std::move(snapshot);
        post(std::move(update));
        return;
      }
    }
    LibrarySnapshot snapshot;
    if (m_connected && m_client.fetchLibrary(snapshot, error)) {
      update.library = std::move(snapshot);
    } else {
      markDisconnected(error.empty() ? m_lastError : error);
      update.library.connected = false;
      update.library.mock = m_mock;
      update.library.error = m_lastError;
    }
    post(std::move(update));
  }

  void MpdWorker::execute(const Job& job) {
    std::string error;

    if (job.kind == JobKind::Load) {
      if (ensureRealConnection(error)) {
        postLibrary();
        postPlayback();
      } else {
        kLog.warn("MPD unavailable ({}), falling back to mock library", error);
        if (!m_mockReady) {
          initMock();
        }
        m_mock = true;
        m_connected = false;
        m_lastError = error;
        postLibrary();
        mockPostPlayback();
      }
      return;
    }

    if (job.kind == JobKind::Reconnect) {
      // Switch endpoints in place (setup dialog / connection change):
      // drop the old session, then connect to the new endpoint. On
      // failure fall back to the mock library like Load does, but post
      // a ConnectionResult first so the dialog can report the error
      // instead of silently landing in mock mode.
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
        kLog.warn("reconnect to {} failed ({}), falling back to mock library", displayMpdEndpoint(m_host, m_port),
                  error);
        if (!m_mockReady) {
          initMock();
        }
        m_mock = true;
        m_connected = false;
        m_lastError = error;
        result.connectionOk = false;
        result.connectionError = error;
        post(result);
        postLibrary();
        mockPostPlayback();
      }
      return;
    }

    if (job.kind == JobKind::ProbeEndpoint) {
      // Settings health check: throwaway connection (hello + password
      // + status round-trip) against the candidate endpoint. The live
      // session/endpoint/mock state are deliberately untouched, so a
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
      if (m_mock || !m_connected) {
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
      if (!ok) {
        std::string reconnectError;
        (void)ensureRealConnection(reconnectError);
        ok = m_client.fetchArtwork(job.uri, bytes, error) && !bytes.empty();
      }
      if (!ok) {
        // Covers kept in a parent album folder (CD1/, CD2/, ...) are found
        // through RealUri / the music directory.
        ok = readLocalArtwork(job.uri, job.realUri, bytes);
      }
      if (m_client.hasError()) {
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
      // sync (idle-triggered or periodic reconciliation). Mock mode
      // just echoes its store; real mode skips silently while
      // disconnected (the Refresh/reconnect paths own recovery).
      if (m_mock) {
        mockSyncPlaylistInfos();
        postPlaylistMetadata(m_mockLibrary.playlists, job.a != 0);
        return;
      }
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

    // Everything below needs a live session (real or mock).
    if (!m_mock && !ensureRealConnection(error)) {
      markDisconnected(error);
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::Playback;
      update.playback.connected = false;
      update.playback.mock = m_mock;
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

    if (m_mock) {
      bool mutationOk = true;
      std::string mutationError;
      switch (job.kind) {
      case JobKind::Toggle:
        m_mockPlaying = !m_mockPlaying;
        if (m_mockPlaying && (m_mockPos < 0 || m_mockPos >= static_cast<int>(m_mockQueue.size())) && !m_mockQueue.empty()) {
          m_mockPos = 0;
        }
        break;
      case JobKind::Stop:
        m_mockPlaying = false;
        break;
      case JobKind::SetVolume:
        m_mockVolume = std::clamp(job.a, 0, 100);
        break;
      case JobKind::SetRandom:
        m_mockRandom = job.a != 0;
        break;
      case JobKind::SetRepeatMode:
        m_mockRepeat = job.a == 1 || job.a == 2;
        m_mockSingleState = job.a == 2 ? 1 : (job.a == 3 ? 2 : 0);
        break;
      case JobKind::SetConsume:
        m_mockConsume = job.a != 0;
        break;
      case JobKind::StartRescan:
        m_mockUpdateTicks = 3;
        break;
      case JobKind::LoadOutputs: {
        WorkerUpdate update;
        update.kind = WorkerUpdate::Kind::OutputsUpdate;
        update.outputs = m_mockOutputs;
        post(std::move(update));
        return;
      }
      case JobKind::SetOutputEnabled: {
        for (auto& output : m_mockOutputs) {
          if (output.id == job.a) {
            output.enabled = job.b != 0;
          }
        }
        WorkerUpdate update;
        update.kind = WorkerUpdate::Kind::OutputsUpdate;
        update.outputs = m_mockOutputs;
        post(std::move(update));
        return;
      }
      case JobKind::Next:
        if (!m_mockQueue.empty()) {
          m_mockPos = std::min(m_mockPos + 1, static_cast<int>(m_mockQueue.size()) - 1);
          m_mockElapsed = 0.0;
        }
        break;
      case JobKind::Previous:
        if (!m_mockQueue.empty()) {
          m_mockPos = std::max(m_mockPos - 1, 0);
          m_mockElapsed = 0.0;
        }
        break;
      case JobKind::Seek:
        m_mockElapsed = job.seekSeconds;
        break;
      case JobKind::PlayPos:
        if (job.a >= 0 && job.a < static_cast<int>(m_mockQueue.size())) {
          m_mockPos = job.a;
          m_mockPlaying = true;
          m_mockElapsed = 0.0;
        }
        break;
      case JobKind::DeletePos:
        if (job.a >= 0 && job.a < static_cast<int>(m_mockQueue.size())) {
          m_mockQueue.erase(m_mockQueue.begin() + job.a);
          if (m_mockPos >= job.a) {
            m_mockPos = std::max(0, m_mockPos - 1);
          }
        }
        break;
      case JobKind::MovePos: {
        if (job.a >= 0 && job.a < static_cast<int>(m_mockQueue.size()) && job.b >= 0 &&
            job.b < static_cast<int>(m_mockQueue.size()) && job.a != job.b) {
          Track moving = m_mockQueue[static_cast<std::size_t>(job.a)];
          m_mockQueue.erase(m_mockQueue.begin() + job.a);
          m_mockQueue.insert(m_mockQueue.begin() + job.b, std::move(moving));
          if (m_mockPos == job.a) {
            m_mockPos = job.b;
          }
        }
        break;
      }
      case JobKind::Clear:
        m_mockQueue.clear();
        m_mockPos = -1;
        m_mockPlaying = false;
        m_mockElapsed = 0.0;
        break;
      case JobKind::PlayContext: {
        m_mockQueue.clear();
        for (const auto& uri : job.uris) {
          if (auto track = findMockTrack(uri)) {
            m_mockQueue.push_back(*track);
          }
        }
        if (!m_mockQueue.empty()) {
          m_mockPos = std::clamp(job.a, 0, static_cast<int>(m_mockQueue.size()) - 1);
          m_mockPlaying = true;
          m_mockElapsed = 0.0;
        } else {
          m_mockPos = -1;
        }
        break;
      }
      case JobKind::AddToQueue: {
        for (const auto& uri : job.uris) {
          if (auto track = findMockTrack(uri)) {
            m_mockQueue.push_back(*track);
          }
        }
        break;
      }
      case JobKind::AddPlaylist: {
        std::vector<Track> tracks;
        if (mockPlaylistTracks(job.name, tracks)) {
          m_mockQueue.insert(m_mockQueue.end(), tracks.begin(), tracks.end());
        }
        break;
      }
      case JobKind::AddFolder: {
        std::vector<Track> tracks;
        if (mockFolderTracks(job.uri, tracks)) {
          m_mockQueue.insert(m_mockQueue.end(), tracks.begin(), tracks.end());
        }
        break;
      }
      case JobKind::InsertAt: {
        std::vector<Track> tracks;
        for (const auto& uri : job.uris) {
          if (auto track = findMockTrack(uri)) {
            tracks.push_back(*track);
          }
        }
        const int pos = std::clamp(job.a, 0, static_cast<int>(m_mockQueue.size()));
        m_mockQueue.insert(m_mockQueue.begin() + pos, tracks.begin(), tracks.end());
        break;
      }
      case JobKind::ReplaceNoPlay: {
        m_mockQueue.clear();
        for (const auto& uri : job.uris) {
          if (auto track = findMockTrack(uri)) {
            m_mockQueue.push_back(*track);
          }
        }
        m_mockPos = -1;
        m_mockPlaying = false;
        m_mockElapsed = 0.0;
        break;
      }
      case JobKind::PlayPlaylist: {
        std::vector<Track> tracks;
        if (mockPlaylistTracks(job.name, tracks)) {
          m_mockQueue = tracks;
          m_mockPos = tracks.empty() ? -1 : 0;
          m_mockPlaying = !tracks.empty();
          m_mockElapsed = 0.0;
        }
        break;
      }
      case JobKind::CreatePlaylist: {
        if (mockPlaylistStore(job.name) != nullptr) {
          mutationOk = false;
          mutationError = std::format("Playlist '{}' already exists", job.name);
        } else {
          m_mockPlaylists.emplace_back(job.name, std::vector<Track>{});
          mockSyncPlaylistInfos();
          postLibrary();
        }
        break;
      }
      case JobKind::DeletePlaylist: {
        const bool existed = mockPlaylistStore(job.name) != nullptr;
        std::erase_if(m_mockPlaylists, [&job](const auto& entry) { return entry.first == job.name; });
        mockSyncPlaylistInfos();
        postLibrary();
        if (!existed) {
          mutationOk = false;
          mutationError = std::format("No such playlist '{}'", job.name);
        }
        break;
      }
      case JobKind::RenamePlaylist: {
        bool found = false;
        bool targetExists = false;
        for (const auto& entry : m_mockPlaylists) {
          if (entry.first == job.uri) {
            found = true;
          }
          if (entry.first == job.name) {
            targetExists = true;
          }
        }
        if (!found) {
          mutationOk = false;
          mutationError = std::format("No such playlist '{}'", job.uri);
        } else if (targetExists) {
          mutationOk = false;
          mutationError = std::format("Playlist '{}' already exists", job.name);
        } else {
          for (auto& entry : m_mockPlaylists) {
            if (entry.first == job.uri) {
              entry.first = job.name;
            }
          }
          mockSyncPlaylistInfos();
          postLibrary();
        }
        break;
      }
      case JobKind::AddTracksToPlaylist: {
        if (mockPlaylistStore(job.name) == nullptr) {
          m_mockPlaylists.emplace_back(job.name, std::vector<Track>{});
        }
        if (std::vector<Track>* store = mockPlaylistStore(job.name)) {
          int added = 0;
          for (const std::string& uri : job.uris) {
            if (const auto track = findMockTrack(uri)) {
              store->push_back(*track);
              ++added;
            }
          }
          if (added == 0 && !job.uris.empty()) {
            mutationOk = false;
            mutationError = "No playable tracks could be added";
          }
          mockSyncPlaylistInfos();
          postLibrary();
        } else {
          mutationOk = false;
          mutationError = std::format("No such playlist '{}'", job.name);
        }
        break;
      }
      case JobKind::AddFolderToPlaylist: {
        std::vector<Track> tracks;
        if (mockFolderTracks(job.uri, tracks)) {
          if (mockPlaylistStore(job.name) == nullptr) {
            m_mockPlaylists.emplace_back(job.name, std::vector<Track>{});
          }
          if (std::vector<Track>* store = mockPlaylistStore(job.name)) {
            store->insert(store->end(), tracks.begin(), tracks.end());
          }
          mockSyncPlaylistInfos();
          postLibrary();
        } else {
          mutationOk = false;
          mutationError = std::format("No such folder '{}'", job.uri.empty() ? std::string{"<root>"} : job.uri);
        }
        break;
      }
      case JobKind::RemovePlaylistTracks: {
        if (std::vector<Track>* store = mockPlaylistStore(job.name)) {
          std::vector<int> positions = job.positions;
          std::ranges::sort(positions, std::greater{});
          int removed = 0;
          for (const int pos : positions) {
            if (pos >= 0 && pos < static_cast<int>(store->size())) {
              store->erase(store->begin() + pos);
              ++removed;
            }
          }
          if (removed == 0 && !job.positions.empty()) {
            mutationOk = false;
            mutationError = "Invalid playlist position";
          }
          postLibrary();
        } else {
          mutationOk = false;
          mutationError = std::format("No such playlist '{}'", job.name);
        }
        break;
      }
      case JobKind::MovePlaylistTrack: {
        if (std::vector<Track>* store = mockPlaylistStore(job.name)) {
          if (job.a >= 0 && job.a < static_cast<int>(store->size()) && job.b >= 0 &&
              job.b < static_cast<int>(store->size()) && job.a != job.b) {
            Track moving = (*store)[static_cast<std::size_t>(job.a)];
            store->erase(store->begin() + job.a);
            store->insert(store->begin() + job.b, std::move(moving));
          } else if (job.a != job.b) {
            mutationOk = false;
            mutationError = "Invalid playlist position";
          }
          postLibrary();
        } else {
          mutationOk = false;
          mutationError = std::format("No such playlist '{}'", job.name);
        }
        break;
      }
      case JobKind::ClearPlaylist: {
        if (std::vector<Track>* store = mockPlaylistStore(job.name)) {
          store->clear();
          postLibrary();
        } else {
          mutationOk = false;
          mutationError = std::format("No such playlist '{}'", job.name);
        }
        break;
      }
      case JobKind::SaveQueueAsPlaylist: {
        const bool existed = mockPlaylistStore(job.name) != nullptr;
        if (job.a == 0 && existed) {
          mutationOk = false;
          mutationError = std::format("Playlist '{}' already exists", job.name);
          break;
        }
        if (!existed) {
          m_mockPlaylists.emplace_back(job.name, std::vector<Track>{});
        }
        std::vector<Track>* store = mockPlaylistStore(job.name);
        if (job.a == 2) {
          *store = m_mockQueue;
        } else if (job.a == 1) {
          store->insert(store->end(), m_mockQueue.begin(), m_mockQueue.end());
        } else {
          *store = m_mockQueue;
        }
        mockSyncPlaylistInfos();
        postLibrary();
        break;
      }
      case JobKind::LoadPlaylistTracks: {
        WorkerUpdate update;
        update.kind = WorkerUpdate::Kind::PlaylistTracks;
        update.playlistName = job.name;
        (void)mockPlaylistTracks(job.name, update.playlistTracks);
        post(std::move(update));
        return;
      }
      case JobKind::LoadFolder: {
        WorkerUpdate update;
        update.kind = WorkerUpdate::Kind::FolderListingUpdate;
        update.folderOk = mockFolderListing(job.uri, update.folder);
        if (!update.folderOk) {
          update.folderError = "mock library not ready";
        }
        post(std::move(update));
        return;
      }
      case JobKind::PlayFolder: {
        std::vector<Track> tracks;
        if (mockFolderTracks(job.uri, tracks) && !tracks.empty()) {
          m_mockQueue = tracks;
          m_mockPos = 0;
          if (!job.name.empty()) {
            for (std::size_t i = 0; i < tracks.size(); ++i) {
              if (tracks[i].uri == job.name) {
                m_mockPos = static_cast<int>(i);
                break;
              }
            }
          }
          m_mockPlaying = true;
          m_mockElapsed = 0.0;
        }
        break;
      }
      case JobKind::Refresh:
      case JobKind::SyncPlaylists: // handled above
        break;
      case JobKind::Reconnect:
      case JobKind::ProbeEndpoint:
        break; // handled above, never reaches the mock switch
      default:
        break;
      }
      if (isPlaylistMutation(job.kind)) {
        postPlaylistOperation(job, mutationOk, mutationError);
      }
      mockPostPlayback();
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

  // -- Mock data -------------------------------------------------------------

  namespace {

    Track mockTrack(const char* uri, const char* title, const char* artist, const char* album, int trackNumber,
                    double duration) {
      Track track;
      track.uri = uri;
      track.title = title;
      track.artist = artist;
      track.albumArtist = artist;
      track.album = album;
      track.date = "2024-01-01";
      track.trackNumber = trackNumber;
      track.discNumber = 1;
      track.durationSeconds = duration;
      return track;
    }

  } // namespace

  void MpdWorker::initMock() {
    m_mockLibrary = LibrarySnapshot{};
    m_mockLibrary.connected = false;
    m_mockLibrary.mock = true;
    const std::vector<Track> all = {
        mockTrack("mock://neon-coast/01-neon-skyline", "Neon Skyline", "Neon Coast", "Midnight City Lights", 1, 214),
        mockTrack("mock://neon-coast/02-afterglow", "Afterglow", "Neon Coast", "Midnight City Lights", 2, 187),
        mockTrack("mock://neon-coast/03-harbor-lights", "Harbor Lights", "Neon Coast", "Midnight City Lights", 3, 243),
        mockTrack("mock://the-ferns/01-petal", "Petal", "The Ferns", "Slow Bloom", 1, 201),
        mockTrack("mock://the-ferns/02-understory", "Understory", "The Ferns", "Slow Bloom", 2, 176),
        mockTrack("mock://the-ferns/03-june-rain", "June Rain", "The Ferns", "Slow Bloom", 3, 228),
        mockTrack("mock://june-carpenter/01-folded-corners", "Folded Corners", "June Carpenter", "Paper Trails", 1, 193),
        mockTrack("mock://june-carpenter/02-margin-notes", "Margin Notes", "June Carpenter", "Paper Trails", 2, 167),
        mockTrack("mock://vector-club/01-circuit-kiss", "Circuit Kiss", "Vector Club", "Analog Heart", 1, 205),
        mockTrack("mock://vector-club/02-tape-rewind", "Tape Rewind", "Vector Club", "Analog Heart", 2, 178),
        mockTrack("mock://mono-avenue/01-dashboard", "Dashboard", "Mono Avenue", "Night Drive", 1, 233),
        mockTrack("mock://mono-avenue/02-exit-12", "Exit 12", "Mono Avenue", "Night Drive", 2, 189),
        mockTrack("mock://ensemble-nord/01-sketch-i", "Sketch I", "Ensemble Nord", "Classical Sketches", 1, 312),
        mockTrack("mock://ensemble-nord/02-sketch-ii", "Sketch II", "Ensemble Nord", "Classical Sketches", 2, 264),
    };
    m_mockLibrary.allTracks = all;
    m_mockLibrary.albums = groupTracksIntoAlbums(all);
    m_mockLibrary.playlists = {PlaylistInfo{.name = "Favorites"}, PlaylistInfo{.name = "Morning Drive"}};
    m_mockPlaylists = {
        {"Favorites", {all[1], all[3]}},
        {"Morning Drive", {all[10], all[6]}},
    };
    mockSyncPlaylistInfos();
    m_mockQueue = {all[0], all[1], all[2]};
    m_mockPos = 0;
    m_mockPlaying = false;
    m_mockElapsed = 42.0;
    m_mockOutputs = {
        AudioOutputInfo{.id = 0, .name = "Server speakers", .plugin = "pulse", .enabled = true},
        AudioOutputInfo{.id = 1, .name = "HTTP stream", .plugin = "httpd", .enabled = false},
    };
    m_mockReady = true;
  }

  bool MpdWorker::mockLibrary(LibrarySnapshot& out) const {
    if (!m_mockReady) {
      return false;
    }
    out = m_mockLibrary;
    out.connected = false;
    out.mock = true;
    out.error = m_lastError;
    return true;
  }

  bool MpdWorker::mockPlayback(PlaybackSnapshot& out) {
    if (!m_mockReady) {
      return false;
    }
    static thread_local std::chrono::steady_clock::time_point lastTick{};
    const auto now = std::chrono::steady_clock::now();
    if (m_mockPlaying && m_mockPos >= 0 && m_mockPos < static_cast<int>(m_mockQueue.size())) {
      const double delta = std::chrono::duration<double>(now - lastTick).count();
      if (delta > 0.0 && delta < 10.0) {
        m_mockElapsed += delta;
        const double duration = m_mockQueue[static_cast<std::size_t>(m_mockPos)].durationSeconds;
        if (duration > 0.0 && m_mockElapsed >= duration && m_mockPos + 1 < static_cast<int>(m_mockQueue.size())) {
          ++m_mockPos;
          m_mockElapsed = 0.0;
        }
      }
    }
    lastTick = now;

    out = PlaybackSnapshot{};
    out.connected = false;
    out.mock = true;
    out.error = m_lastError;
    out.state = m_mockPlaying ? PlayState::Play : PlayState::Pause;
    out.queue = m_mockQueue;
    for (std::size_t i = 0; i < out.queue.size(); ++i) {
      out.queue[i].pos = static_cast<int>(i);
    }
    out.queueLength = static_cast<int>(out.queue.size());
    out.songPos = m_mockPos;
    out.volume = m_mockVolume;
    out.random = m_mockRandom;
    out.repeat = m_mockRepeat;
    out.single = m_mockSingleState;
    out.consume = m_mockConsume ? 1 : 0;
    out.audioFormat = "44100:16:2";
    if (m_mockUpdateTicks > 0) {
      out.updatingDb = 1;
      --m_mockUpdateTicks;
    }
    out.serverHost = "mock";
    out.serverPort = 0;
    out.serverVersion = "mock";
    if (m_mockPos >= 0 && m_mockPos < static_cast<int>(m_mockQueue.size())) {
      out.current = m_mockQueue[static_cast<std::size_t>(m_mockPos)];
      out.current->pos = m_mockPos;
      out.songId = out.current->id;
      out.elapsedSeconds = m_mockElapsed;
      out.totalSeconds = out.current->durationSeconds;
    }
    return true;
  }

  void MpdWorker::mockPostPlayback() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Playback;
    PlaybackSnapshot snapshot;
    if (mockPlayback(snapshot)) {
      update.playback = std::move(snapshot);
      post(std::move(update));
    }
  }

  std::optional<Track> MpdWorker::findMockTrack(const std::string& uri) const {
    if (!m_mockReady) {
      return std::nullopt;
    }
    for (const auto& track : m_mockLibrary.allTracks) {
      if (track.uri == uri) {
        return track;
      }
    }
    return std::nullopt;
  }

  bool MpdWorker::mockPlaylistTracks(const std::string& name, std::vector<Track>& out) const {
    if (!m_mockReady) {
      return false;
    }
    out.clear();
    for (const auto& [playlistName, tracks] : m_mockPlaylists) {
      if (playlistName == name) {
        out = tracks;
        return true;
      }
    }
    return true;
  }

  void MpdWorker::mockSyncPlaylistInfos() {
    m_mockLibrary.playlists.clear();
    for (const auto& [name, tracks] : m_mockPlaylists) {
      m_mockLibrary.playlists.push_back(
          PlaylistInfo{.name = name, .trackCount = static_cast<int>(tracks.size())});
    }
  }

  std::vector<Track>* MpdWorker::mockPlaylistStore(const std::string& name) {
    for (auto& [playlistName, tracks] : m_mockPlaylists) {
      if (playlistName == name) {
        return &tracks;
      }
    }
    return nullptr;
  }

  bool MpdWorker::mockFolderListing(const std::string& path, FolderListing& out) const {
    if (!m_mockReady) {
      return false;
    }
    out = FolderListing{};
    out.path = path;
    for (const auto& track : m_mockLibrary.allTracks) {
      const std::string dir = folderPathOfUri(track.uri);
      if (dir == path) {
        out.tracks.push_back(track);
      } else if (path.empty() || dir.starts_with(path + "/")) {
        const std::string remainder = path.empty() ? dir : dir.substr(path.size() + 1);
        const std::string child = remainder.substr(0, remainder.find('/'));
        out.subfolders.push_back(path.empty() ? child : path + "/" + child);
      }
    }
    std::ranges::sort(out.subfolders);
    out.subfolders.erase(std::ranges::unique(out.subfolders).begin(), out.subfolders.end());
    std::ranges::sort(out.tracks, [](const Track& a, const Track& b) { return a.uri < b.uri; });
    return true;
  }

  bool MpdWorker::mockFolderTracks(const std::string& path, std::vector<Track>& out) const {
    if (!m_mockReady) {
      return false;
    }
    out.clear();
    for (const auto& track : m_mockLibrary.allTracks) {
      if (uriUnderFolder(track.uri, path)) {
        out.push_back(track);
      }
    }
    std::ranges::sort(out, [](const Track& a, const Track& b) { return a.uri < b.uri; });
    return true;
  }

} // namespace mpdplayer
