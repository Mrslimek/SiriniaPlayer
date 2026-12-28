#pragma once

#include "models/models.hpp"

#include <cstdint>
#include <string>
#include <vector>

struct mpd_connection;

namespace mpdplayer {

  // Synchronous libmpdclient wrapper. Every method must be called from the
  // worker thread only; the UI never touches this directly.
  class MpdClient {
  public:
    MpdClient() = default;
    ~MpdClient();
    MpdClient(const MpdClient&) = delete;
    MpdClient& operator=(const MpdClient&) = delete;

    bool connect(const std::string& host, unsigned port, const std::string& password, unsigned timeoutMs,
                 std::string& error);
    void disconnect();
    [[nodiscard]] bool connected() const noexcept { return m_connection != nullptr; }
    [[nodiscard]] bool hasError() const;

    bool fetchLibrary(LibrarySnapshot& out, std::string& error);
    // Targeted stored-playlist metadata for list/sync refreshes:
    // names + Last-Modified + entry counts via `playlistlength`
    // (no per-playlist song downloads). Individual count failures
    // leave trackCount at -1; returns false only when the playlist
    // list itself cannot be read.
    bool fetchPlaylistsMetadata(std::vector<PlaylistInfo>& out, std::string& error);
    bool fetchPlayback(PlaybackSnapshot& out, std::string& error);
    bool fetchPlaylistTracks(const std::string& name, std::vector<Track>& out, std::string& error);
    // One `lsinfo` level: immediate subfolders + songs directly in `path`.
    bool fetchFolderListing(const std::string& path, FolderListing& out, std::string& error);
    // Every song under `path`, recursively (`search base`).
    bool fetchFolderTracks(const std::string& path, std::vector<Track>& out, std::string& error);
    // Embedded picture from inside the file (MPD `readpicture`).
    bool fetchEmbeddedArtwork(const std::string& uri, std::vector<std::uint8_t>& out, std::string& error);
    // External cover file beside the track (MPD `albumart`).
    bool fetchArtwork(const std::string& uri, std::vector<std::uint8_t>& out, std::string& error);

    // Play/pause toggle; from the stopped state this starts playback.
    bool togglePause(std::string& error);
    bool stop(std::string& error);
    // Set paused state explicitly (unlike the toggle).
    bool setPaused(bool paused, std::string& error);
    bool setVolume(int volume, std::string& error);
    bool setRandom(bool random, std::string& error);
    // mode: 0 = off, 1 = repeat queue, 2 = repeat current track,
    // 3 = stop after the current track (single oneshot).
    bool setRepeatMode(int mode, std::string& error);
    bool setConsumeState(int state, std::string& error);
    bool startRescan(std::string& error);
    bool fetchOutputs(std::vector<AudioOutputInfo>& out, std::string& error);
    bool setOutputEnabled(unsigned id, bool enabled, std::string& error);
    [[nodiscard]] std::string serverHost() const { return m_host; }
    [[nodiscard]] unsigned serverPort() const noexcept { return m_port; }
    [[nodiscard]] std::string serverVersion() const;
    bool playNext(std::string& error);
    bool playPrevious(std::string& error);
    bool seekCurrent(double seconds, std::string& error);
    bool playPos(unsigned pos, std::string& error);
    bool addUri(const std::string& uri, std::string& error);
    bool clearQueue(std::string& error);
    bool deletePos(unsigned pos, std::string& error);
    bool movePos(unsigned from, unsigned to, std::string& error);
    bool loadPlaylist(const std::string& name, std::string& error);
    // Stored-playlist management (server-side, shared across clients).
    // Positions are indexes within the playlist itself.
    bool addToPlaylist(const std::string& name, const std::string& uri, std::string& error);
    bool deleteFromPlaylist(const std::string& name, unsigned pos, std::string& error);
    bool moveInPlaylist(const std::string& name, unsigned from, unsigned to, std::string& error);
    bool clearPlaylist(const std::string& name, std::string& error);
    bool deletePlaylist(const std::string& name, std::string& error);
    bool renamePlaylist(const std::string& from, const std::string& to, std::string& error);
    // mode: 0 = create (fail if exists), 1 = append queue, 2 = replace contents.
    bool saveQueueAsPlaylist(const std::string& name, int mode, std::string& error);
    [[nodiscard]] bool playlistExists(const std::string& name);

    // Idle subscription (dedicated connection, worker idle thread):
    // block in recvIdle() until a stored playlist or an audio
    // output changes.
    bool sendIdleSubscriptions(std::string& error);
    // Event mask, or 0 on error/interrupt. Blocks until MPD answers.
    [[nodiscard]] unsigned recvIdle();
    [[nodiscard]] int socketFd() const;
    // Wake a recv blocked on this connection (worker stop): shutdown
    // makes the pending read fail immediately instead of hanging join.
    void interrupt();

  private:
    [[nodiscard]] std::string errorMessage() const;
    bool ensureOk(std::string& error);
    bool fetchPlaylistLength(const std::string& name, int& songs, std::string& error);
    bool fetchPicture(const std::string& uri, bool embedded, std::vector<std::uint8_t>& out, std::string& error);

    mpd_connection* m_connection = nullptr;
    std::string m_host;
    unsigned m_port = 0;
  };

} // namespace mpdplayer
