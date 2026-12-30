#include "backend/local_backend.hpp"

#include "backend/mpd/mpd_endpoint.hpp"
#include "core/deferred_call.h"
#include "core/log.h"

#include <taglib/attachedpictureframe.h>
#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/flacfile.h>
#include <taglib/flacpicture.h>
#include <taglib/id3v2tag.h>
#include <taglib/mp4coverart.h>
#include <taglib/mp4item.h>
#include <taglib/mp4tag.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>
#include <taglib/unsynchronizedlyricsframe.h>
#include <taglib/xiphcomment.h>

#include <nlohmann/json.hpp>

#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>
#include <utility>

namespace mpdplayer {

  namespace {

    constexpr Logger kLog("local-backend");

    // TagLib 2 prints parse warnings (e.g. discarded TDAT frames in
    // ID3v2.4 files) straight to stderr with no opt-out API. Silence
    // fd 2 for the duration of TagLib parsing on this thread; the
    // logger's file sink is unaffected.
    struct StderrSilencer {
      int savedFd = -1;
      StderrSilencer() {
        savedFd = ::dup(STDERR_FILENO);
        if (savedFd >= 0) {
          const int devnull = ::open("/dev/null", O_WRONLY);
          if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
          }
        }
      }
      ~StderrSilencer() { restore(); }
      void restore() {
        if (savedFd >= 0) {
          ::dup2(savedFd, STDERR_FILENO);
          ::close(savedFd);
          savedFd = -1;
        }
      }
      StderrSilencer(const StderrSilencer&) = delete;
      StderrSilencer& operator=(const StderrSilencer&) = delete;
    };

    std::string envOrEmpty(const char* name) {
      const char* value = std::getenv(name);
      return value != nullptr ? value : "";
    }

    std::filesystem::path defaultMusicDir() {
      const std::string home = envOrEmpty("HOME");
      return home.empty() ? std::filesystem::path("Music") : std::filesystem::path(home) / "Music";
    }

    // The BackendConfig endpoint for this backend is the music folder
    // path; empty means the default ~/Music. "~/" is expanded.
    std::string normalizeMusicDir(const std::string& input) {
      std::string dir = trimField(input);
      if (dir.empty()) {
        return defaultMusicDir().string();
      }
      if (dir == "~") {
        dir = envOrEmpty("HOME");
      } else if (dir.starts_with("~/")) {
        dir = envOrEmpty("HOME") + dir.substr(1);
      }
      return dir;
    }

    std::filesystem::path playlistsDirPath() {
      std::filesystem::path base;
      const std::string dataHome = envOrEmpty("XDG_DATA_HOME");
      if (!dataHome.empty()) {
        base = std::filesystem::path(dataHome);
      } else if (!envOrEmpty("HOME").empty()) {
        base = std::filesystem::path(envOrEmpty("HOME")) / ".local" / "share";
      } else {
        base = std::filesystem::path(".local") / "share";
      }
      return base / "sirinia" / "playlists";
    }

    std::string lowerExtension(const std::filesystem::path& path) {
      std::string ext = path.extension().string();
      std::transform(ext.begin(), ext.end(), ext.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return ext;
    }

    bool isAudioFile(const std::filesystem::path& path) {
      static constexpr const char* kExtensions[] = {".mp3",  ".flac", ".ogg",  ".oga", ".opus", ".m4a", ".mp4",
                                                    ".aac",  ".wav",  ".wave", ".wma", ".ape",  ".wv",  ".mpc",
                                                    ".aif",  ".aiff", ".dsf",  ".mka"};
      const std::string ext = lowerExtension(path);
      return std::ranges::any_of(kExtensions, [&ext](const char* known) { return ext == known; });
    }

    // Replace invalid UTF-8 sequences with U+FFFD. TagLib strings are
    // converted with to8Bit(true) below, but filesystem bytes (title
    // fallback from file names) can still be arbitrary encodings;
    // Pango must never receive invalid UTF-8.
    std::string sanitizeUtf8(const std::string& input) {
      std::string out;
      out.reserve(input.size());
      std::size_t i = 0;
      while (i < input.size()) {
        const unsigned char lead = static_cast<unsigned char>(input[i]);
        std::size_t length = 0;
        if (lead < 0x80) {
          out.push_back(input[i]);
          ++i;
          continue;
        }
        if ((lead & 0xE0) == 0xC0 && lead >= 0xC2) {
          length = 2;
        } else if ((lead & 0xF0) == 0xE0) {
          length = 3;
        } else if ((lead & 0xF8) == 0xF0 && lead <= 0xF4) {
          length = 4;
        }
        bool valid = length > 0 && i + length <= input.size();
        if (valid) {
          for (std::size_t j = 1; j < length; ++j) {
            const unsigned char cont = static_cast<unsigned char>(input[i + j]);
            if ((cont & 0xC0) != 0x80) {
              valid = false;
              break;
            }
          }
        }
        if (valid) {
          out.append(input, i, length);
          i += length;
        } else {
          out.append("\uFFFD");
          ++i;
        }
      }
      return out;
    }

    std::vector<std::filesystem::path> sidecarLrcCandidates(const std::filesystem::path& file) {
      std::filesystem::path stem = file;
      stem.replace_extension(".lrc");
      return {stem, std::filesystem::path(file.string() + ".lrc")};
    }

    bool sidecarLrcExists(const std::filesystem::path& file) {
      std::error_code ec;
      for (const auto& candidate : sidecarLrcCandidates(file)) {
        if (std::filesystem::is_regular_file(candidate, ec)) {
          return true;
        }
        ec.clear();
      }
      return false;
    }

    std::string readWholeFile(const std::filesystem::path& path) {
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        return {};
      }
      std::ostringstream buffer;
      buffer << in.rdbuf();
      return buffer.str();
    }

    std::string sanitizeOneLine(std::string_view text) {
      std::string out{text};
      std::ranges::replace(out, '\n', ' ');
      std::ranges::replace(out, '\r', ' ');
      return out;
    }

    // Embedded lyrics across formats: ID3v2 USLT frames, Vorbis
    // comment LYRICS field, MP4 ©lyr item, generic PropertyMap.
    std::string embeddedLyricsText(const TagLib::FileRef& ref) {
      const StderrSilencer silence;
      if (ref.isNull() || ref.file() == nullptr || ref.file()->tag() == nullptr) {
        return {};
      }
      TagLib::Tag* tag = ref.file()->tag();
      if (auto* id3 = dynamic_cast<TagLib::ID3v2::Tag*>(tag)) {
        for (TagLib::ID3v2::Frame* frame : id3->frameList("USLT")) {
          if (auto* uslt = dynamic_cast<TagLib::ID3v2::UnsynchronizedLyricsFrame*>(frame)) {
            std::string text = uslt->text().to8Bit(true);
            if (!text.empty()) {
              return text;
            }
          }
        }
      }
      if (auto* xiph = dynamic_cast<TagLib::Ogg::XiphComment*>(tag)) {
        const auto& map = xiph->fieldListMap();
        for (auto it = map.begin(); it != map.end(); ++it) {
          if (it->first.upper() == TagLib::String("LYRICS") && !it->second.isEmpty()) {
            return it->second.front().to8Bit(true);
          }
        }
      }
      if (auto* mp4 = dynamic_cast<TagLib::MP4::Tag*>(tag)) {
        for (const auto& [key, item] : mp4->itemMap()) {
          if (key.to8Bit(true) == "\xC2\xA9lyr") {
            const TagLib::StringList list = item.toStringList();
            if (!list.isEmpty()) {
              return list.front().to8Bit(true);
            }
          }
        }
      }
      const TagLib::PropertyMap props = tag->properties();
      const auto it = props.find("LYRICS");
      return (it != props.end() && !it->second.isEmpty()) ? it->second.front().to8Bit(true) : std::string{};
    }

    std::vector<std::uint8_t> byteVectorToBytes(const TagLib::ByteVector& data) {
      return {data.begin(), data.end()};
    }

    // Embedded cover: FLAC/Vorbis Picture block, ID3v2 APIC, MP4 covr.
    std::vector<std::uint8_t> extractEmbeddedCover(const std::filesystem::path& file) {
      const StderrSilencer silence;
      const TagLib::FileRef ref(file.c_str());
      if (ref.isNull() || ref.file() == nullptr || ref.file()->tag() == nullptr) {
        return {};
      }
      TagLib::Tag* tag = ref.file()->tag();
      // FLAC files report a TagUnion from tag(); pictures live on the
      // FLAC::File itself in TagLib 2.
      if (auto* flacFile = dynamic_cast<TagLib::FLAC::File*>(ref.file())) {
        const TagLib::List<TagLib::FLAC::Picture*> pictures = flacFile->pictureList();
        TagLib::FLAC::Picture* chosen = nullptr;
        for (TagLib::FLAC::Picture* picture : pictures) {
          if (static_cast<int>(picture->type()) == 3) { // front cover
            chosen = picture;
            break;
          }
          if (chosen == nullptr) {
            chosen = picture;
          }
        }
        if (chosen != nullptr) {
          return byteVectorToBytes(chosen->data());
        }
      }
      if (auto* xiph = dynamic_cast<TagLib::Ogg::XiphComment*>(tag)) {
        const TagLib::List<TagLib::FLAC::Picture*> pictures = xiph->pictureList();
        TagLib::FLAC::Picture* chosen = nullptr;
        for (TagLib::FLAC::Picture* picture : pictures) {
          if (static_cast<int>(picture->type()) == 3) { // front cover
            chosen = picture;
            break;
          }
          if (chosen == nullptr) {
            chosen = picture;
          }
        }
        if (chosen != nullptr) {
          return byteVectorToBytes(chosen->data());
        }
      }
      if (auto* id3 = dynamic_cast<TagLib::ID3v2::Tag*>(tag)) {
        for (TagLib::ID3v2::Frame* frame : id3->frameList("APIC")) {
          if (auto* apic = dynamic_cast<TagLib::ID3v2::AttachedPictureFrame*>(frame)) {
            std::vector<std::uint8_t> bytes = byteVectorToBytes(apic->picture());
            if (!bytes.empty()) {
              return bytes;
            }
          }
        }
      }
      if (auto* mp4 = dynamic_cast<TagLib::MP4::Tag*>(tag)) {
        for (const auto& [key, item] : mp4->itemMap()) {
          if (key.to8Bit(true) == "covr") {
            const TagLib::MP4::CoverArtList covers = item.toCoverArtList();
            if (!covers.isEmpty()) {
              return byteVectorToBytes(covers.front().data());
            }
          }
        }
      }
      return {};
    }

    // Parse [mm:ss.xx] lines; returns timed lines sorted by time, or
    // empty when the text carries no usable timestamps.
    std::vector<LyricLine> parseLrc(const std::string& text) {
      std::vector<LyricLine> lines;
      double offsetSeconds = 0.0;
      const std::string clean = sanitizeUtf8(text);
      std::istringstream input(clean);
      std::string line;
      while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        if (line.starts_with("[offset:")) {
          const std::size_t close = line.find(']');
          if (close != std::string::npos) {
            try {
              offsetSeconds = std::stod(line.substr(8, close - 8)) / 1000.0;
            } catch (const std::exception&) {
            }
          }
          continue;
        }
        if (!line.starts_with('[')) {
          continue;
        }
        const std::size_t close = line.find(']');
        if (close == std::string::npos) {
          continue;
        }
        const std::string stamp = line.substr(1, close - 1);
        const std::size_t colon = stamp.find(':');
        if (colon == std::string::npos || colon == 0) {
          continue;
        }
        const std::string minutes = stamp.substr(0, colon);
        const bool minutesOk = std::ranges::all_of(minutes, [](unsigned char c) { return std::isdigit(c) != 0; });
        if (!minutesOk) {
          continue;
        }
        double seconds = 0.0;
        try {
          std::size_t used = 0;
          seconds = std::stod(stamp.substr(colon + 1), &used);
          if (used != stamp.size() - colon - 1) {
            continue;
          }
        } catch (const std::exception&) {
          continue;
        }
        const double at = std::stoi(minutes) * 60.0 + seconds + offsetSeconds;
        lines.push_back(LyricLine{.timeSeconds = std::max(0.0, at), .text = line.substr(close + 1)});
      }
      std::ranges::sort(lines, [](const LyricLine& a, const LyricLine& b) { return a.timeSeconds < b.timeSeconds; });
      return lines;
    }

    std::vector<LyricLine> splitPlainLines(const std::string& text) {
      std::vector<LyricLine> lines;
      const std::string clean = sanitizeUtf8(text);
      std::istringstream input(clean);
      std::string line;
      while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        lines.push_back(LyricLine{.timeSeconds = -1.0, .text = line});
      }
      while (!lines.empty() && lines.front().text.empty()) {
        lines.erase(lines.begin());
      }
      while (!lines.empty() && lines.back().text.empty()) {
        lines.pop_back();
      }
      return lines;
    }

    std::string formatIsoUtc(const std::filesystem::file_time_type& when) {
      try {
        const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            when - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
        const std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
        char buffer[32];
        if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&tt)) != 0) {
          return buffer;
        }
      } catch (const std::exception&) {
      }
      return {};
    }

  } // namespace

  bool LocalBackend::isPlaylistMutation(JobKind kind) {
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

  const char* LocalBackend::playlistOperationLabel(JobKind kind) {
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

  LocalBackend::LocalBackend() = default;

  LocalBackend::~LocalBackend() { stop(); }

  void LocalBackend::setUpdateCallback(UpdateCallback callback) { m_onUpdate = std::move(callback); }

  BackendCapabilities LocalBackend::capabilities() const {
    return BackendCapabilities{.playlists = true,
                               .outputs = false,
                               .folders = true,
                               .rescan = true,
                               .artwork = true,
                               .lyrics = true,
                               .albums = true,
                               .artists = true,
                               .tracks = true,
                               .search = true};
  }

  void LocalBackend::configureBackend(BackendConfig config) {
    setConfiguredMusicDir(normalizeMusicDir(config.endpoint));
  }

  void LocalBackend::requestReconnect(BackendConfig config) {
    enqueue(Job{.kind = JobKind::Reconnect, .uri = normalizeMusicDir(config.endpoint)});
  }

  void LocalBackend::probeEndpoint(BackendConfig config) {
    enqueue(Job{.kind = JobKind::ProbeEndpoint, .uri = normalizeMusicDir(config.endpoint)});
  }

  void LocalBackend::start() {
    if (m_running.load()) {
      return;
    }
    m_running.store(true);
    m_thread = std::thread([this] { threadLoop(); });
  }

  void LocalBackend::stop() {
    {
      std::scoped_lock lock(m_queueMutex);
      m_running.store(false);
      // Drop queued work (e.g. repeated rescans) instead of draining
      // it all before the join returns.
      m_jobs.clear();
    }
    m_queueCv.notify_all();
    if (m_thread.joinable()) {
      m_thread.join();
    }
    stopEngine();
  }

  void LocalBackend::enqueue(Job job) {
    {
      std::scoped_lock lock(m_queueMutex);
      if (!m_running.load()) {
        return;
      }
      m_jobs.push_back(std::move(job));
    }
    m_queueCv.notify_one();
  }

  void LocalBackend::requestLoad() { enqueue(Job{.kind = JobKind::Load}); }

  void LocalBackend::requestRefresh() {
    if (m_refreshQueued.exchange(true)) {
      return;
    }
    enqueue(Job{.kind = JobKind::Refresh});
  }

  void LocalBackend::requestPlaylistSync(bool eventTriggered) {
    if (eventTriggered) {
      enqueue(Job{.kind = JobKind::SyncPlaylists, .a = 1});
      return;
    }
    if (m_playlistSyncQueued.exchange(true)) {
      return;
    }
    enqueue(Job{.kind = JobKind::SyncPlaylists, .a = 0});
  }

  void LocalBackend::togglePause() { enqueue(Job{.kind = JobKind::Toggle}); }
  void LocalBackend::stopPlayback() { enqueue(Job{.kind = JobKind::Stop}); }
  void LocalBackend::setVolume(int volume) { enqueue(Job{.kind = JobKind::SetVolume, .a = volume}); }
  void LocalBackend::setShuffle(bool shuffle) { enqueue(Job{.kind = JobKind::SetRandom, .a = shuffle ? 1 : 0}); }
  void LocalBackend::setRepeatMode(int mode) { enqueue(Job{.kind = JobKind::SetRepeatMode, .a = mode}); }
  void LocalBackend::setConsume(bool consume) { enqueue(Job{.kind = JobKind::SetConsume, .a = consume ? 1 : 0}); }
  void LocalBackend::startRescan() { enqueue(Job{.kind = JobKind::StartRescan}); }
  void LocalBackend::loadOutputs() { enqueue(Job{.kind = JobKind::LoadOutputs}); }
  void LocalBackend::setOutputEnabled(int id, bool enabled) {
    enqueue(Job{.kind = JobKind::SetOutputEnabled, .a = id, .b = enabled ? 1 : 0});
  }
  void LocalBackend::playNext() { enqueue(Job{.kind = JobKind::Next}); }
  void LocalBackend::playPrevious() { enqueue(Job{.kind = JobKind::Previous}); }
  void LocalBackend::seekCurrent(double seconds) { enqueue(Job{.kind = JobKind::Seek, .seekSeconds = seconds}); }
  void LocalBackend::playQueuePos(int pos) { enqueue(Job{.kind = JobKind::PlayPos, .a = pos}); }
  void LocalBackend::deleteQueuePos(int pos) { enqueue(Job{.kind = JobKind::DeletePos, .a = pos}); }
  void LocalBackend::moveQueuePos(int from, int to) { enqueue(Job{.kind = JobKind::MovePos, .a = from, .b = to}); }
  void LocalBackend::clearQueue() { enqueue(Job{.kind = JobKind::Clear}); }
  void LocalBackend::playContext(std::vector<std::string> uris, int startIndex) {
    enqueue(Job{.kind = JobKind::PlayContext, .uris = std::move(uris), .a = startIndex});
  }
  void LocalBackend::addToQueue(std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::AddToQueue, .uris = std::move(uris)});
  }
  void LocalBackend::addPlaylistToQueue(const std::string& name) {
    enqueue(Job{.kind = JobKind::AddPlaylist, .name = name});
  }
  void LocalBackend::addFolderToQueue(const std::string& path) {
    enqueue(Job{.kind = JobKind::AddFolder, .uri = path});
  }
  void LocalBackend::insertQueueAt(int pos, std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::InsertAt, .uris = std::move(uris), .a = pos});
  }
  void LocalBackend::replaceQueueNoPlay(std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::ReplaceNoPlay, .uris = std::move(uris)});
  }
  void LocalBackend::playPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::PlayPlaylist, .name = name}); }
  void LocalBackend::playFolder(const std::string& path, const std::string& startUri) {
    enqueue(Job{.kind = JobKind::PlayFolder, .uri = path, .name = startUri});
  }
  void LocalBackend::createPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::CreatePlaylist, .name = name}); }
  void LocalBackend::deletePlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::DeletePlaylist, .name = name}); }
  void LocalBackend::renamePlaylist(const std::string& from, const std::string& to) {
    enqueue(Job{.kind = JobKind::RenamePlaylist, .uri = from, .name = to});
  }
  void LocalBackend::addTracksToPlaylist(const std::string& name, std::vector<std::string> uris) {
    enqueue(Job{.kind = JobKind::AddTracksToPlaylist, .name = name, .uris = std::move(uris)});
  }
  void LocalBackend::addFolderToPlaylist(const std::string& name, const std::string& path) {
    enqueue(Job{.kind = JobKind::AddFolderToPlaylist, .uri = path, .name = name});
  }
  void LocalBackend::removePlaylistTracks(const std::string& name, std::vector<int> positions) {
    enqueue(Job{.kind = JobKind::RemovePlaylistTracks, .name = name, .positions = std::move(positions)});
  }
  void LocalBackend::movePlaylistTrack(const std::string& name, int from, int to) {
    enqueue(Job{.kind = JobKind::MovePlaylistTrack, .name = name, .a = from, .b = to});
  }
  void LocalBackend::clearPlaylist(const std::string& name) { enqueue(Job{.kind = JobKind::ClearPlaylist, .name = name}); }
  void LocalBackend::saveQueueAsPlaylist(const std::string& name, int mode) {
    enqueue(Job{.kind = JobKind::SaveQueueAsPlaylist, .name = name, .a = mode});
  }
  void LocalBackend::loadPlaylistTracks(const std::string& name) {
    enqueue(Job{.kind = JobKind::LoadPlaylistTracks, .name = name});
  }
  void LocalBackend::loadFolder(const std::string& path) { enqueue(Job{.kind = JobKind::LoadFolder, .uri = path}); }
  void LocalBackend::fetchArtwork(const std::string& key, const std::string& uri, const std::string& realUri,
                                  const std::filesystem::path& cachePath) {
    enqueue(Job{.kind = JobKind::FetchArtwork, .uri = uri, .realUri = realUri, .key = key, .path = cachePath});
  }
  void LocalBackend::fetchLyrics(const Track& track) {
    enqueue(Job{.kind = JobKind::FetchLyrics, .uri = track.uri, .realUri = track.realUri});
  }

  void LocalBackend::threadLoop() {
    for (;;) {
      {
        std::unique_lock lock(m_queueMutex);
        m_queueCv.wait_for(lock, std::chrono::milliseconds(100),
                           [this] { return !m_running.load() || !m_jobs.empty(); });
      }
      drainEngineEvents();
      Job job;
      bool haveJob = false;
      {
        std::scoped_lock lock(m_queueMutex);
        if (!m_jobs.empty()) {
          job = std::move(m_jobs.front());
          m_jobs.pop_front();
          haveJob = true;
        }
      }
      if (!haveJob) {
        if (!m_running.load()) {
          return;
        }
        continue;
      }
      if (job.kind == JobKind::Refresh) {
        m_refreshQueued.store(false);
      }
      if (job.kind == JobKind::SyncPlaylists) {
        m_playlistSyncQueued.store(false);
      }
      execute(job);
      if (!m_running.load()) {
        std::scoped_lock lock(m_queueMutex);
        if (m_jobs.empty()) {
          return;
        }
      }
    }
  }

  void LocalBackend::post(WorkerUpdate update) {
    auto callback = m_onUpdate;
    if (!callback) {
      return;
    }
    DeferredCall::callLater([callback = std::move(callback), update = std::move(update)]() mutable {
      callback(std::move(update));
    });
  }

  void LocalBackend::postLibrary() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Library;
    LibrarySnapshot snapshot;
    if (buildLibrary(snapshot)) {
      update.library = std::move(snapshot);
    }
    post(std::move(update));
  }

  void LocalBackend::postPlayback() {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Playback;
    PlaybackSnapshot snapshot;
    if (buildPlayback(snapshot)) {
      update.playback = std::move(snapshot);
    }
    post(std::move(update));
  }

  void LocalBackend::postPlaylistMetadata(std::vector<PlaylistInfo> infos, bool eventTriggered) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::PlaylistMetadata;
    update.playlistInfos = std::move(infos);
    update.playlistEvent = eventTriggered;
    post(std::move(update));
  }

  void LocalBackend::postPlaylistOperation(const Job& job, bool ok, const std::string& error) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::PlaylistOperation;
    update.operationOk = ok;
    update.operationLabel = playlistOperationLabel(job.kind);
    update.operationPlaylist = job.kind == JobKind::RenamePlaylist ? job.uri : job.name;
    update.operationError = ok ? std::string{} : (error.empty() ? std::string{"MPD command failed"} : error);
    post(std::move(update));
  }

  std::string LocalBackend::configuredMusicDir() const {
    std::scoped_lock lock(m_configMutex);
    return m_musicDirInput;
  }

  void LocalBackend::setConfiguredMusicDir(std::string dir) {
    std::scoped_lock lock(m_configMutex);
    m_musicDirInput = std::move(dir);
  }

  void LocalBackend::scanLibrary() {
    StderrSilencer silence;
    const std::filesystem::path root(configuredMusicDir());
    m_tracks.clear();
    m_albums.clear();
    m_connected = false;
    m_error.clear();
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) {
      m_error = "Music folder not found: " + root.string();
      m_ready = true;
      refreshPlaylistInfos();
      return;
    }
    std::vector<std::filesystem::path> files;
    for (auto it = std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
      if (it->is_regular_file(ec)) {
        ec.clear();
        if (isAudioFile(it->path())) {
          files.push_back(it->path());
        }
      }
    }
    std::ranges::sort(files, [](const std::filesystem::path& a, const std::filesystem::path& b) {
      return a.generic_string() < b.generic_string();
    });
    std::vector<Track> tracks;
    tracks.reserve(files.size());
    for (const auto& file : files) {
      if (!m_running.load()) {
        // Stopping mid-scan (app shutdown/source switch): abandon the
        // partial result; the previous library state stays untouched
        // because assignment happens only after the loop.
        return;
      }
      const TagLib::FileRef ref(file.c_str());
      if (ref.isNull() || ref.file() == nullptr) {
        continue;
      }
      Track track;
      track.uri = file.lexically_relative(root).generic_string();
      track.realUri = file.string();
      TagLib::Tag* tag = ref.file()->tag();
      TagLib::AudioProperties* props = ref.file()->audioProperties();
      std::string artist;
      if (tag != nullptr) {
        track.title = tag->title().to8Bit(true);
        artist = tag->artist().to8Bit(true);
        track.artist = artist;
        track.album = tag->album().to8Bit(true);
        track.genre = tag->genre().to8Bit(true);
        // composer via PropertyMap below
        track.trackNumber = static_cast<int>(tag->track());
        if (tag->year() > 0) {
          track.date = std::to_string(tag->year());
        }
        const TagLib::PropertyMap propMap = tag->properties();
        const auto albumArtistIt = propMap.find("ALBUMARTIST");
        if (albumArtistIt != propMap.end() && !albumArtistIt->second.isEmpty()) {
          track.albumArtist = albumArtistIt->second.front().to8Bit(true);
        }
        const auto composerIt = propMap.find("COMPOSER");
        if (composerIt != propMap.end() && !composerIt->second.isEmpty()) {
          track.composer = composerIt->second.front().to8Bit(true);
        }
        const auto discIt = propMap.find("DISCNUMBER");
        if (discIt != propMap.end() && !discIt->second.isEmpty()) {
          track.discNumber = parseLeadingInt(discIt->second.front().to8Bit(true));
        }
      }
      if (props != nullptr && props->lengthInMilliseconds() > 0) {
        track.durationSeconds = props->lengthInMilliseconds() / 1000.0;
      }
      if (track.title.empty()) {
        track.title = sanitizeUtf8(file.stem().string());
      }
      track.hasLyrics = !embeddedLyricsText(ref).empty() || sidecarLrcExists(file);
      tracks.push_back(std::move(track));
    }
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      tracks[i].id = static_cast<int>(i);
    }
    m_tracks = std::move(tracks);
    m_albums = groupTracksIntoAlbums(m_tracks);
    m_connected = true;
    m_ready = true;
    m_error.clear();
    refreshPlaylistInfos();
    silence.restore();
    kLog.info("local library scanned: {} tracks in {}", m_tracks.size(), root.string());
  }

  bool LocalBackend::buildLibrary(LibrarySnapshot& out) const {
    out = LibrarySnapshot{};
    out.connected = m_connected;
    out.mock = false;
    out.error = m_error;
    out.allTracks = m_tracks;
    out.albums = m_albums;
    out.playlists = m_playlistInfos;
    return true;
  }

  bool LocalBackend::buildPlayback(PlaybackSnapshot& out) {
    out = PlaybackSnapshot{};
    out.connected = m_connected;
    out.mock = false;
    out.error = !m_engineError.empty() ? m_engineError : m_error;
    out.queue = m_queue;
    for (std::size_t i = 0; i < out.queue.size(); ++i) {
      out.queue[i].pos = static_cast<int>(i);
    }
    out.queueLength = static_cast<int>(out.queue.size());
    out.volume = m_volume;
    out.random = m_random;
    out.repeat = m_repeat;
    out.single = m_single;
    out.consume = m_consume ? 1 : 0;
    out.updatingDb = m_updatingDb ? 1 : 0;
    out.serverHost = "local";
    out.serverPort = 0;
    out.serverVersion = "local";
    out.state = m_state == PlaybackState::Play ? PlayState::Play
                : m_state == PlaybackState::Pause ? PlayState::Pause
                                                  : PlayState::Stop;
    if (m_state != PlaybackState::Stop && m_pos >= 0 && m_pos < static_cast<int>(m_queue.size())) {
      out.songPos = m_pos;
      out.current = m_queue[static_cast<std::size_t>(m_pos)];
      out.current->pos = m_pos;
      out.songId = out.current->id;
      out.elapsedSeconds = m_elapsed;
      out.totalSeconds = out.current->durationSeconds > 0.0 ? out.current->durationSeconds : m_engineDuration;
    } else {
      out.songPos = -1;
    }
    return true;
  }

  std::optional<Track> LocalBackend::findTrack(const std::string& uri) const {
    for (const auto& track : m_tracks) {
      if (track.uri == uri || track.realUri == uri) {
        return track;
      }
    }
    return std::nullopt;
  }

  std::filesystem::path LocalBackend::trackFilePath(const Track& track) const {
    if (!track.realUri.empty()) {
      return track.realUri;
    }
    const std::filesystem::path uriPath(track.uri);
    if (uriPath.is_absolute()) {
      return uriPath;
    }
    return std::filesystem::path(configuredMusicDir()) / uriPath;
  }

  std::vector<Track> LocalBackend::folderTracksList(const std::string& path) const {
    std::vector<Track> tracks;
    for (const auto& track : m_tracks) {
      if (uriUnderFolder(track.uri, path)) {
        tracks.push_back(track);
      }
    }
    std::ranges::sort(tracks, [](const Track& a, const Track& b) { return a.uri < b.uri; });
    return tracks;
  }

  void LocalBackend::fillFolderListing(const std::string& path, FolderListing& out) const {
    out = FolderListing{};
    out.path = path;
    for (const auto& track : m_tracks) {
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
  }

  std::filesystem::path LocalBackend::playlistsDir() const {
    return playlistsDirPath();
  }

  bool LocalBackend::validPlaylistName(const std::string& name) {
    return !name.empty() && name != "." && name != ".." &&
        name.find('/') == std::string::npos && name.find('\\') == std::string::npos &&
        name.find('\0') == std::string::npos;
  }

  std::optional<std::filesystem::path> LocalBackend::playlistFilePath(const std::string& name) const {
    if (!validPlaylistName(name)) {
      return std::nullopt;
    }
    return playlistsDir() / (name + ".m3u8");
  }

  std::optional<std::vector<std::string>> LocalBackend::readPlaylistEntries(
      const std::filesystem::path& path) const {
    std::ifstream in(path);
    if (!in) {
      return std::nullopt;
    }
    std::vector<std::string> entries;
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      const std::string trimmed = trimField(line);
      if (trimmed.empty() || trimmed.starts_with('#')) {
        continue;
      }
      entries.push_back(trimmed);
    }
    return entries;
  }

  bool LocalBackend::writePlaylistEntries(const std::string& name, const std::vector<std::string>& entries,
                                          std::string& error) {
    const auto path = playlistFilePath(name);
    if (!path.has_value()) {
      error = "Invalid playlist name";
      return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(path->parent_path(), ec);
    const std::filesystem::path tmpPath(path->string() + ".tmp");
    {
      std::ofstream out(tmpPath);
      if (!out) {
        error = "Could not write playlist file";
        return false;
      }
      out << "#EXTM3U\n";
      for (const auto& entry : entries) {
        const auto track = findTrack(entry);
        const long long duration =
            track.has_value() ? static_cast<long long>(std::llround(track->durationSeconds)) : -1;
        std::string title;
        if (track.has_value()) {
          const std::string artist = track->displayArtist();
          title = sanitizeOneLine(artist.empty() ? track->displayTitle()
                                                 : artist + " - " + track->displayTitle());
        } else {
          title = sanitizeOneLine(std::filesystem::path(entry).stem().string());
        }
        out << "#EXTINF:" << duration << ',' << title << '\n' << entry << '\n';
      }
      out.flush();
      if (!out) {
        error = "Could not write playlist file";
        return false;
      }
    }
    std::filesystem::rename(tmpPath, *path, ec);
    if (ec) {
      std::filesystem::remove(tmpPath, ec);
      error = "Could not write playlist file";
      return false;
    }
    return true;
  }

  std::string LocalBackend::entryForTrack(const Track& track) const {
    const std::filesystem::path root(configuredMusicDir());
    const std::filesystem::path file = trackFilePath(track);
    std::error_code ec;
    const std::filesystem::path absoluteFile = file.is_absolute() ? file : std::filesystem::absolute(file, ec);
    const std::filesystem::path absoluteRoot = root.is_absolute() ? root : std::filesystem::absolute(root, ec);
    const std::filesystem::path relative = absoluteFile.lexically_relative(absoluteRoot);
    if (!relative.empty() && relative.begin() != std::filesystem::path("..").begin()) {
      return relative.generic_string();
    }
    return absoluteFile.generic_string();
  }

  std::vector<Track> LocalBackend::tracksForEntries(const std::vector<std::string>& entries) const {
    std::vector<Track> tracks;
    tracks.reserve(entries.size());
    for (const auto& entry : entries) {
      if (const auto found = findTrack(entry)) {
        tracks.push_back(*found);
        continue;
      }
      Track track;
      track.uri = entry;
      const std::filesystem::path entryPath(entry);
      track.realUri = entryPath.is_absolute() ? entry : (std::filesystem::path(configuredMusicDir()) / entryPath).string();
      track.title = entryPath.stem().string();
      tracks.push_back(std::move(track));
    }
    return tracks;
  }

  std::optional<std::vector<Track>> LocalBackend::playlistTracks(const std::string& name) const {
    const auto path = playlistFilePath(name);
    if (!path.has_value()) {
      return std::nullopt;
    }
    const auto entries = readPlaylistEntries(*path);
    if (!entries.has_value()) {
      return std::nullopt;
    }
    return tracksForEntries(*entries);
  }

  void LocalBackend::refreshPlaylistInfos() {
    std::vector<PlaylistInfo> infos;
    const std::filesystem::path dir = playlistsDir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec) && entry.path().extension() == ".m3u8") {
        files.push_back(entry.path());
      }
      ec.clear();
    }
    std::ranges::sort(files, [](const std::filesystem::path& a, const std::filesystem::path& b) {
      return a.filename().string() < b.filename().string();
    });
    for (const auto& file : files) {
      PlaylistInfo info;
      info.name = file.stem().string();
      const auto entries = readPlaylistEntries(file);
      info.trackCount = entries.has_value() ? static_cast<int>(entries->size()) : 0;
      const auto written = std::filesystem::last_write_time(file, ec);
      if (!ec) {
        info.lastModified = formatIsoUtc(written);
      }
      ec.clear();
      infos.push_back(std::move(info));
    }
    m_playlistInfos = std::move(infos);
  }

  void LocalBackend::handleFetchArtwork(const Job& job) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Artwork;
    update.artKey = job.key;
    update.artOk = false;
    std::error_code ec;
    if (std::filesystem::is_regular_file(job.path, ec) && std::filesystem::file_size(job.path, ec) > 0 && !ec) {
      update.artOk = true;
      update.artPath = job.path.string();
      post(std::move(update));
      return;
    }
    const std::filesystem::path file(job.realUri.empty() ? (std::filesystem::path(configuredMusicDir()) / job.uri)
                                                         : std::filesystem::path(job.realUri));
    std::vector<std::uint8_t> bytes = extractEmbeddedCover(file);
    if (bytes.empty()) {
      static constexpr const char* kCoverNames[] = {"cover.jpg", "cover.jpeg", "cover.png", "cover.webp",
                                                    "folder.jpg", "folder.png", "album.jpg", "album.png",
                                                    "art.jpg", "front.jpg"};
      const std::filesystem::path dir = file.parent_path();
      const std::filesystem::path dirs[] = {dir, dir.parent_path()};
      for (const auto& folder : dirs) {
        for (const char* name : kCoverNames) {
          const std::filesystem::path candidate = folder / name;
          const auto size = std::filesystem::file_size(candidate, ec);
          if (ec || size == 0 || size > 8U * 1024U * 1024U) {
            ec.clear();
            continue;
          }
          std::ifstream in(candidate, std::ios::binary);
          if (in) {
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            break;
          }
        }
        if (!bytes.empty()) {
          break;
        }
      }
    }
    if (!bytes.empty()) {
      std::filesystem::create_directories(job.path.parent_path(), ec);
      const std::filesystem::path tmpPath(job.path.string() + ".tmp");
      {
        std::ofstream out(tmpPath, std::ios::binary);
        if (out) {
          out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
      }
      std::error_code renameEc;
      std::filesystem::rename(tmpPath, job.path, renameEc);
      if (!renameEc) {
        update.artOk = true;
        update.artPath = job.path.string();
      }
    }
    post(std::move(update));
  }

  void LocalBackend::handleFetchLyrics(const Job& job) {
    WorkerUpdate update;
    update.kind = WorkerUpdate::Kind::Lyrics;
    update.lyricsUri = job.uri;
    update.lyricsOk = false;
    const std::filesystem::path file(job.realUri.empty() ? (std::filesystem::path(configuredMusicDir()) / job.uri)
                                                         : std::filesystem::path(job.realUri));
    std::vector<LyricLine> lines;
    std::vector<LyricLine> plainSidecar;
    for (const auto& candidate : sidecarLrcCandidates(file)) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(candidate, ec)) {
        continue;
      }
      const std::string text = readWholeFile(candidate);
      std::vector<LyricLine> timed = parseLrc(text);
      if (!timed.empty()) {
        lines = std::move(timed);
        break;
      }
      if (plainSidecar.empty()) {
        plainSidecar = splitPlainLines(text);
      }
    }
    if (lines.empty()) {
      if (!plainSidecar.empty()) {
        lines = std::move(plainSidecar);
      } else {
        const TagLib::FileRef ref(file.c_str());
        const std::string embedded = embeddedLyricsText(ref);
        if (!embedded.empty()) {
          std::vector<LyricLine> timed = parseLrc(embedded);
          lines = timed.empty() ? splitPlainLines(embedded) : std::move(timed);
        }
      }
    }
    update.lyricsOk = !lines.empty();
    update.lyricsLines = std::move(lines);
    post(std::move(update));
  }

  bool LocalBackend::ensureEngine() {
    if (m_mpvFd >= 0 && m_mpvPid > 0) {
      return true;
    }
    if (m_mpvUnavailable) {
      return false;
    }
    const std::string exe = findExecutableOnPath("mpv", envOrEmpty("PATH"));
    if (exe.empty()) {
      m_mpvUnavailable = true;
      m_engineError = "mpv not found on PATH — install mpv for local playback";
      kLog.warn("local playback unavailable: mpv not found on PATH");
      return false;
    }
    const std::string runtime = envOrEmpty("XDG_RUNTIME_DIR");
    m_mpvSocketPath = (runtime.empty() ? std::string("/tmp") : runtime) + "/sirinia-local-mpv.sock";
    ::unlink(m_mpvSocketPath.c_str());
    const pid_t pid = ::fork();
    if (pid < 0) {
      m_mpvUnavailable = true;
      m_engineError = "could not start mpv";
      kLog.warn("fork for mpv failed");
      return false;
    }
    if (pid == 0) {
      // Die with the app no matter how it exits (clean, crash, SIGKILL):
      // an orphaned mpv would keep playing invisibly.
      ::prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (::getppid() == 1) {
        _exit(127);
      }
      ::setsid();
      const int devnull = ::open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
      }
      const std::string ipcArg = "--input-ipc-server=" + m_mpvSocketPath;
      const std::string volumeArg = "--volume=" + std::to_string(m_volume);
      ::execlp("mpv", "mpv", "--no-video", "--idle=yes", "--no-terminal", "--really-quiet", ipcArg.c_str(),
               volumeArg.c_str(), nullptr);
      _exit(127);
    }
    m_mpvPid = pid;
    for (int attempt = 0; attempt < 100 && m_mpvFd < 0; ++attempt) {
      const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
      if (fd < 0) {
        break;
      }
      sockaddr_un address{};
      address.sun_family = AF_UNIX;
      std::strncpy(address.sun_path, m_mpvSocketPath.c_str(), sizeof(address.sun_path) - 1);
      if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
        m_mpvFd = fd;
        break;
      }
      ::close(fd);
      int status = 0;
      if (::waitpid(pid, &status, WNOHANG) == pid) {
        m_mpvPid = -1;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (m_mpvFd < 0) {
      m_mpvUnavailable = true;
      m_engineError = "could not start mpv";
      kLog.warn("mpv IPC socket did not appear");
      stopEngine();
      return false;
    }
    m_engineError.clear();
    kLog.info("local playback: mpv started");
    return true;
  }

  void LocalBackend::stopEngine() {
    if (m_mpvFd >= 0) {
      engineSend("{\"command\":[\"quit\"]}");
      ::close(m_mpvFd);
      m_mpvFd = -1;
    }
    if (m_mpvPid > 0) {
      ::kill(m_mpvPid, SIGTERM);
      bool reaped = false;
      for (int i = 0; i < 30 && !reaped; ++i) {
        const pid_t waited = ::waitpid(m_mpvPid, nullptr, WNOHANG);
        reaped = waited == m_mpvPid || waited < 0;
        if (!reaped) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }
      if (!reaped) {
        ::kill(m_mpvPid, SIGKILL);
        (void)::waitpid(m_mpvPid, nullptr, 0);
      }
      m_mpvPid = -1;
    }
    m_mpvBuffer.clear();
    m_pendingEvents.clear();
  }

  bool LocalBackend::engineSend(const std::string& line) {
    if (m_mpvFd < 0) {
      return false;
    }
    const std::string data = line + "\n";
    const char* begin = data.data();
    std::size_t remaining = data.size();
    while (remaining > 0) {
      const ssize_t written = ::send(m_mpvFd, begin, remaining, 0);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      begin += written;
      remaining -= static_cast<std::size_t>(written);
    }
    return true;
  }

  void LocalBackend::engineLoadFile(const std::filesystem::path& path) {
    if (!ensureEngine()) {
      return;
    }
    nlohmann::json message;
    message["command"] = {"loadfile", path.string(), "replace"};
    engineSend(message.dump());
  }

  void LocalBackend::engineSetPaused(bool paused) {
    nlohmann::json message;
    message["command"] = {"set_property", "pause", paused};
    engineSend(message.dump());
  }

  void LocalBackend::engineSeek(double seconds) {
    nlohmann::json message;
    nlohmann::json command = nlohmann::json::array();
    command.push_back("seek");
    command.push_back(seconds);
    command.push_back("absolute");
    command.push_back("exact");
    message["command"] = command;
    engineSend(message.dump());
  }

  void LocalBackend::engineSetVolume(int volume) {
    nlohmann::json message;
    message["command"] = {"set_property", "volume", volume};
    engineSend(message.dump());
  }

  std::optional<double> LocalBackend::engineQueryDouble(const char* property) {
    if (m_mpvFd < 0) {
      return std::nullopt;
    }
    const int requestId = m_nextRequestId++;
    nlohmann::json message;
    message["command"] = {"get_property", property};
    message["request_id"] = requestId;
    if (!engineSend(message.dump())) {
      return std::nullopt;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    while (std::chrono::steady_clock::now() < deadline) {
      const long long remainingMs =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (remainingMs <= 0) {
        break;
      }
      pollfd pfd{};
      pfd.fd = m_mpvFd;
      pfd.events = POLLIN;
      const int ready = ::poll(&pfd, 1, static_cast<int>(remainingMs));
      if (ready <= 0 || (pfd.revents & POLLIN) == 0) {
        break;
      }
      char buffer[8192];
      const ssize_t received = ::recv(m_mpvFd, buffer, sizeof(buffer), 0);
      if (received <= 0) {
        break;
      }
      m_mpvBuffer.append(buffer, static_cast<std::size_t>(received));
      std::size_t newline = 0;
      while ((newline = m_mpvBuffer.find('\n')) != std::string::npos) {
        const std::string line = m_mpvBuffer.substr(0, newline);
        m_mpvBuffer.erase(0, newline + 1);
        nlohmann::json parsed;
        try {
          parsed = nlohmann::json::parse(line);
        } catch (const std::exception&) {
          continue;
        }
        if (parsed.contains("event")) {
          EngineEvent event;
          event.event = parsed.value("event", std::string{});
          // mpv events are flat: end-file carries "reason" at top level
          // (only command replies and property-change nest under "data").
          if (parsed.contains("reason") && parsed["reason"].is_string()) {
            event.reason = parsed["reason"].get<std::string>();
          } else if (parsed.contains("data") && parsed["data"].is_object()) {
            event.reason = parsed["data"].value("reason", std::string{});
          }
          m_pendingEvents.push_back(std::move(event));
          continue;
        }
        if (parsed.value("request_id", -1) == requestId) {
          if (parsed.value("error", std::string{}) == "success" && parsed.contains("data") &&
              parsed["data"].is_number()) {
            return parsed["data"].get<double>();
          }
          return std::nullopt;
        }
      }
    }
    return std::nullopt;
  }

  void LocalBackend::drainEngineEvents() {
    if (!m_pendingEvents.empty()) {
      std::vector<EngineEvent> pending = std::move(m_pendingEvents);
      m_pendingEvents.clear();
      for (const auto& event : pending) {
        handleEngineEvent(event);
      }
    }
    if (m_mpvFd < 0) {
      return;
    }
    for (;;) {
      pollfd pfd{};
      pfd.fd = m_mpvFd;
      pfd.events = POLLIN;
      if (::poll(&pfd, 1, 0) <= 0 || (pfd.revents & POLLIN) == 0) {
        return;
      }
      char buffer[8192];
      const ssize_t received = ::recv(m_mpvFd, buffer, sizeof(buffer), 0);
      if (received <= 0) {
        ::close(m_mpvFd);
        m_mpvFd = -1;
        if (m_mpvPid > 0) {
          (void)::waitpid(m_mpvPid, nullptr, WNOHANG);
          m_mpvPid = -1;
        }
        m_engineError = "local player exited";
        if (m_state == PlaybackState::Play) {
          m_state = PlaybackState::Pause;
          postPlayback();
        }
        return;
      }
      m_mpvBuffer.append(buffer, static_cast<std::size_t>(received));
      std::size_t newline = 0;
      while ((newline = m_mpvBuffer.find('\n')) != std::string::npos) {
        const std::string line = m_mpvBuffer.substr(0, newline);
        m_mpvBuffer.erase(0, newline + 1);
        nlohmann::json parsed;
        try {
          parsed = nlohmann::json::parse(line);
        } catch (const std::exception&) {
          continue;
        }
        if (!parsed.contains("event")) {
          continue; // unsolicited reply outside a query; ignore
        }
        EngineEvent event;
        event.event = parsed.value("event", std::string{});
        if (parsed.contains("reason") && parsed["reason"].is_string()) {
          event.reason = parsed["reason"].get<std::string>();
        } else if (parsed.contains("data") && parsed["data"].is_object()) {
          event.reason = parsed["data"].value("reason", std::string{});
        }
        handleEngineEvent(event);
        if (m_mpvFd < 0) {
          return;
        }
      }
    }
  }

  void LocalBackend::handleEngineEvent(const EngineEvent& event) {
    if (event.event == "end-file") {
      advanceAfterEnd(event.reason);
    }
  }

  void LocalBackend::playAtPosition(int pos, bool autoplay) {
    if (pos < 0 || pos >= static_cast<int>(m_queue.size())) {
      return;
    }
    m_pos = pos;
    m_elapsed = 0.0;
    m_engineDuration = m_queue[static_cast<std::size_t>(pos)].durationSeconds;
    if (ensureEngine()) {
      engineLoadFile(trackFilePath(m_queue[static_cast<std::size_t>(pos)]));
      engineSetPaused(!autoplay);
      m_state = autoplay ? PlaybackState::Play : PlaybackState::Pause;
    } else {
      m_state = PlaybackState::Pause;
    }
  }

  void LocalBackend::stopEnginePlayback() {
    if (m_mpvFd >= 0) {
      nlohmann::json message;
      message["command"] = {"stop"};
      engineSend(message.dump());
    }
    m_state = PlaybackState::Stop;
    m_elapsed = 0.0;
    m_engineDuration = 0.0;
  }

  int LocalBackend::randomOtherPosition() const {
    if (m_queue.size() <= 1) {
      return m_pos;
    }
    std::uniform_int_distribution<int> pick(0, static_cast<int>(m_queue.size()) - 1);
    int next = m_pos;
    while (next == m_pos) {
      next = pick(m_rng);
    }
    return next;
  }

  void LocalBackend::advanceAfterEnd(const std::string& reason) {
    if (reason != "eof" && reason != "error") {
      return; // stop/quit/redirect are our own commands or loads
    }
    if (m_state == PlaybackState::Stop || m_pos < 0 || m_queue.empty()) {
      return;
    }
    const bool repeatOne = (m_single == 1 || m_single == 2) && m_repeat;
    const bool stopAfter = (m_single == 1 || m_single == 2) && !m_repeat;
    if (repeatOne) {
      if (reason == "error") {
        stopEnginePlayback();
      } else {
        engineSeek(0.0);
        m_elapsed = 0.0;
        m_state = PlaybackState::Play;
      }
      postPlayback();
      return;
    }
    const int finished = m_pos;
    if (m_consume && finished >= 0 && finished < static_cast<int>(m_queue.size())) {
      m_queue.erase(m_queue.begin() + finished);
    }
    if (stopAfter) {
      if (m_single == 2) {
        m_single = 0; // oneshot consumed
      }
      const int next = m_consume ? finished : finished + 1;
      if (!m_queue.empty() && next < static_cast<int>(m_queue.size())) {
        playAtPosition(next, false);
      } else {
        m_pos = m_queue.empty() ? -1 : static_cast<int>(m_queue.size()) - 1;
        stopEnginePlayback();
      }
      postPlayback();
      return;
    }
    if (m_queue.empty()) {
      m_pos = -1;
      stopEnginePlayback();
      postPlayback();
      return;
    }
    if (m_random && m_queue.size() > 1) {
      // After a consume-erase, m_pos may point past the end; pick
      // against the pre-erase index where possible.
      const int current = m_consume ? -1 : m_pos;
      int next = current;
      std::uniform_int_distribution<int> pick(0, static_cast<int>(m_queue.size()) - 1);
      while (next == current) {
        next = pick(m_rng);
      }
      playAtPosition(next, true);
      postPlayback();
      return;
    }
    int next = m_consume ? finished : finished + 1;
    if (next >= static_cast<int>(m_queue.size())) {
      if (m_repeat) {
        next = 0;
      } else {
        m_pos = static_cast<int>(m_queue.size()) - 1;
        stopEnginePlayback();
        postPlayback();
        return;
      }
    }
    playAtPosition(next, true);
    postPlayback();
  }

  void LocalBackend::execute(const Job& job) {
    if (job.kind == JobKind::Load) {
      if (m_ready && m_connected) {
        // Already scanned: Load just republishes snapshots. (The
        // Application re-requests a load when our updatingDb flag
        // clears after a scan; rescanning here would double the work.
        // Explicit rescans go through StartRescan/Reconnect.)
        postLibrary();
        postPlayback();
        return;
      }
      m_updatingDb = true;
      postPlayback();
      scanLibrary();
      m_updatingDb = false;
      postLibrary();
      postPlayback();
      return;
    }
    if (job.kind == JobKind::StartRescan) {
      m_updatingDb = true;
      postPlayback();
      scanLibrary();
      m_updatingDb = false;
      postLibrary();
      postPlayback();
      return;
    }
    if (job.kind == JobKind::Reconnect) {
      setConfiguredMusicDir(normalizeMusicDir(job.uri));
      stopEnginePlayback();
      m_queue.clear();
      m_pos = -1;
      m_elapsed = 0.0;
      m_ready = false;
      m_connected = false;
      m_tracks.clear();
      m_albums.clear();
      m_updatingDb = true;
      scanLibrary();
      m_updatingDb = false;
      WorkerUpdate result;
      result.kind = WorkerUpdate::Kind::ConnectionResult;
      result.connectionOk = m_connected;
      result.connectionError = m_connected ? std::string{} : m_error;
      result.connectionHost = configuredMusicDir();
      result.connectionPort = 0;
      post(std::move(result));
      postLibrary();
      postPlayback();
      return;
    }
    if (job.kind == JobKind::ProbeEndpoint) {
      const std::string dir = normalizeMusicDir(job.uri);
      std::error_code ec;
      WorkerUpdate result;
      result.kind = WorkerUpdate::Kind::ConnectionProbeResult;
      result.connectionHost = dir;
      result.connectionPort = 0;
      result.connectionOk = std::filesystem::is_directory(dir, ec);
      result.connectionError = result.connectionOk ? std::string{} : "Music folder not found: " + dir;
      post(std::move(result));
      return;
    }
    if (job.kind == JobKind::FetchArtwork) {
      handleFetchArtwork(job);
      return;
    }
    if (job.kind == JobKind::FetchLyrics) {
      handleFetchLyrics(job);
      return;
    }
    if (job.kind == JobKind::SyncPlaylists) {
      refreshPlaylistInfos();
      postPlaylistMetadata(m_playlistInfos, job.a != 0);
      return;
    }
    if (job.kind == JobKind::Refresh) {
      drainEngineEvents();
      if (m_mpvFd >= 0 && m_state != PlaybackState::Stop) {
        if (const auto pos = engineQueryDouble("time-pos"); pos.has_value()) {
          m_elapsed = *pos;
        }
        if (const auto dur = engineQueryDouble("duration"); dur.has_value() && *dur > 0.0) {
          m_engineDuration = *dur;
        }
      }
      drainEngineEvents();
      postPlayback();
      return;
    }
    if (job.kind == JobKind::LoadOutputs || job.kind == JobKind::SetOutputEnabled) {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::OutputsUpdate;
      update.outputsOk = true;
      post(std::move(update));
      return;
    }
    if (!m_ready) {
      scanLibrary();
    }

    bool mutationOk = true;
    std::string mutationError;
    switch (job.kind) {
    case JobKind::Toggle:
      if (m_state == PlaybackState::Play) {
        engineSetPaused(true);
        m_state = PlaybackState::Pause;
      } else if (m_state == PlaybackState::Pause) {
        if (ensureEngine()) {
          engineSetPaused(false);
          m_state = PlaybackState::Play;
        }
      } else if (m_pos >= 0 && m_pos < static_cast<int>(m_queue.size())) {
        playAtPosition(m_pos, true);
      } else if (!m_queue.empty()) {
        playAtPosition(0, true);
      }
      break;
    case JobKind::Stop:
      stopEnginePlayback();
      break;
    case JobKind::SetVolume:
      m_volume = std::clamp(job.a, 0, 100);
      engineSetVolume(m_volume);
      break;
    case JobKind::SetRandom:
      m_random = job.a != 0;
      break;
    case JobKind::SetRepeatMode:
      m_repeat = job.a == 1 || job.a == 2;
      m_single = job.a == 2 ? 1 : (job.a == 3 ? 2 : 0);
      break;
    case JobKind::SetConsume:
      m_consume = job.a != 0;
      break;
    case JobKind::Next: {
      if (!m_queue.empty()) {
        const int next = m_random && m_queue.size() > 1
            ? randomOtherPosition()
            : std::clamp(m_pos + 1, 0, static_cast<int>(m_queue.size()) - 1);
        playAtPosition(next, true);
      }
      break;
    }
    case JobKind::Previous: {
      if (!m_queue.empty()) {
        playAtPosition(std::max(0, m_pos - 1), true);
      }
      break;
    }
    case JobKind::Seek:
      if (m_state != PlaybackState::Stop && m_pos >= 0 && m_pos < static_cast<int>(m_queue.size())) {
        const double duration = m_queue[static_cast<std::size_t>(m_pos)].durationSeconds;
        m_elapsed = std::clamp(job.seekSeconds, 0.0, duration > 0.0 ? duration : job.seekSeconds);
        engineSeek(m_elapsed);
      }
      break;
    case JobKind::PlayPos:
      if (job.a >= 0 && job.a < static_cast<int>(m_queue.size())) {
        playAtPosition(job.a, true);
      }
      break;
    case JobKind::DeletePos: {
      if (job.a >= 0 && job.a < static_cast<int>(m_queue.size())) {
        const bool wasActive = m_state != PlaybackState::Stop;
        const bool wasPlaying = m_state == PlaybackState::Play;
        m_queue.erase(m_queue.begin() + job.a);
        if (m_queue.empty()) {
          m_pos = -1;
          stopEnginePlayback();
        } else if (job.a < m_pos) {
          --m_pos;
        } else if (job.a == m_pos) {
          m_pos = std::min(job.a, static_cast<int>(m_queue.size()) - 1);
          if (wasActive) {
            playAtPosition(m_pos, wasPlaying);
          }
        }
      }
      break;
    }
    case JobKind::MovePos: {
      if (job.a >= 0 && job.a < static_cast<int>(m_queue.size()) && job.b >= 0 &&
          job.b < static_cast<int>(m_queue.size()) && job.a != job.b) {
        Track moving = m_queue[static_cast<std::size_t>(job.a)];
        m_queue.erase(m_queue.begin() + job.a);
        m_queue.insert(m_queue.begin() + job.b, std::move(moving));
        if (m_pos == job.a) {
          m_pos = job.b;
        } else if (job.a < m_pos && job.b >= m_pos) {
          --m_pos;
        } else if (job.a > m_pos && job.b <= m_pos) {
          ++m_pos;
        }
      }
      break;
    }
    case JobKind::Clear:
      m_queue.clear();
      m_pos = -1;
      stopEnginePlayback();
      break;
    case JobKind::PlayContext: {
      std::vector<Track> resolved;
      int failuresBeforeStart = 0;
      for (std::size_t i = 0; i < job.uris.size(); ++i) {
        if (const auto track = findTrack(job.uris[i])) {
          resolved.push_back(*track);
        } else {
          if (static_cast<int>(i) < job.a) {
            ++failuresBeforeStart;
          }
          kLog.debug("skipping unknown track '{}'", job.uris[i]);
        }
      }
      m_queue = std::move(resolved);
      if (!m_queue.empty()) {
        const int start = std::clamp(job.a - failuresBeforeStart, 0, static_cast<int>(m_queue.size()) - 1);
        playAtPosition(start, true);
      } else {
        m_pos = -1;
        stopEnginePlayback();
      }
      break;
    }
    case JobKind::AddToQueue: {
      for (const auto& uri : job.uris) {
        if (const auto track = findTrack(uri)) {
          m_queue.push_back(*track);
        }
      }
      break;
    }
    case JobKind::AddPlaylist: {
      if (const auto tracks = playlistTracks(job.name)) {
        m_queue.insert(m_queue.end(), tracks->begin(), tracks->end());
      }
      break;
    }
    case JobKind::AddFolder: {
      const std::vector<Track> tracks = folderTracksList(job.uri);
      m_queue.insert(m_queue.end(), tracks.begin(), tracks.end());
      break;
    }
    case JobKind::InsertAt: {
      std::vector<Track> resolved;
      for (const auto& uri : job.uris) {
        if (const auto track = findTrack(uri)) {
          resolved.push_back(*track);
        }
      }
      const int pos = std::clamp(job.a, 0, static_cast<int>(m_queue.size()));
      m_queue.insert(m_queue.begin() + pos, resolved.begin(), resolved.end());
      if (m_pos >= pos && m_pos >= 0) {
        m_pos += static_cast<int>(resolved.size());
      }
      break;
    }
    case JobKind::ReplaceNoPlay: {
      m_queue.clear();
      for (const auto& uri : job.uris) {
        if (const auto track = findTrack(uri)) {
          m_queue.push_back(*track);
        }
      }
      m_pos = -1;
      stopEnginePlayback();
      break;
    }
    case JobKind::PlayPlaylist: {
      if (const auto tracks = playlistTracks(job.name)) {
        m_queue = *tracks;
        if (!m_queue.empty()) {
          playAtPosition(0, true);
        } else {
          m_pos = -1;
          stopEnginePlayback();
        }
      }
      break;
    }
    case JobKind::CreatePlaylist: {
      if (!validPlaylistName(job.name)) {
        mutationOk = false;
        mutationError = "Invalid playlist name";
      } else if (const auto path = playlistFilePath(job.name); path.has_value() && std::filesystem::exists(*path)) {
        mutationOk = false;
        mutationError = std::format("Playlist '{}' already exists", job.name);
      } else if (!writePlaylistEntries(job.name, {}, mutationError)) {
        mutationOk = false;
      } else {
        refreshPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::DeletePlaylist: {
      const auto path = playlistFilePath(job.name);
      std::error_code ec;
      const bool existed = path.has_value() && std::filesystem::remove(*path, ec);
      if (existed) {
        refreshPlaylistInfos();
        postLibrary();
      } else {
        mutationOk = false;
        mutationError = std::format("No such playlist '{}'", job.name);
      }
      break;
    }
    case JobKind::RenamePlaylist: {
      const auto from = playlistFilePath(job.uri);
      const auto to = playlistFilePath(job.name);
      std::error_code ec;
      if (!validPlaylistName(job.uri) || !from.has_value() || !std::filesystem::exists(*from)) {
        mutationOk = false;
        mutationError = std::format("No such playlist '{}'", job.uri);
      } else if (!to.has_value()) {
        mutationOk = false;
        mutationError = "Invalid playlist name";
      } else if (std::filesystem::exists(*to)) {
        mutationOk = false;
        mutationError = std::format("Playlist '{}' already exists", job.name);
      } else {
        std::filesystem::rename(*from, *to, ec);
        if (ec) {
          mutationOk = false;
          mutationError = "Could not rename playlist";
        } else {
          refreshPlaylistInfos();
          postLibrary();
        }
      }
      break;
    }
    case JobKind::AddTracksToPlaylist: {
      if (!validPlaylistName(job.name)) {
        mutationOk = false;
        mutationError = "Invalid playlist name";
        break;
      }
      std::vector<std::string> entries;
      if (const auto existing = readPlaylistEntries(*playlistFilePath(job.name)); existing.has_value()) {
        entries = *existing;
      }
      int added = 0;
      for (const auto& uri : job.uris) {
        if (const auto track = findTrack(uri)) {
          entries.push_back(entryForTrack(*track));
          ++added;
        }
      }
      std::string writeError;
      if (!writePlaylistEntries(job.name, entries, writeError)) {
        mutationOk = false;
        mutationError = writeError;
      } else {
        if (added == 0 && !job.uris.empty()) {
          mutationOk = false;
          mutationError = "No playable tracks could be added";
        }
        refreshPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::AddFolderToPlaylist: {
      if (!validPlaylistName(job.name)) {
        mutationOk = false;
        mutationError = "Invalid playlist name";
        break;
      }
      const std::vector<Track> tracks = folderTracksList(job.uri);
      if (tracks.empty()) {
        mutationOk = false;
        mutationError = std::format("No such folder '{}'", job.uri.empty() ? std::string{"<root>"} : job.uri);
        break;
      }
      std::vector<std::string> entries;
      if (const auto existing = readPlaylistEntries(*playlistFilePath(job.name)); existing.has_value()) {
        entries = *existing;
      }
      for (const auto& track : tracks) {
        entries.push_back(entryForTrack(track));
      }
      std::string writeError;
      if (!writePlaylistEntries(job.name, entries, writeError)) {
        mutationOk = false;
        mutationError = writeError;
      } else {
        refreshPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::RemovePlaylistTracks: {
      const auto path = playlistFilePath(job.name);
      const auto entries = path.has_value() ? readPlaylistEntries(*path) : std::nullopt;
      if (!entries.has_value()) {
        mutationOk = false;
        mutationError = std::format("No such playlist '{}'", job.name);
        break;
      }
      std::vector<std::string> updated = *entries;
      std::vector<int> positions = job.positions;
      std::ranges::sort(positions, std::greater{});
      int removed = 0;
      for (const int pos : positions) {
        if (pos >= 0 && pos < static_cast<int>(updated.size())) {
          updated.erase(updated.begin() + pos);
          ++removed;
        }
      }
      if (removed == 0 && !job.positions.empty()) {
        mutationOk = false;
        mutationError = "Invalid playlist position";
      }
      std::string writeError;
      if (!writePlaylistEntries(job.name, updated, writeError)) {
        mutationOk = false;
        mutationError = writeError;
      } else {
        refreshPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::MovePlaylistTrack: {
      const auto path = playlistFilePath(job.name);
      const auto entries = path.has_value() ? readPlaylistEntries(*path) : std::nullopt;
      if (!entries.has_value()) {
        mutationOk = false;
        mutationError = std::format("No such playlist '{}'", job.name);
        break;
      }
      std::vector<std::string> updated = *entries;
      if (job.a >= 0 && job.a < static_cast<int>(updated.size()) && job.b >= 0 &&
          job.b < static_cast<int>(updated.size()) && job.a != job.b) {
        std::string moving = updated[static_cast<std::size_t>(job.a)];
        updated.erase(updated.begin() + job.a);
        updated.insert(updated.begin() + job.b, std::move(moving));
      } else if (job.a != job.b) {
        mutationOk = false;
        mutationError = "Invalid playlist position";
      }
      std::string writeError;
      if (!writePlaylistEntries(job.name, updated, writeError)) {
        mutationOk = false;
        mutationError = writeError;
      } else {
        refreshPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::ClearPlaylist: {
      const auto path = playlistFilePath(job.name);
      if (!path.has_value() || !std::filesystem::exists(*path)) {
        mutationOk = false;
        mutationError = std::format("No such playlist '{}'", job.name);
        break;
      }
      std::string writeError;
      if (!writePlaylistEntries(job.name, {}, writeError)) {
        mutationOk = false;
        mutationError = writeError;
      } else {
        refreshPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::SaveQueueAsPlaylist: {
      if (!validPlaylistName(job.name)) {
        mutationOk = false;
        mutationError = "Invalid playlist name";
        break;
      }
      const auto path = playlistFilePath(job.name);
      const bool existed = path.has_value() && std::filesystem::exists(*path);
      if (job.a == 0 && existed) {
        mutationOk = false;
        mutationError = std::format("Playlist '{}' already exists", job.name);
        break;
      }
      std::vector<std::string> entries;
      if (job.a == 1 && existed) {
        if (const auto existing = readPlaylistEntries(*path); existing.has_value()) {
          entries = *existing;
        }
      }
      for (const auto& track : m_queue) {
        entries.push_back(entryForTrack(track));
      }
      std::string writeError;
      if (!writePlaylistEntries(job.name, entries, writeError)) {
        mutationOk = false;
        mutationError = writeError;
      } else {
        refreshPlaylistInfos();
        postLibrary();
      }
      break;
    }
    case JobKind::LoadPlaylistTracks: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::PlaylistTracks;
      update.playlistName = job.name;
      if (const auto tracks = playlistTracks(job.name)) {
        update.playlistTracks = *tracks;
      }
      post(std::move(update));
      return;
    }
    case JobKind::LoadFolder: {
      WorkerUpdate update;
      update.kind = WorkerUpdate::Kind::FolderListingUpdate;
      fillFolderListing(job.uri, update.folder);
      update.folderOk = m_connected;
      if (!update.folderOk) {
        update.folderError = m_error;
      }
      post(std::move(update));
      return;
    }
    case JobKind::PlayFolder: {
      std::vector<Track> tracks = folderTracksList(job.uri);
      if (!tracks.empty()) {
        int start = 0;
        if (!job.name.empty()) {
          for (std::size_t i = 0; i < tracks.size(); ++i) {
            if (tracks[i].uri == job.name) {
              start = static_cast<int>(i);
              break;
            }
          }
        }
        m_queue = std::move(tracks);
        playAtPosition(start, true);
      }
      break;
    }
    case JobKind::Load:
    case JobKind::StartRescan:
    case JobKind::Reconnect:
    case JobKind::ProbeEndpoint:
    case JobKind::FetchArtwork:
    case JobKind::FetchLyrics:
    case JobKind::SyncPlaylists:
    case JobKind::Refresh:
    case JobKind::LoadOutputs:
    case JobKind::SetOutputEnabled:
      break; // handled above
    }
    if (isPlaylistMutation(job.kind)) {
      postPlaylistOperation(job, mutationOk, mutationError);
    }
    postPlayback();
  }

} // namespace mpdplayer
