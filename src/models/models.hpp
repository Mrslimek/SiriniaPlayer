#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpdplayer {

  struct Track {
    std::string uri;
    std::string realUri;
    std::string title;
    std::string artist;
    std::string albumArtist;
    std::string album;
    std::string genre;
    std::string composer;
    std::string date;
    int trackNumber = 0;
    int discNumber = 0;
    double durationSeconds = 0.0;
    int pos = -1;
    int id = -1;
    // Playlist entries only: the URI is not in the server's library
    // (file replaced/deleted since the playlist was made). Set by
    // markMissingPlaylistTracks; never set for stream URIs.
    bool missing = false;
    // The backend knows lyrics for this track (embedded tag and/or
    // sidecar .lrc). Set at scan/index time; text is fetched on demand.
    bool hasLyrics = false;

    // Track-artist-preferred name for rows/columns/bar/MPRIS (bug #7):
    // the credited track artist when present, album artist only as
    // fallback. Album grouping must NOT use this (see below).
    [[nodiscard]] std::string displayArtist() const { return !artist.empty() ? artist : albumArtist; }
    // Album-artist-preferred name for album grouping and the Artists
    // list, so compilations stay one album under the album artist.
    [[nodiscard]] std::string groupingArtist() const { return !albumArtist.empty() ? albumArtist : artist; }
    [[nodiscard]] std::string displayTitle() const { return !title.empty() ? title : uri; }
  };

  struct Album {
    std::string key;
    std::string title;
    std::string artist;
    int year = 0;
    std::string firstUri;
    std::vector<Track> tracks;
  };

  struct ArtistInfo {
    std::string name;
    std::size_t albumCount = 0;
    std::size_t trackCount = 0;
  };

  struct PlaylistInfo {
    std::string name;
    std::string lastModified; // ISO-8601 from listplaylists, may be empty
    int trackCount = -1; // entries in the playlist; -1 = unknown
  };

  // One column of the Tracks details view (Luciole-style list columns).
  // Width 0 means flexible (absorbs leftover width).
  struct TrackColumnDef {
    std::string id;
    float width = 0.0F;
  };

  // Per-page sort choice: empty field = library (MPD) order.
  struct SortSpec {
    std::string field;
    bool descending = false;
  };

  [[nodiscard]] const char* trackColumnTitle(const std::string& id);
  [[nodiscard]] std::vector<TrackColumnDef> defaultTrackColumns();

  struct AudioOutputInfo {
    int id = -1;
    std::string name;
    std::string plugin;
    bool enabled = false;
  };

  // One directory level as reported by MPD `lsinfo`: immediate subfolders
  // (full MPD-relative paths) and the songs directly inside the folder.
  struct FolderListing {
    std::string path;
    std::vector<std::string> subfolders;
    std::vector<Track> tracks;
  };

  enum class PlayState : std::uint8_t { Stop, Play, Pause, Unknown };

  struct PlaybackSnapshot {
    bool connected = false;
    bool mock = false;
    std::string error;
    PlayState state = PlayState::Stop;
    double elapsedSeconds = 0.0;
    double totalSeconds = 0.0;
    int songPos = -1;
    int songId = -1;
    int queueLength = 0;
    int queueVersion = -1;
    int volume = -1; // 0-100, or -1 when the server has no mixer
    bool repeat = false;
    bool random = false;
    int single = 0; // MPD single state: 0 off, 1 on (repeat current), 2 oneshot
    int consume = 0; // MPD consume state: 0 off, 1 on, 2 oneshot
    std::string audioFormat; // raw "rate:bits:channels", empty when unknown
    int updatingDb = 0; // nonzero while a database update/rescan job runs
    std::string serverHost;
    unsigned serverPort = 0;
    std::string serverVersion;
    std::optional<Track> current;
    std::vector<Track> queue;
  };

  // One lyrics line; timeSeconds < 0 means untimed (unsynced text).
  struct LyricLine {
    double timeSeconds = -1.0;
    std::string text;
  };

  // UI repeat mode derived from a server snapshot: 0 = off,
  // 1 = repeat queue, 2 = repeat current track, 3 = stop after the
  // current track. MPD combines the orthogonal `repeat` flag with the
  // `single` state (0 off, 1 on, 2 oneshot): single on/oneshot makes
  // playback stop after the song unless repeat is also on, in which
  // case the song repeats (oneshot then never expires). Other clients
  // can leave any combination behind, so both flags decide the mode.
  [[nodiscard]] int repeatModeOf(const PlaybackSnapshot& playback);

  struct LibrarySnapshot {
    bool connected = false;
    bool mock = false;
    std::string error;
    std::vector<Album> albums;
    std::vector<Track> allTracks;
    std::vector<PlaylistInfo> playlists;
  };

  struct WorkerUpdate {
    enum class Kind : std::uint8_t {
      Library,
      Playback,
      Artwork,
      PlaylistTracks,
      PlaylistMetadata,
      PlaylistOperation,
      FolderListingUpdate,
      OutputsUpdate,
      ConnectionResult,
      ConnectionProbeResult,
      Lyrics,
    };
    Kind kind = Kind::Playback;
    LibrarySnapshot library;
    PlaybackSnapshot playback;
    std::string artKey;
    std::string artPath;
    bool artOk = false;
    std::string playlistName;
    std::vector<Track> playlistTracks;
    FolderListing folder;
    bool folderOk = true;
    std::string folderError;
    std::vector<AudioOutputInfo> outputs;
    bool outputsOk = true;
    // ConnectionResult: outcome of a Reconnect job (setup dialog).
    // ConnectionProbeResult: outcome of a ProbeEndpoint job (Settings
    // health check); the live connection is untouched either way.
    bool connectionOk = false;
    std::string connectionError;
    std::string connectionHost;
    unsigned connectionPort = 0;
    std::string connectionVersion;
    // Lyrics: outcome of a fetchLyrics request for lyricsUri.
    std::string lyricsUri;
    bool lyricsOk = false;
    std::vector<LyricLine> lyricsLines;
    // PlaylistMetadata: targeted stored-playlist list (names,
    // Last-Modified, counts). playlistEvent is true when the update
    // was triggered by an MPD idle stored_playlist event (contents
    // may have changed even when the metadata signature did not,
    // e.g. a same-second reorder).
    std::vector<PlaylistInfo> playlistInfos;
    bool playlistEvent = false;
    // PlaylistOperation: outcome of a stored-playlist mutation job.
    bool operationOk = false;
    std::string operationLabel;
    std::string operationPlaylist;
    std::string operationError;
  };

  // Flag playlist entries whose URI is absent from the library
  // (the database is the server's view of existing files, local or
  // remote). Stream URIs (`://`) are exempt. An empty library means
  // "unknown" — nothing is flagged.
  void markMissingPlaylistTracks(std::vector<Track>& playlistTracks, const std::vector<Track>& libraryTracks);

  [[nodiscard]] std::string albumKeyForTrack(const Track& track);
  [[nodiscard]] std::vector<Album> groupTracksIntoAlbums(const std::vector<Track>& tracks);
  // The Artists list is album-based (one entry per album artist), so
  // collaboration credit strings ("Jay-Z & Beyoncé") don't become
  // separate list entries. Artist *collections* additionally match
  // track-level credits via trackCreditsArtist below, so guest spots
  // still appear on the credited artist's page.
  [[nodiscard]] std::vector<ArtistInfo> summarizeArtists(const std::vector<Album>& albums);
  // True when `name` is one of the track's credited artists: either
  // credit field (artist / album artist), split on collaboration
  // separators ("&", "feat.", ",") so collab tracks count for each
  // credited primary artist.
  [[nodiscard]] bool trackCreditsArtist(const Track& track, const std::string& name);
  [[nodiscard]] std::string formatTime(double seconds);
  [[nodiscard]] int parseLeadingInt(const std::string& text);
  [[nodiscard]] int parseYear(const std::string& text);
  [[nodiscard]] std::string artCacheFileName(const std::string& key);
  // Folder path helpers over MPD-relative URIs ("" is the music root).
  [[nodiscard]] std::string folderPathOfUri(const std::string& uri);
  [[nodiscard]] std::string folderDisplayName(const std::string& folderPath);
  [[nodiscard]] std::string parentFolderPath(const std::string& folderPath);
  [[nodiscard]] bool uriUnderFolder(const std::string& uri, const std::string& folderPath);
  [[nodiscard]] std::size_t countTracksUnderFolder(const std::vector<Track>& tracks, const std::string& folderPath);
// Track search match (bug #7): title, track artist, album artist
// and album name — either credit must find the track (display
// prefers the track artist, but the album artist stays searchable).
[[nodiscard]] bool trackMatchesQuery(const Track& track, std::string_view query);
// Case-insensitive substring search over UTF-8 text (ASCII + Cyrillic folding).
[[nodiscard]] bool containsSearchText(std::string_view haystack, std::string_view needle);
// Byte range [begin, end) of the first match, for highlighting.
[[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>> findSearchMatch(std::string_view haystack,
                                                                                  std::string_view needle);

  // Sorting helpers (pure; used by the application filter pipeline).
  [[nodiscard]] int ciCompare(std::string_view a, std::string_view b);
  [[nodiscard]] bool sortLess(int cmp, bool descending);
  void sortTrackList(std::vector<Track>& tracks, const SortSpec& spec);
  void sortAlbumPtrs(std::vector<const Album*>& albums, const SortSpec& spec);
  void sortArtistList(std::vector<ArtistInfo>& artists, const SortSpec& spec);
  void sortPlaylistList(std::vector<PlaylistInfo>& playlists, const SortSpec& spec);

} // namespace mpdplayer
