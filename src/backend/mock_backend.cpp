#include "backend/mock_backend.hpp"

#include "core/deferred_call.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <functional>
#include <utility>

namespace mpdplayer {

  bool MockBackend::isPlaylistMutation(JobKind kind) {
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

  const char* MockBackend::playlistOperationLabel(JobKind kind) {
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


  MockBackend::MockBackend() = default;

  MockBackend::~MockBackend() { stop(); }

  void MockBackend::setFallbackError(std::string error) { m_error = std::move(error); }

  void MockBackend::setUpdateCallback(UpdateCallback callback) { m_onUpdate = std::move(callback); }

  BackendCapabilities MockBackend::capabilities() const {
    // No artwork fetching: mock tracks have no real covers to fetch.
    return BackendCapabilities{.playlists = true,
                               .outputs = true,
                               .folders = true,
                               .rescan = true,
                               .artwork = false,
                               .lyrics = true,
                               .albums = true,
                               .artists = true,
                               .tracks = true,
                               .search = true};
  }

  void MockBackend::configureBackend(BackendConfig config) {
    // The mock library is fixed; there is no endpoint to configure.
    (void)config;
  }

  void MockBackend::requestReconnect(BackendConfig config) {
    // Standalone mock has no server to reconnect to (MpdBackend routes
    // reconnects to the real worker instead).
    WorkerUpdate result;
    result.kind = WorkerUpdate::Kind::ConnectionResult;
    result.connectionOk = false;
    result.connectionError = "mock backend: no server";
    result.connectionHost = config.endpoint;
    result.connectionPort = 0;
    post(std::move(result));
  }

  void MockBackend::probeEndpoint(BackendConfig config) {
    WorkerUpdate result;
    result.kind = WorkerUpdate::Kind::ConnectionProbeResult;
    result.connectionOk = false;
    result.connectionError = "mock backend: no server to probe";
    result.connectionHost = config.endpoint;
    result.connectionPort = 0;
    post(std::move(result));
  }

  void MockBackend::start() {
    if (m_running.load()) {
      return;
    }
    m_running.store(true);
    m_thread = std::thread([this] { threadLoop(); });
  }

  void MockBackend::stop() {
    {
      std::scoped_lock lock(m_queueMutex);
      m_running.store(false);
      m_jobs.clear();
    }
    m_queueCv.notify_all();
    if (m_thread.joinable()) {
      m_thread.join();
    }
  }

  void MockBackend::enqueue(Job job) {
    {
      std::scoped_lock lock(m_queueMutex);
      if (!m_running.load()) {
        return;
      }
      m_jobs.push_back(std::move(job));
    }
    m_queueCv.notify_one();
  }

  void MockBackend::requestLoad() { enqueue(Job{.kind = JobKind::Load}); }

  void MockBackend::requestRefresh() {
    if (m_refreshQueued.exchange(true)) {
      return;
    }
    enqueue(Job{.kind = JobKind::Refresh});
  }

  void MockBackend::requestPlaylistSync(bool eventTriggered) {
    if (eventTriggered) {
      enqueue(Job{.kind = JobKind::SyncPlaylists, .a = 1});
      return;
    }
    if (m_playlistSyncQueued.exchange(true)) {
      return;
    }
    enqueue(Job{.kind = JobKind::SyncPlaylists, .a = 0});
  }

  void MockBackend::togglePause() { enqueue(Job{.kind = JobKind::Toggle}); }
  void MockBackend::stopPlayback() { enqueue(Job{.kind = JobKind::Stop}); }
  void MockBackend::setVolume(int volume) { enqueue(Job{.kind = JobKind::SetVolume, .a = volume}); }
  void MockBackend::setShuffle(bool shuffle) { enqueue(Job{.kind = JobKind::SetRandom, .a = shuffle ? 1 : 0}); }
  void MockBackend::setRepeatMode(int mode) { enqueue(Job{.kind = JobKind::SetRepeatMode, .a = mode}); }
  void MockBackend::setConsume(bool consume) { enqueue(Job{.kind = JobKind::SetConsume, .a = consume ? 1 : 0}); }
  void MockBackend::startRescan() { enqueue(Job{.kind = JobKind::StartRescan}); }
  void MockBackend::loadOutputs() { enqueue(Job{.kind = JobKind::LoadOutputs}); }
  void MockBackend::playNext() { enqueue(Job{.kind = JobKind::Next}); }
  void MockBackend::playPrevious() { enqueue(Job{.kind = JobKind::Previous}); }
  void MockBackend::seekCurrent(double seconds) { enqueue(Job{.kind = JobKind::Seek, .seekSeconds = seconds}); }
  void MockBackend::playQueuePos(int pos) { enqueue(Job{.kind = JobKind::PlayPos, .a = pos}); }
  void MockBackend::deleteQueuePos(int pos) { enqueue(Job{.kind = JobKind::DeletePos, .a = pos}); }
  void MockBackend::moveQueuePos(int from, int to) { enqueue(Job{.kind = JobKind::MovePos, .a = from, .b = to}); }
  void MockBackend::clearQueue() { enqueue(Job{.kind = JobKind::Clear}); }
  void MockBackend::playPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::PlayPlaylist, .name = name}); }
  void MockBackend::createPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::CreatePlaylist, .name = name}); }
  void MockBackend::deletePlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::DeletePlaylist, .name = name}); }
  void MockBackend::clearPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::ClearPlaylist, .name = name}); }
  void MockBackend::loadPlaylistTracks(const std::string& name) { enqueue(Job{.kind = JobKind::LoadPlaylistTracks, .name = name}); }
  void MockBackend::loadFolder(const std::string& path) { enqueue(Job{.kind = JobKind::LoadFolder, .uri = path}); }

  void MockBackend::setOutputEnabled(int id, bool enabled) {
    enqueue(Job{.kind = JobKind::SetOutputEnabled, .a = id, .b = enabled ? 1 : 0});
  }
  void MockBackend::playContext(std::vector<std::string> uris, int startIndex) {
    enqueue(Job{.kind = JobKind::PlayContext, .uris = std::move(uris), .a = startIndex});
  }
  void MockBackend::addToQueue(std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::AddToQueue, .uris = std::move(uris)});
  }
  void MockBackend::addPlaylistToQueue(const std::string& name) {
    enqueue(Job{.kind = JobKind::AddPlaylist, .name = name});
  }
  void MockBackend::addFolderToQueue(const std::string& path) {
    enqueue(Job{.kind = JobKind::AddFolder, .uri = path});
  }
  void MockBackend::insertQueueAt(int pos, std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::InsertAt, .uris = std::move(uris), .a = pos});
  }
  void MockBackend::replaceQueueNoPlay(std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::ReplaceNoPlay, .uris = std::move(uris)});
  }
  void MockBackend::playFolder(const std::string& path, const std::string& startUri) {
    enqueue(Job{.kind = JobKind::PlayFolder, .uri = path, .name = startUri});
  }
  void MockBackend::fetchArtwork(const std::string& key, const std::string& uri, const std::string& realUri,
                                 const std::filesystem::path& cachePath) {
    enqueue(Job{.kind = JobKind::FetchArtwork, .uri = uri, .realUri = realUri, .key = key, .path = cachePath});
  }
  void MockBackend::fetchLyrics(const Track& track) {
    // Job fields: uri = track uri, name = title, key = "artist — album".
    enqueue(Job{.kind = JobKind::FetchLyrics,
                .uri = track.uri,
                .name = track.displayTitle(),
                .key = track.displayArtist() + " — " + track.album});
  }
  void MockBackend::renamePlaylist(const std::string& from, const std::string& to) {
    // Job fields: uri = old name, name = new name.
    enqueue(Job{.kind = JobKind::RenamePlaylist, .uri = from, .name = to});
  }
  void MockBackend::addTracksToPlaylist(const std::string& name, std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::AddTracksToPlaylist, .name = name, .uris = std::move(uris)});
  }
  void MockBackend::addFolderToPlaylist(const std::string& name, const std::string& path) {
    enqueue(Job{.kind = JobKind::AddFolderToPlaylist, .uri = path, .name = name});
  }
  void MockBackend::removePlaylistTracks(const std::string& name, std::vector<int> positions) {
    enqueue(Job{.kind = JobKind::RemovePlaylistTracks, .name = name, .positions = std::move(positions)});
  }
  void MockBackend::movePlaylistTrack(const std::string& name, int from, int to) {
    enqueue(Job{.kind = JobKind::MovePlaylistTrack, .name = name, .a = from, .b = to});
  }
  void MockBackend::saveQueueAsPlaylist(const std::string& name, int mode) {
    enqueue(Job{.kind = JobKind::SaveQueueAsPlaylist, .name = name, .a = mode});
  }

  void MockBackend::threadLoop() {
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

  void MockBackend::post(WorkerUpdate update) {
    auto callback = m_onUpdate;
    if (!callback) {
      return;
    }
    DeferredCall::callLater([callback = std::move(callback), update = std::move(update)]() mutable {
      callback(std::move(update));
    });
  }

  void MockBackend::postLibrary() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Library;
    LibrarySnapshot snapshot;
    if (buildLibrary(snapshot)) {
      update.library = std::move(snapshot);
    }
    post(std::move(update));
  }

  void MockBackend::postPlaylistMetadata(std::vector<PlaylistInfo> infos, bool eventTriggered) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::PlaylistMetadata;
    update.playlistInfos = std::move(infos);
    update.playlistEvent = eventTriggered;
    post(std::move(update));
  }

  void MockBackend::postPlaylistOperation(const Job& job, bool ok, const std::string& error) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::PlaylistOperation;
    update.operationOk = ok;
    update.operationLabel = playlistOperationLabel(job.kind);
    update.operationPlaylist = job.kind == JobKind::RenamePlaylist ? job.uri : job.name;
    update.operationError = ok ? std::string{} : (error.empty() ? std::string{"MPD command failed"} : error);
    post(std::move(update));
  }

  void MockBackend::execute(const Job& job) {
    if (job.kind == JobKind::Load) {
      ensureInitialized();
      postLibrary();
      postPlayback();
      return;
    }
    if (job.kind == JobKind::SyncPlaylists) {
      ensureInitialized();
      syncPlaylistInfos();
      postPlaylistMetadata(m_library.playlists, job.a != 0);
      return;
    }
    if (job.kind == JobKind::FetchLyrics) {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::Lyrics;
      update.lyricsUri = job.uri;
      update.lyricsOk = !job.uri.empty();
      if (update.lyricsOk) {
        update.lyricsLines = {
            LyricLine{.timeSeconds = 0.0, .text = "(mock lyrics)"},
            LyricLine{.timeSeconds = 5.0, .text = job.name},
            LyricLine{.timeSeconds = 15.0, .text = job.key},
            LyricLine{.timeSeconds = 30.0, .text = "(synced demo line)"},
        };
      }
      post(std::move(update));
      return;
    }
    if (job.kind == JobKind::FetchArtwork) {
      // Mock tracks have no artwork to fetch (matches the former
      // in-worker mock mode, which posted nothing).
      return;
    }
    ensureInitialized();
    bool mutationOk = true;
    std::string mutationError;
    switch (job.kind) {
    case JobKind::Toggle:
      m_playing = !m_playing;
      if (m_playing && (m_pos < 0 || m_pos >= static_cast<int>(m_queue.size())) && !m_queue.empty()) {
        m_pos = 0;
      }
      break;
    case JobKind::Stop:
      m_playing = false;
      break;
    case JobKind::SetVolume:
      m_volume = std::clamp(job.a, 0, 100);
      break;
    case JobKind::SetRandom:
      m_random = job.a != 0;
      break;
    case JobKind::SetRepeatMode:
      m_repeat = job.a == 1 || job.a == 2;
      m_singleState = job.a == 2 ? 1 : (job.a == 3 ? 2 : 0);
      break;
    case JobKind::SetConsume:
      m_consume = job.a != 0;
      break;
    case JobKind::StartRescan:
      m_updateTicks = 3;
      break;
    case JobKind::LoadOutputs: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::OutputsUpdate;
      update.outputs = m_outputs;
      post(std::move(update));
      return;
    }
    case JobKind::SetOutputEnabled: {
      for (auto& output : m_outputs) {
        if (output.id == job.a) {
          output.enabled = job.b != 0;
        }
      }
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::OutputsUpdate;
      update.outputs = m_outputs;
      post(std::move(update));
      return;
    }
    case JobKind::Next:
      if (!m_queue.empty()) {
        m_pos = std::min(m_pos + 1, static_cast<int>(m_queue.size()) - 1);
        m_elapsed = 0.0;
      }
      break;
    case JobKind::Previous:
      if (!m_queue.empty()) {
        m_pos = std::max(m_pos - 1, 0);
        m_elapsed = 0.0;
      }
      break;
    case JobKind::Seek:
      m_elapsed = job.seekSeconds;
      break;
    case JobKind::PlayPos:
      if (job.a >= 0 && job.a < static_cast<int>(m_queue.size())) {
        m_pos = job.a;
        m_playing = true;
        m_elapsed = 0.0;
      }
      break;
    case JobKind::DeletePos:
      if (job.a >= 0 && job.a < static_cast<int>(m_queue.size())) {
        m_queue.erase(m_queue.begin() + job.a);
        if (m_pos >= job.a) {
          m_pos = std::max(0, m_pos - 1);
        }
      }
      break;
    case JobKind::MovePos: {
      if (job.a >= 0 && job.a < static_cast<int>(m_queue.size()) && job.b >= 0 &&
          job.b < static_cast<int>(m_queue.size()) && job.a != job.b) {
        Track moving = m_queue[static_cast<std::size_t>(job.a)];
        m_queue.erase(m_queue.begin() + job.a);
        m_queue.insert(m_queue.begin() + job.b, std::move(moving));
        if (m_pos == job.a) {
          m_pos = job.b;
        }
      }
      break;
    }
    case JobKind::Clear:
      m_queue.clear();
      m_pos = -1;
      m_playing = false;
      m_elapsed = 0.0;
      break;
    case JobKind::PlayContext: {
      m_queue.clear();
      for (const auto& uri : job.uris) {
        if (auto track = findTrack(uri)) {
          m_queue.push_back(*track);
        }
      }
      if (!m_queue.empty()) {
        m_pos = std::clamp(job.a, 0, static_cast<int>(m_queue.size()) - 1);
        m_playing = true;
        m_elapsed = 0.0;
      } else {
        m_pos = -1;
      }
      break;
    }
    case JobKind::AddToQueue: {
      for (const auto& uri : job.uris) {
        if (auto track = findTrack(uri)) {
          m_queue.push_back(*track);
        }
      }
      break;
    }
    case JobKind::AddPlaylist: {
      std::vector<Track> tracks;
      if (playlistTracks(job.name, tracks)) {
        m_queue.insert(m_queue.end(), tracks.begin(), tracks.end());
      }
      break;
    }
    case JobKind::AddFolder: {
      std::vector<Track> tracks;
      if (folderTracks(job.uri, tracks)) {
        m_queue.insert(m_queue.end(), tracks.begin(), tracks.end());
      }
      break;
    }
    case JobKind::InsertAt: {
      std::vector<Track> tracks;
      for (const auto& uri : job.uris) {
        if (auto track = findTrack(uri)) {
          tracks.push_back(*track);
        }
      }
      const int pos = std::clamp(job.a, 0, static_cast<int>(m_queue.size()));
      m_queue.insert(m_queue.begin() + pos, tracks.begin(), tracks.end());
      break;
    }
    case JobKind::ReplaceNoPlay: {
      m_queue.clear();
      for (const auto& uri : job.uris) {
        if (auto track = findTrack(uri)) {
          m_queue.push_back(*track);
        }
      }
      m_pos = -1;
      m_playing = false;
      m_elapsed = 0.0;
      break;
    }
    case JobKind::PlayPlaylist: {
      std::vector<Track> tracks;
      if (playlistTracks(job.name, tracks)) {
        m_queue = tracks;
        m_pos = tracks.empty() ? -1 : 0;
        m_playing = !tracks.empty();
        m_elapsed = 0.0;
      }
      break;
    }
    case JobKind::CreatePlaylist: {
      if (playlistStore(job.name) != nullptr) {
        mutationOk = false;
        mutationError = std::format("Playlist '{}' already exists", job.name);
      } else {
        m_playlists.emplace_back(job.name, std::vector<Track>{});
        syncPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::DeletePlaylist: {
      const bool existed = playlistStore(job.name) != nullptr;
      std::erase_if(m_playlists, [&job](const auto& entry) { return entry.first == job.name; });
      syncPlaylistInfos();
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
      for (const auto& entry : m_playlists) {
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
        for (auto& entry : m_playlists) {
          if (entry.first == job.uri) {
            entry.first = job.name;
          }
        }
        syncPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::AddTracksToPlaylist: {
      if (playlistStore(job.name) == nullptr) {
        m_playlists.emplace_back(job.name, std::vector<Track>{});
      }
      if (std::vector<Track>* store = playlistStore(job.name)) {
        int added = 0;
        for (const std::string& uri : job.uris) {
          if (const auto track = findTrack(uri)) {
            store->push_back(*track);
            ++added;
          }
        }
        if (added == 0 && !job.uris.empty()) {
          mutationOk = false;
          mutationError = "No playable tracks could be added";
        }
        syncPlaylistInfos();
        postLibrary();
      } else {
        mutationOk = false;
        mutationError = std::format("No such playlist '{}'", job.name);
      }
      break;
    }
    case JobKind::AddFolderToPlaylist: {
      std::vector<Track> tracks;
      if (folderTracks(job.uri, tracks)) {
        if (playlistStore(job.name) == nullptr) {
          m_playlists.emplace_back(job.name, std::vector<Track>{});
        }
        if (std::vector<Track>* store = playlistStore(job.name)) {
          store->insert(store->end(), tracks.begin(), tracks.end());
        }
        syncPlaylistInfos();
        postLibrary();
      } else {
        mutationOk = false;
        mutationError = std::format("No such folder '{}'", job.uri.empty() ? std::string{"<root>"} : job.uri);
      }
      break;
    }
    case JobKind::RemovePlaylistTracks: {
      if (std::vector<Track>* store = playlistStore(job.name)) {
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
      if (std::vector<Track>* store = playlistStore(job.name)) {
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
      if (std::vector<Track>* store = playlistStore(job.name)) {
        store->clear();
        postLibrary();
      } else {
        mutationOk = false;
        mutationError = std::format("No such playlist '{}'", job.name);
      }
      break;
    }
    case JobKind::SaveQueueAsPlaylist: {
      const bool existed = playlistStore(job.name) != nullptr;
      if (job.a == 0 && existed) {
        mutationOk = false;
        mutationError = std::format("Playlist '{}' already exists", job.name);
        break;
      }
      if (!existed) {
        m_playlists.emplace_back(job.name, std::vector<Track>{});
      }
      std::vector<Track>* store = playlistStore(job.name);
      if (job.a == 2) {
        *store = m_queue;
      } else if (job.a == 1) {
        store->insert(store->end(), m_queue.begin(), m_queue.end());
      } else {
        *store = m_queue;
      }
      syncPlaylistInfos();
      postLibrary();
      break;
    }
    case JobKind::LoadPlaylistTracks: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::PlaylistTracks;
      update.playlistName = job.name;
      (void)playlistTracks(job.name, update.playlistTracks);
      post(std::move(update));
      return;
    }
    case JobKind::LoadFolder: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::FolderListingUpdate;
      update.folderOk = folderListing(job.uri, update.folder);
      if (!update.folderOk) {
        update.folderError = "mock library not ready";
      }
      post(std::move(update));
      return;
    }
    case JobKind::PlayFolder: {
      std::vector<Track> tracks;
      if (folderTracks(job.uri, tracks) && !tracks.empty()) {
        m_queue = tracks;
        m_pos = 0;
        if (!job.name.empty()) {
          for (std::size_t i = 0; i < tracks.size(); ++i) {
            if (tracks[i].uri == job.name) {
              m_pos = static_cast<int>(i);
              break;
            }
          }
        }
        m_playing = true;
        m_elapsed = 0.0;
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
    postPlayback();
    return;
  }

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

  void MockBackend::ensureInitialized() {
    if (m_ready) {
      // Seeded once (like the former in-worker initMock guard): later
      // loads/fallback activations preserve queue/playback state.
      return;
    }
    m_library = LibrarySnapshot{};
    m_library.connected = false;
    m_library.mock = true;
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
    m_library.allTracks = all;
    m_library.albums = groupTracksIntoAlbums(all);
    m_library.playlists = {PlaylistInfo{.name = "Favorites"}, PlaylistInfo{.name = "Morning Drive"}};
    m_playlists = {
        {"Favorites", {all[1], all[3]}},
        {"Morning Drive", {all[10], all[6]}},
    };
    syncPlaylistInfos();
    m_queue = {all[0], all[1], all[2]};
    m_pos = 0;
    m_playing = false;
    m_elapsed = 42.0;
    m_outputs = {
        AudioOutputInfo{.id = 0, .name = "Server speakers", .plugin = "pulse", .enabled = true},
        AudioOutputInfo{.id = 1, .name = "HTTP stream", .plugin = "httpd", .enabled = false},
    };
    m_ready = true;
  }

  bool MockBackend::buildLibrary(LibrarySnapshot& out) const {
    if (!m_ready) {
      return false;
    }
    out = m_library;
    out.connected = false;
    out.mock = true;
    out.error = m_error;
    return true;
  }

  bool MockBackend::buildPlayback(PlaybackSnapshot& out) {
    if (!m_ready) {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_playing && m_pos >= 0 && m_pos < static_cast<int>(m_queue.size())) {
      const double delta = std::chrono::duration<double>(now - m_lastTick).count();
      if (delta > 0.0 && delta < 10.0) {
        m_elapsed += delta;
        const double duration = m_queue[static_cast<std::size_t>(m_pos)].durationSeconds;
        if (duration > 0.0 && m_elapsed >= duration && m_pos + 1 < static_cast<int>(m_queue.size())) {
          ++m_pos;
          m_elapsed = 0.0;
        }
      }
    }
    m_lastTick = now;

    out = PlaybackSnapshot{};
    out.connected = false;
    out.mock = true;
    out.error = m_error;
    out.state = m_playing ? PlayState::Play : PlayState::Pause;
    out.queue = m_queue;
    for (std::size_t i = 0; i < out.queue.size(); ++i) {
      out.queue[i].pos = static_cast<int>(i);
    }
    out.queueLength = static_cast<int>(out.queue.size());
    out.songPos = m_pos;
    out.volume = m_volume;
    out.random = m_random;
    out.repeat = m_repeat;
    out.single = m_singleState;
    out.consume = m_consume ? 1 : 0;
    out.audioFormat = "44100:16:2";
    if (m_updateTicks > 0) {
      out.updatingDb = 1;
      --m_updateTicks;
    }
    out.serverHost = "mock";
    out.serverPort = 0;
    out.serverVersion = "mock";
    if (m_pos >= 0 && m_pos < static_cast<int>(m_queue.size())) {
      out.current = m_queue[static_cast<std::size_t>(m_pos)];
      out.current->pos = m_pos;
      out.songId = out.current->id;
      out.elapsedSeconds = m_elapsed;
      out.totalSeconds = out.current->durationSeconds;
    }
    return true;
  }

  void MockBackend::postPlayback() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Playback;
    PlaybackSnapshot snapshot;
    if (buildPlayback(snapshot)) {
      update.playback = std::move(snapshot);
      post(std::move(update));
    }
  }

  std::optional<Track> MockBackend::findTrack(const std::string& uri) const {
    if (!m_ready) {
      return std::nullopt;
    }
    for (const auto& track : m_library.allTracks) {
      if (track.uri == uri) {
        return track;
      }
    }
    return std::nullopt;
  }

  bool MockBackend::playlistTracks(const std::string& name, std::vector<Track>& out) const {
    if (!m_ready) {
      return false;
    }
    out.clear();
    for (const auto& [playlistName, tracks] : m_playlists) {
      if (playlistName == name) {
        out = tracks;
        return true;
      }
    }
    return true;
  }

  void MockBackend::syncPlaylistInfos() {
    m_library.playlists.clear();
    for (const auto& [name, tracks] : m_playlists) {
      m_library.playlists.push_back(
          PlaylistInfo{.name = name, .trackCount = static_cast<int>(tracks.size())});
    }
  }

  std::vector<Track>* MockBackend::playlistStore(const std::string& name) {
    for (auto& [playlistName, tracks] : m_playlists) {
      if (playlistName == name) {
        return &tracks;
      }
    }
    return nullptr;
  }

  bool MockBackend::folderListing(const std::string& path, FolderListing& out) const {
    if (!m_ready) {
      return false;
    }
    out = FolderListing{};
    out.path = path;
    for (const auto& track : m_library.allTracks) {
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

  bool MockBackend::folderTracks(const std::string& path, std::vector<Track>& out) const {
    if (!m_ready) {
      return false;
    }
    out.clear();
    for (const auto& track : m_library.allTracks) {
      if (uriUnderFolder(track.uri, path)) {
        out.push_back(track);
      }
    }
    std::ranges::sort(out, [](const Track& a, const Track& b) { return a.uri < b.uri; });
    return true;
  }


} // namespace mpdplayer
