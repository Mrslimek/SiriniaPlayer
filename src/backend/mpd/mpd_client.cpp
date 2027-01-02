#include "backend/mpd/mpd_client.hpp"

#include <mpd/client.h>

#include <sys/socket.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <utility>

namespace mpdplayer {

  namespace {

    std::string tagOr(const mpd_song* song, mpd_tag_type type, const char* fallback = "") {
      const char* value = mpd_song_get_tag(song, type, 0);
      return value != nullptr ? value : fallback;
    }

    Track trackFromSong(const mpd_song* song) {
      Track track;
      const char* uri = mpd_song_get_uri(song);
      track.uri = uri != nullptr ? uri : "";
#if LIBMPDCLIENT_CHECK_VERSION(2, 25, 0)
      const char* realUri = mpd_song_get_real_uri(song);
#else
      const char* realUri = nullptr;
#endif
      track.realUri = realUri != nullptr ? realUri : "";
      track.title = tagOr(song, MPD_TAG_TITLE);
      track.artist = tagOr(song, MPD_TAG_ARTIST);
      track.albumArtist = tagOr(song, MPD_TAG_ALBUM_ARTIST);
      track.album = tagOr(song, MPD_TAG_ALBUM);
      track.genre = tagOr(song, MPD_TAG_GENRE);
      track.composer = tagOr(song, MPD_TAG_COMPOSER);
      track.date = tagOr(song, MPD_TAG_DATE);
      track.trackNumber = parseLeadingInt(tagOr(song, MPD_TAG_TRACK));
      track.discNumber = parseLeadingInt(tagOr(song, MPD_TAG_DISC));
      const unsigned durationMs = mpd_song_get_duration_ms(song);
      track.durationSeconds = static_cast<double>(durationMs) / 1000.0;
      if (track.durationSeconds <= 0.0) {
        track.durationSeconds = static_cast<double>(mpd_song_get_duration(song));
      }
      track.pos = static_cast<int>(mpd_song_get_pos(song));
      track.id = static_cast<int>(mpd_song_get_id(song));
      if (track.title.empty()) {
        // Fall back to the file name for untagged files.
        const std::size_t slash = track.uri.find_last_of('/');
        track.title = slash == std::string::npos ? track.uri : track.uri.substr(slash + 1);
      }
      return track;
    }

    std::vector<Track> recvAllSongs(mpd_connection* connection) {
      std::vector<Track> tracks;
      while (mpd_entity* entity = mpd_recv_entity(connection)) {
        if (mpd_entity_get_type(entity) == MPD_ENTITY_TYPE_SONG) {
          if (const mpd_song* song = mpd_entity_get_song(entity)) {
            tracks.push_back(trackFromSong(song));
          }
        }
        mpd_entity_free(entity);
      }
      return tracks;
    }

  } // namespace

  MpdClient::~MpdClient() { disconnect(); }

  bool MpdClient::connect(const std::string& host, unsigned port, const std::string& password, unsigned timeoutMs,
                          std::string& error) {
    disconnect();
    m_host = host;
    m_port = port;
    m_connection = mpd_connection_new(host.c_str(), port, timeoutMs);
    if (m_connection == nullptr) {
      error = "failed to allocate MPD connection";
      return false;
    }
    if (mpd_connection_get_error(m_connection) != MPD_ERROR_SUCCESS) {
      error = errorMessage();
      disconnect();
      return false;
    }
    if (!password.empty() && !mpd_run_password(m_connection, password.c_str())) {
      error = errorMessage();
      disconnect();
      return false;
    }
    // One larger chunk keeps albumart round-trips small; the fetch loop still
    // walks offsets until a short chunk arrives.
    (void)mpd_run_binarylimit(m_connection, 65536);
    return ensureOk(error);
  }

  void MpdClient::disconnect() {
    if (m_connection != nullptr) {
      mpd_connection_free(m_connection);
      m_connection = nullptr;
    }
  }

  bool MpdClient::hasError() const {
    return m_connection != nullptr && mpd_connection_get_error(m_connection) != MPD_ERROR_SUCCESS;
  }

  std::string MpdClient::errorMessage() const {
    if (m_connection == nullptr) {
      return "not connected to MPD";
    }
    // mpd_connection_get_error_message() asserts when no error is set, and
    // some failed picture reads report -1 without setting one.
    if (mpd_connection_get_error(m_connection) == MPD_ERROR_SUCCESS) {
      return "MPD command failed";
    }
    const char* message = mpd_connection_get_error_message(m_connection);
    return message != nullptr && message[0] != '\0' ? message : "MPD connection error";
  }

  bool MpdClient::ensureOk(std::string& error) {
    if (m_connection == nullptr) {
      error = "not connected to MPD";
      return false;
    }
    if (mpd_connection_get_error(m_connection) != MPD_ERROR_SUCCESS) {
      error = errorMessage();
      return false;
    }
    return true;
  }

  bool MpdClient::fetchLibrary(LibrarySnapshot& out, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    // listallinfo over the whole music directory: a bare `search` is rejected
    // by MPD ("too few arguments"), and this returns every song in one pass.
    if (!mpd_send_list_all_meta(m_connection, "")) {
      error = errorMessage();
      return false;
    }
    out.allTracks = recvAllSongs(m_connection);
    (void)mpd_response_finish(m_connection);
    if (!ensureOk(error)) {
      return false;
    }
    std::ranges::sort(out.allTracks, [](const Track& a, const Track& b) { return a.uri < b.uri; });
    out.albums = groupTracksIntoAlbums(out.allTracks);

    // Stored-playlist names/counts are metadata-only (playlistlength,
    // not per-playlist song downloads). A metadata failure leaves the
    // playlist list empty/partial but must not fail the whole library.
    std::string playlistError;
    (void)fetchPlaylistsMetadata(out.playlists, playlistError);
    out.connected = true;
    out.mock = false;
    out.error.clear();
    return ensureOk(error);
  }

  bool MpdClient::fetchPlaylistsMetadata(std::vector<PlaylistInfo>& out, std::string& error) {
    out.clear();
    if (!ensureOk(error)) {
      return false;
    }
    if (!mpd_send_list_playlists(m_connection)) {
      error = errorMessage();
      (void)mpd_connection_clear_error(m_connection);
      return false;
    }
    while (mpd_pair* pair = mpd_recv_pair(m_connection)) {
      if (pair->name != nullptr && pair->value != nullptr && std::string_view(pair->name) == "playlist") {
        out.push_back(PlaylistInfo{.name = pair->value});
      } else if (pair->name != nullptr && pair->value != nullptr &&
                 std::string_view(pair->name) == "Last-Modified" && !out.empty()) {
        out.back().lastModified = pair->value;
      }
      mpd_return_pair(m_connection, pair);
    }
    (void)mpd_response_finish(m_connection);
    if (mpd_connection_get_error(m_connection) != MPD_ERROR_SUCCESS) {
      error = errorMessage();
      (void)mpd_connection_clear_error(m_connection);
      return false;
    }
    // Entry counts via the dedicated playlistlength command: one tiny
    // round trip per playlist instead of downloading every song just
    // to count it. A failed count (playlist deleted mid-scan by
    // another client, permission, ...) stays unknown (-1) and must
    // not poison the rest of the fetch.
    for (PlaylistInfo& info : out) {
      std::string lengthError;
      int songs = -1;
      if (fetchPlaylistLength(info.name, songs, lengthError)) {
        info.trackCount = songs;
      }
    }
    error.clear();
    return true;
  }

  bool MpdClient::fetchPlaylistLength(const std::string& name, int& songs, std::string& error) {
    songs = -1;
    if (!ensureOk(error)) {
      return false;
    }
#if LIBMPDCLIENT_CHECK_VERSION(2, 23, 0)
    if (!mpd_send_playlistlength(m_connection, name.c_str())) {
      error = errorMessage();
      (void)mpd_connection_clear_error(m_connection);
      return false;
    }
    while (mpd_pair* pair = mpd_recv_pair(m_connection)) {
      if (pair->name != nullptr && pair->value != nullptr && std::string_view(pair->name) == "songs") {
        int parsed = -1;
        const auto result =
            std::from_chars(pair->value, pair->value + std::strlen(pair->value), parsed);
        if (result.ec == std::errc() && parsed >= 0) {
          songs = parsed;
        }
      }
      mpd_return_pair(m_connection, pair);
    }
    (void)mpd_response_finish(m_connection);
    if (mpd_connection_get_error(m_connection) != MPD_ERROR_SUCCESS) {
      error = errorMessage();
      (void)mpd_connection_clear_error(m_connection);
      return false;
    }
    return songs >= 0;
#else
    // The playlistlength command arrived in libmpdclient 2.23; on older
    // libraries (Ubuntu 24.04 ships 2.22) count by receiving the
    // playlist metadata instead. Slower, but correct.
    if (!mpd_send_list_playlist_meta(m_connection, name.c_str())) {
      error = errorMessage();
      (void)mpd_connection_clear_error(m_connection);
      return false;
    }
    songs = 0;
    while (mpd_entity* entity = mpd_recv_entity(m_connection)) {
      if (mpd_entity_get_type(entity) == MPD_ENTITY_TYPE_SONG) {
        ++songs;
      }
      mpd_entity_free(entity);
    }
    (void)mpd_response_finish(m_connection);
    if (mpd_connection_get_error(m_connection) != MPD_ERROR_SUCCESS) {
      error = errorMessage();
      (void)mpd_connection_clear_error(m_connection);
      songs = -1;
      return false;
    }
    return true;
#endif
  }

  bool MpdClient::sendIdleSubscriptions(std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    if (mpd_send_idle_mask(m_connection, static_cast<mpd_idle>(MPD_IDLE_STORED_PLAYLIST | MPD_IDLE_OUTPUT))) {
      return true;
    }
    error = errorMessage();
    (void)mpd_connection_clear_error(m_connection);
    return false;
  }

  unsigned MpdClient::recvIdle() {
    if (m_connection == nullptr) {
      return 0;
    }
    const unsigned mask = static_cast<unsigned>(mpd_recv_idle(m_connection, true));
    if (mask == 0) {
      (void)mpd_connection_clear_error(m_connection);
    }
    return mask;
  }

  int MpdClient::socketFd() const {
    return m_connection != nullptr ? mpd_connection_get_fd(m_connection) : -1;
  }

  void MpdClient::interrupt() {
    const int fd = socketFd();
    if (fd >= 0) {
      (void)::shutdown(fd, SHUT_RDWR);
    }
  }

  bool MpdClient::fetchPlayback(PlaybackSnapshot& out, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    const mpd_status* status = mpd_run_status(m_connection);
    if (status == nullptr) {
      error = errorMessage();
      return false;
    }
    out = PlaybackSnapshot{};
    out.connected = true;
    out.mock = false;
    switch (mpd_status_get_state(status)) {
    case MPD_STATE_PLAY:
      out.state = PlayState::Play;
      break;
    case MPD_STATE_PAUSE:
      out.state = PlayState::Pause;
      break;
    case MPD_STATE_STOP:
      out.state = PlayState::Stop;
      break;
    default:
      out.state = PlayState::Unknown;
      break;
    }
    out.elapsedSeconds = static_cast<double>(mpd_status_get_elapsed_ms(status)) / 1000.0;
    out.totalSeconds = static_cast<double>(mpd_status_get_total_time(status));
    out.songPos = static_cast<int>(mpd_status_get_song_pos(status));
    out.songId = static_cast<int>(mpd_status_get_song_id(status));
    out.queueLength = static_cast<int>(mpd_status_get_queue_length(status));
    out.queueVersion = static_cast<int>(mpd_status_get_queue_version(status));
    out.volume = mpd_status_get_volume(status);
    out.repeat = mpd_status_get_repeat(status);
    out.random = mpd_status_get_random(status);
    out.single = static_cast<int>(mpd_status_get_single_state(status));
    out.consume = static_cast<int>(mpd_status_get_consume_state(status));
    if (const mpd_audio_format* format = mpd_status_get_audio_format(status);
        format != nullptr && format->sample_rate > 0) {
      out.audioFormat =
          std::format("{}:{}:{}", format->sample_rate, static_cast<unsigned>(format->bits), static_cast<unsigned>(format->channels));
    }
    out.updatingDb = static_cast<int>(mpd_status_get_update_id(status));
    out.serverHost = m_host;
    out.serverPort = m_port;
    out.serverVersion = serverVersion();
    mpd_status_free(const_cast<mpd_status*>(status));

    if (mpd_song* current = mpd_run_current_song(m_connection)) {
      Track track = trackFromSong(current);
      if (out.totalSeconds <= 0.0) {
        out.totalSeconds = track.durationSeconds;
      }
      out.current = std::move(track);
      mpd_song_free(current);
    } else if (!ensureOk(error)) {
      return false;
    }

    if (!mpd_send_list_queue_meta(m_connection)) {
      error = errorMessage();
      return false;
    }
    out.queue = recvAllSongs(m_connection);
    (void)mpd_response_finish(m_connection);
    if (!ensureOk(error)) {
      return false;
    }
    // list_queue_meta reports positions; keep the server order explicit.
    std::ranges::sort(out.queue, [](const Track& a, const Track& b) { return a.pos < b.pos; });
    out.error.clear();
    return true;
  }

  bool MpdClient::fetchPlaylistTracks(const std::string& name, std::vector<Track>& out, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    if (!mpd_send_list_playlist_meta(m_connection, name.c_str())) {
      error = errorMessage();
      return false;
    }
    out = recvAllSongs(m_connection);
    (void)mpd_response_finish(m_connection);
    return ensureOk(error);
  }

  bool MpdClient::fetchFolderListing(const std::string& path, FolderListing& out, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    if (!mpd_send_list_meta(m_connection, path.c_str())) {
      error = errorMessage();
      return false;
    }
    out = FolderListing{};
    out.path = path;
    while (mpd_entity* entity = mpd_recv_entity(m_connection)) {
      switch (mpd_entity_get_type(entity)) {
      case MPD_ENTITY_TYPE_DIRECTORY: {
        if (const mpd_directory* directory = mpd_entity_get_directory(entity)) {
          if (const char* dirPath = mpd_directory_get_path(directory)) {
            out.subfolders.emplace_back(dirPath);
          }
        }
        break;
      }
      case MPD_ENTITY_TYPE_SONG: {
        if (const mpd_song* song = mpd_entity_get_song(entity)) {
          out.tracks.push_back(trackFromSong(song));
        }
        break;
      }
      default:
        break;
      }
      mpd_entity_free(entity);
    }
    (void)mpd_response_finish(m_connection);
    if (!ensureOk(error)) {
      return false;
    }
    std::ranges::sort(out.subfolders, [](const std::string& a, const std::string& b) {
      return folderDisplayName(a) < folderDisplayName(b);
    });
    std::ranges::sort(out.tracks, [](const Track& a, const Track& b) { return a.uri < b.uri; });
    return true;
  }

  bool MpdClient::fetchFolderTracks(const std::string& path, std::vector<Track>& out, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    // The root folder is the empty path: `search base ""` is rejected by MPD
    // ("Bad URI") and a bare `search` has too few arguments, so list the
    // whole database instead, mirroring fetchLibrary.
    const bool sent = path.empty()
        ? mpd_send_list_all_meta(m_connection, "")
        : mpd_search_db_songs(m_connection, false) &&
              mpd_search_add_base_constraint(m_connection, MPD_OPERATOR_DEFAULT, path.c_str()) &&
              mpd_search_commit(m_connection);
    if (!sent) {
      error = errorMessage();
      return false;
    }
    out = recvAllSongs(m_connection);
    (void)mpd_response_finish(m_connection);
    if (!ensureOk(error)) {
      return false;
    }
    std::ranges::sort(out, [](const Track& a, const Track& b) { return a.uri < b.uri; });
    return true;
  }

  bool MpdClient::fetchEmbeddedArtwork(const std::string& uri, std::vector<std::uint8_t>& out, std::string& error) {
    return fetchPicture(uri, true, out, error);
  }

  bool MpdClient::fetchArtwork(const std::string& uri, std::vector<std::uint8_t>& out, std::string& error) {
    return fetchPicture(uri, false, out, error);
  }

  bool MpdClient::fetchPicture(const std::string& uri, bool embedded, std::vector<std::uint8_t>& out,
                               std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    out.clear();
    constexpr std::size_t kChunk = 65536;
    constexpr std::size_t kMaxArt = 8U * 1024U * 1024U;
    const auto runPicture = embedded ? mpd_run_readpicture : mpd_run_albumart;
    std::vector<std::uint8_t> buffer(kChunk);
    unsigned offset = 0;
    for (;;) {
      const int count = runPicture(m_connection, uri.c_str(), offset, buffer.data(), buffer.size());
      if (count < 0) {
        error = errorMessage();
        // A failure after at least one full chunk (e.g. probing past the
        // exact end of the picture) still leaves a usable image.
        if (!out.empty() && offset > 0) {
          break;
        }
        return false;
      }
      if (count == 0) {
        break;
      }
      out.insert(out.end(), buffer.begin(), buffer.begin() + count);
      offset += static_cast<unsigned>(count);
      if (out.size() > kMaxArt) {
        error = "artwork too large";
        return false;
      }
      if (static_cast<std::size_t>(count) < kChunk) {
        break;
      }
    }
    if (out.empty()) {
      error = embedded ? "no embedded picture" : "MPD returned no artwork";
      return false;
    }
    return true;
  }

  bool MpdClient::togglePause(std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    // Toggling pause is a no-op while stopped (e.g. tracks were added to an
    // empty queue): like other players, Play then starts playback instead.
    const mpd_status* status = mpd_run_status(m_connection);
    if (status == nullptr) {
      error = errorMessage();
      return false;
    }
    const bool stopped = mpd_status_get_state(status) == MPD_STATE_STOP;
    mpd_status_free(const_cast<mpd_status*>(status));
    if (!ensureOk(error)) {
      return false;
    }
    const bool ok = stopped ? mpd_run_play(m_connection) : mpd_run_toggle_pause(m_connection);
    if (ok) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::setPaused(bool paused, std::string& error) {
    if (ensureOk(error) && mpd_run_pause(m_connection, paused)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::stop(std::string& error) {
    if (ensureOk(error) && mpd_run_stop(m_connection)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::setVolume(int volume, std::string& error) {
    const auto clamped = static_cast<unsigned>(std::clamp(volume, 0, 100));
    if (ensureOk(error) && mpd_run_set_volume(m_connection, clamped)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::setRandom(bool random, std::string& error) {
    if (ensureOk(error) && mpd_run_random(m_connection, random)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::setRepeatMode(int mode, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    // Both halves are always attempted (clearing the sticky error
    // between them): short-circuiting on a failed first command
    // would leave the server in a mismatched repeat/single combo
    // that behaves like a different UI mode entirely.
    bool ok = true;
    const auto step = [this, &ok, &error](bool stepOk) {
      if (stepOk) {
        return;
      }
      if (ok) {
        error = errorMessage();
      }
      ok = false;
      (void)mpd_connection_clear_error(m_connection);
    };
    if (mode == 2) {
      step(mpd_run_repeat(m_connection, true));
      step(mpd_run_single_state(m_connection, MPD_SINGLE_ON));
    } else if (mode == 3) {
      step(mpd_run_repeat(m_connection, false));
      step(mpd_run_single_state(m_connection, MPD_SINGLE_ONESHOT));
    } else if (mode == 1) {
      step(mpd_run_single_state(m_connection, MPD_SINGLE_OFF));
      step(mpd_run_repeat(m_connection, true));
    } else {
      step(mpd_run_single_state(m_connection, MPD_SINGLE_OFF));
      step(mpd_run_repeat(m_connection, false));
    }
    return ok;
  }

  std::string MpdClient::serverVersion() const {
    if (m_connection == nullptr) {
      return {};
    }
    const unsigned* version = mpd_connection_get_server_version(m_connection);
    if (version == nullptr) {
      return {};
    }
    return std::format("{}.{}.{}", version[0], version[1], version[2]);
  }

  bool MpdClient::startRescan(std::string& error) {
    if (ensureOk(error) && mpd_run_rescan(m_connection, nullptr) != 0) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::fetchOutputs(std::vector<AudioOutputInfo>& out, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    if (!mpd_send_outputs(m_connection)) {
      error = errorMessage();
      return false;
    }
    out.clear();
    while (mpd_output* output = mpd_recv_output(m_connection)) {
      AudioOutputInfo info;
      info.id = static_cast<int>(mpd_output_get_id(output));
      if (const char* name = mpd_output_get_name(output)) {
        info.name = name;
      }
      if (const char* plugin = mpd_output_get_plugin(output)) {
        info.plugin = plugin;
      }
      info.enabled = mpd_output_get_enabled(output);
      out.push_back(std::move(info));
      mpd_output_free(output);
    }
    (void)mpd_response_finish(m_connection);
    return ensureOk(error);
  }

  bool MpdClient::setOutputEnabled(unsigned id, bool enabled, std::string& error) {
    if (m_connection == nullptr) {
      error = "not connected to MPD";
      return false;
    }
    const bool ok = enabled ? mpd_run_enable_output(m_connection, id) : mpd_run_disable_output(m_connection, id);
    if (ok && ensureOk(error)) {
      return true;
    }
    error = errorMessage();
    // Clear the sticky server error (e.g. permission denied) so the
    // caller can immediately re-fetch authoritative output states.
    (void)mpd_connection_clear_error(m_connection);
    return false;
  }

  bool MpdClient::setConsumeState(int state, std::string& error) {
    if (ensureOk(error) && mpd_run_consume_state(m_connection, static_cast<mpd_consume_state>(state))) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::playNext(std::string& error) {
    if (ensureOk(error) && mpd_run_next(m_connection)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::playPrevious(std::string& error) {
    if (ensureOk(error) && mpd_run_previous(m_connection)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::seekCurrent(double seconds, std::string& error) {
    const auto target = seconds < 0.0 ? 0U : static_cast<unsigned>(seconds);
    if (ensureOk(error) && mpd_run_seek_current(m_connection, target, false)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::playPos(unsigned pos, std::string& error) {
    if (ensureOk(error) && mpd_run_play_pos(m_connection, pos)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::addUri(const std::string& uri, std::string& error) {
    if (ensureOk(error) && mpd_run_add(m_connection, uri.c_str())) {
      return true;
    }
    error = errorMessage();
    // A failed add (e.g. a dead playlist entry) leaves a sticky
    // server error on the connection: without clearing it, every
    // subsequent command short-circuits in ensureOk and a resilient
    // multi-add loop (PlayContext) loses all remaining good tracks.
    if (m_connection != nullptr) {
      (void)mpd_connection_clear_error(m_connection);
    }
    return false;
  }

  bool MpdClient::clearQueue(std::string& error) {
    if (ensureOk(error) && mpd_run_clear(m_connection)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::deletePos(unsigned pos, std::string& error) {
    if (ensureOk(error) && mpd_run_delete(m_connection, pos)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::movePos(unsigned from, unsigned to, std::string& error) {
    if (ensureOk(error) && mpd_run_move(m_connection, from, to)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::loadPlaylist(const std::string& name, std::string& error) {
    if (ensureOk(error) && mpd_run_load(m_connection, name.c_str())) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::addToPlaylist(const std::string& name, const std::string& uri, std::string& error) {
    // playlistadd creates the playlist when it does not exist yet.
    if (ensureOk(error) && mpd_run_playlist_add(m_connection, name.c_str(), uri.c_str())) {
      return true;
    }
    error = errorMessage();
    // Same sticky-error clearing as addUri: one bad URI must not
    // poison the remaining adds of a bulk playlist addition.
    if (m_connection != nullptr) {
      (void)mpd_connection_clear_error(m_connection);
    }
    return false;
  }

  bool MpdClient::deleteFromPlaylist(const std::string& name, unsigned pos, std::string& error) {
    if (ensureOk(error) && mpd_run_playlist_delete(m_connection, name.c_str(), pos)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::moveInPlaylist(const std::string& name, unsigned from, unsigned to, std::string& error) {
    if (ensureOk(error) && mpd_run_playlist_move(m_connection, name.c_str(), from, to)) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::clearPlaylist(const std::string& name, std::string& error) {
    if (ensureOk(error) && mpd_run_playlist_clear(m_connection, name.c_str())) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::deletePlaylist(const std::string& name, std::string& error) {
    if (ensureOk(error) && mpd_run_rm(m_connection, name.c_str())) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::renamePlaylist(const std::string& from, const std::string& to, std::string& error) {
    if (ensureOk(error) && mpd_run_rename(m_connection, from.c_str(), to.c_str())) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::saveQueueAsPlaylist(const std::string& name, int mode, std::string& error) {
    if (!ensureOk(error)) {
      return false;
    }
    // The save modes (create/append/replace) need an MPD 0.24+ server.
    // libmpdclient >= 2.22 sends the mode argument unconditionally,
    // which older servers reject ("wrong number of arguments for
    // save" — Ubuntu 24.04's mpd 0.23), so emulate the modes with
    // pre-0.24 primitives there.
    const unsigned* version = mpd_connection_get_server_version(m_connection);
    const bool saveModesSupported = version != nullptr && (version[0] != 0 || version[1] >= 24);
    if (saveModesSupported) {
      const mpd_queue_save_mode saveMode = mode == 1   ? MPD_QUEUE_SAVE_MODE_APPEND
          : mode == 2                                  ? MPD_QUEUE_SAVE_MODE_REPLACE
                                                       : MPD_QUEUE_SAVE_MODE_CREATE;
      if (mpd_run_save_queue(m_connection, name.c_str(), saveMode)) {
        return true;
      }
      error = errorMessage();
      return false;
    }
    if (mode == 1) {
      // Append: playlistadd creates the playlist when missing.
      PlaybackSnapshot snapshot;
      if (!fetchPlayback(snapshot, error)) {
        return false;
      }
      for (const Track& track : snapshot.queue) {
        if (!mpd_run_playlist_add(m_connection, name.c_str(), track.uri.c_str())) {
          error = errorMessage();
          (void)mpd_connection_clear_error(m_connection);
          return false;
        }
      }
      return true;
    }
    if (mode == 0 && playlistExists(name)) {
      // Create must not clobber an existing playlist (the server
      // enforces this for mode=create on 0.24+; old save overwrites).
      error = std::format("Playlist '{}' already exists", name);
      return false;
    }
    // Create (when absent) and replace both map to the old save,
    // which writes the whole queue as the playlist file.
    if (mpd_run_save(m_connection, name.c_str())) {
      return true;
    }
    error = errorMessage();
    return false;
  }

  bool MpdClient::playlistExists(const std::string& name) {
    if (m_connection == nullptr) {
      return false;
    }
    if (!mpd_send_list_playlists(m_connection)) {
      (void)mpd_connection_clear_error(m_connection);
      return false;
    }
    bool found = false;
    while (mpd_pair* pair = mpd_recv_pair(m_connection)) {
      if (pair->name != nullptr && pair->value != nullptr && std::string_view(pair->name) == "playlist" &&
          name == pair->value) {
        found = true;
      }
      mpd_return_pair(m_connection, pair);
    }
    (void)mpd_response_finish(m_connection);
    return found;
  }

} // namespace mpdplayer
