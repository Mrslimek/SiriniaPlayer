#include "app/application.hpp"

#include "backend/local_backend.hpp"
#include "backend/mock_backend.hpp"
#include "backend/mpd/mpd_backend.hpp"
#include "system/local_stream_player.hpp"

#include "core/deferred_call.h"
#include "core/input/key_modifiers.h"
#include "core/log.h"
#include "core/timer_manager.h"
#include "core/ui_phase.h"
#include "render/animation/motion_service.h"
#include "ui/style.h"
#include "render/backend/render_backend.h"
#include "render/codecs/codecs.h"
#include "render/codecs/icon_color_scheme.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/image.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "system/wayland_clipboard.hpp"
#include "wayland/toplevel_surface.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <charconv>
#include <fstream>
#include <map>
#include <format>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdexcept>
#include <utility>
#include <wayland-client-core.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

namespace mpdplayer {

  namespace {
    constexpr Logger kLog("app");
    constexpr auto kRefreshInterval = std::chrono::seconds(1);
    // Fallback reconciliation cadence for stored-playlist metadata;
    // the idle stored_playlist subscription delivers changes
    // immediately, this only catches missed events/disconnects.
    constexpr auto kPlaylistSyncInterval = std::chrono::seconds(30);

    // Tiny key=value settings store for UI-owned settings (network
    // toggle, keybindings). Unknown keys are preserved.
    std::filesystem::path stateDir() {
      std::filesystem::path base;
      if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg != nullptr && xdg[0] != '\0') {
        base = xdg;
      } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        base = std::filesystem::path(home) / ".local" / "state";
      } else {
        base = "/tmp";
      }
      return base / "sirinia";
    }

    // One-time rename migration from the pre-Sirinia state directory,
    // so settings, bindings and search history survive the rename.
    void migrateLegacyStateDir() {
      const std::filesystem::path current = stateDir();
      const std::filesystem::path legacy = current.parent_path() / "mpdplayer";
      std::error_code ec;
      if (!std::filesystem::exists(current, ec) && std::filesystem::is_directory(legacy, ec)) {
        std::filesystem::rename(legacy, current, ec);
      }
    }

    std::filesystem::path configDir() {
      if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] != '\0') {
        return std::filesystem::path(xdg) / "sirinia";
      }
      if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        return std::filesystem::path(home) / ".config" / "sirinia";
      }
      return "/tmp/sirinia";
    }

    std::filesystem::path configSettingsPath() { return configDir() / "config.toml"; }
    std::filesystem::path stateSettingsPath() { return stateDir() / "state.toml"; }
    std::filesystem::path legacySettingsPath() { return stateDir() / "settings.txt"; }

    std::filesystem::path searchHistoryPath() { return stateDir() / "search-history.txt"; }

    // Debug mode (--debug): settings live only in this map; the real
    // settings file is neither read nor written during the session.
    bool g_debugMode = false;
    std::unordered_map<std::string, std::string> g_debugSettings;

    std::vector<std::string> loadSearchHistoryFile() {
      std::vector<std::string> history;
      if (g_debugMode) {
        return history;
      }
      std::ifstream in(searchHistoryPath());
      std::string line;
      while (history.size() < 8 && std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
          line.pop_back();
        }
        if (!line.empty()) {
          history.push_back(line);
        }
      }
      return history;
    }

    void saveSearchHistoryFile(const std::vector<std::string>& history) {
      if (g_debugMode) {
        return;
      }
      const auto path = searchHistoryPath();
      std::error_code ec;
      std::filesystem::create_directories(path.parent_path(), ec);
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      if (!out) {
        return;
      }
      for (const auto& query : history) {
        out << query << '\n';
      }
    }

    // Settings store: TOML files behind the flat string key API.
    // Genuine configuration lives in $XDG_CONFIG_HOME/sirinia/config.toml;
    // ephemeral UI state in $XDG_STATE_HOME/sirinia/state.toml. Keys are
    // dotted ("mpd.host" -> [mpd] host); values keep legacy string
    // semantics for callers ("1"/"0" for booleans, comma-joined for
    // arrays) while the file stores typed TOML values.
    struct SettingsEntry {
      std::string flat;
      std::string toml;
    };

    std::map<std::string, SettingsEntry> g_configSettings;
    std::map<std::string, SettingsEntry> g_stateSettings;
    bool g_settingsLoaded = false;

    bool settingsIsConfigKey(std::string_view key) {
      if (key == "artistImages" || key == "sidebar.hidden") {
        return true;
      }
      constexpr std::string_view kConfigPrefixes[] = {"mpd.",     "local.",     "sources.", "backend.",
                                                      "bind.",    "stream.",    "onboarding.", "appearance.",
                                                      "activation."};
      for (const std::string_view prefix : kConfigPrefixes) {
        if (key.starts_with(prefix)) {
          return true;
        }
      }
      return false;
    }

    bool settingsIsBoolKey(std::string_view key) {
      constexpr std::string_view kBoolKeys[] = {"artistImages", "onboarding.done", "mpd.setupDone",
                                                "sources.mpd", "sources.local", "stream.localPlayback"};
      for (const std::string_view candidate : kBoolKeys) {
        if (key == candidate) {
          return true;
        }
      }
      return false;
    }

    bool settingsIsIntKey(std::string_view key) {
      constexpr std::string_view kIntKeys[] = {"mpd.port", "mpd.streamPort", "sidebarWidth", "view.gridZoom",
                                               "activation.clicks"};
      for (const std::string_view candidate : kIntKeys) {
        if (key == candidate) {
          return true;
        }
      }
      return false;
    }

    std::string tomlQuote(std::string_view value) {
      std::string out = "\"";
      for (const char c : value) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
          if (static_cast<unsigned char>(c) < 0x20U) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04X", static_cast<unsigned char>(c));
            out += buf;
          } else {
            out += c;
          }
        }
      }
      out += '"';
      return out;
    }

    SettingsEntry makeSettingsEntry(const std::string& key, const std::string& flat) {
      if (settingsIsBoolKey(key)) {
        const bool on = flat == "1" || flat == "true";
        return {on ? "1" : "0", on ? "true" : "false"};
      }
      if (settingsIsIntKey(key)) {
        long long parsed = 0;
        const char* first = flat.data();
        const char* last = first + flat.size();
        if (const auto result = std::from_chars(first, last, parsed); result.ec == std::errc{} && result.ptr == last) {
          return {std::to_string(parsed), std::to_string(parsed)};
        }
      }
      if (key == "columns.tracks") {
        std::string literal = "[";
        bool firstItem = true;
        std::size_t begin = 0;
        while (begin <= flat.size()) {
          const std::size_t comma = flat.find(',', begin);
          const std::string item =
              flat.substr(begin, comma == std::string::npos ? std::string::npos : comma - begin);
          const std::size_t firstNonSpace = item.find_first_not_of(" \t");
          const std::string trimmed = firstNonSpace == std::string::npos
              ? std::string{}
              : item.substr(firstNonSpace, item.find_last_not_of(" \t") - firstNonSpace + 1);
          if (!trimmed.empty()) {
            if (!firstItem) {
              literal += ", ";
            }
            literal += tomlQuote(trimmed);
            firstItem = false;
          }
          if (comma == std::string::npos) {
            break;
          }
          begin = comma + 1;
        }
        literal += ']';
        return {flat, literal};
      }
      return {flat, tomlQuote(flat)};
    }

    void appendUtf8(std::string& out, std::uint32_t codepoint) {
      if (codepoint < 0x80U) {
        out += static_cast<char>(codepoint);
      } else if (codepoint < 0x800U) {
        out += static_cast<char>(0xC0U | (codepoint >> 6U));
        out += static_cast<char>(0x80U | (codepoint & 0x3FU));
      } else if (codepoint < 0x10000U) {
        out += static_cast<char>(0xE0U | (codepoint >> 12U));
        out += static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU));
        out += static_cast<char>(0x80U | (codepoint & 0x3FU));
      } else {
        out += static_cast<char>(0xF0U | (codepoint >> 18U));
        out += static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3FU));
        out += static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU));
        out += static_cast<char>(0x80U | (codepoint & 0x3FU));
      }
    }

    std::optional<std::pair<std::string, std::size_t>> parseTomlBasicString(std::string_view text, std::size_t pos) {
      if (pos >= text.size() || text[pos] != '"') {
        return std::nullopt;
      }
      std::string out;
      for (++pos; pos < text.size(); ++pos) {
        const char c = text[pos];
        if (c == '"') {
          return std::pair{out, pos + 1};
        }
        if (c != '\\') {
          out += c;
          continue;
        }
        if (++pos >= text.size()) {
          return std::nullopt;
        }
        switch (text[pos]) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u':
        case 'U': {
          const std::size_t digits = text[pos] == 'u' ? 4 : 8;
          if (pos + digits >= text.size()) {
            return std::nullopt;
          }
          std::uint32_t codepoint = 0;
          for (std::size_t i = 1; i <= digits; ++i) {
            const char h = text[pos + i];
            codepoint <<= 4U;
            if (h >= '0' && h <= '9') {
              codepoint += static_cast<std::uint32_t>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
              codepoint += static_cast<std::uint32_t>(h - 'a' + 10);
            } else if (h >= 'A' && h <= 'F') {
              codepoint += static_cast<std::uint32_t>(h - 'A' + 10);
            } else {
              return std::nullopt;
            }
          }
          pos += digits;
          appendUtf8(out, codepoint);
          break;
        }
        default: return std::nullopt;
        }
      }
      return std::nullopt;
    }

    SettingsEntry parseTomlValue(std::string_view text) {
      std::string_view value = text;
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
      }
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) {
        value.remove_suffix(1);
      }
      if (value == "true" || value == "false") {
        return {value == "true" ? "1" : "0", std::string(value)};
      }
      if (!value.empty() && value.front() == '"') {
        if (const auto parsed = parseTomlBasicString(value, 0); parsed.has_value()) {
          return {parsed->first, tomlQuote(parsed->first)};
        }
      }
      if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') {
        const std::string inner(value.substr(1, value.size() - 2));
        return {inner, tomlQuote(inner)};
      }
      if (!value.empty() && value.front() == '[' && value.back() == ']') {
        std::string flat;
        std::string literal = "[";
        std::size_t pos = 1;
        bool firstItem = true;
        while (pos < value.size()) {
          while (pos < value.size() && (value[pos] == ' ' || value[pos] == '\t' || value[pos] == '\n' || value[pos] == ',')) {
            ++pos;
          }
          if (pos >= value.size() || value[pos] == ']') {
            break;
          }
          std::size_t end = pos;
          if (value[pos] == '"' || value[pos] == '\'') {
            const char quote = value[pos];
            ++end;
            while (end < value.size() && value[end] != quote) {
              if (quote == '"' && value[end] == '\\' && end + 1 < value.size()) {
                ++end;
              }
              ++end;
            }
            ++end;
          } else {
            while (end < value.size() && value[end] != ',' && value[end] != ']') {
              ++end;
            }
          }
          const SettingsEntry item = parseTomlValue(value.substr(pos, end - pos));
          if (!firstItem) {
            flat += ',';
            literal += ", ";
          }
          flat += item.flat;
          literal += item.toml;
          firstItem = false;
          pos = end;
        }
        literal += ']';
        return {flat, literal};
      }
      long long parsedInt = 0;
      {
        std::string cleaned;
        for (const char c : value) {
          if (c != '_') {
            cleaned += c;
          }
        }
        const char* first = cleaned.data();
        const char* last = first + cleaned.size();
        if (const auto result = std::from_chars(first, last, parsedInt); result.ec == std::errc{} && result.ptr == last) {
          return {std::to_string(parsedInt), std::to_string(parsedInt)};
        }
      }
      return {std::string(value), std::string(value)};
    }

    void loadTomlSettingsFile(const std::filesystem::path& path, std::map<std::string, SettingsEntry>& target) {
      std::ifstream in(path);
      if (!in) {
        return;
      }
      std::string section;
      std::string line;
      while (std::getline(in, line)) {
        std::string_view view = line;
        while (!view.empty() && (view.front() == ' ' || view.front() == '\t')) {
          view.remove_prefix(1);
        }
        if (view.empty() || view.front() == '#' || view.front() == '\r') {
          continue;
        }
        if (view.front() == '[') {
          const std::size_t close = view.find(']');
          if (close != std::string_view::npos) {
            section = std::string(view.substr(1, close - 1));
          }
          continue;
        }
        const std::size_t equal = view.find('=');
        if (equal == std::string_view::npos) {
          continue;
        }
        std::string_view name = view.substr(0, equal);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
          name.remove_suffix(1);
        }
        std::string rawValue(view.substr(equal + 1));
        std::string_view rawView = rawValue;
        while (!rawView.empty() && (rawView.front() == ' ' || rawView.front() == '\t')) {
          rawView.remove_prefix(1);
        }
        if (!rawView.empty() && rawView.front() == '[' && rawView.find(']') == std::string_view::npos) {
          std::string extra;
          while (std::getline(in, extra)) {
            rawValue += "\n" + extra;
            if (extra.find(']') != std::string::npos) {
              break;
            }
          }
        }
        const std::string fullKey = section.empty() ? std::string(name) : section + "." + std::string(name);
        target[fullKey] = parseTomlValue(rawValue);
      }
    }

    bool writeTomlSettingsFile(const std::filesystem::path& path, const std::map<std::string, SettingsEntry>& source) {
      std::map<std::string, std::map<std::string, std::string>> grouped;
      for (const auto& [key, entry] : source) {
        const std::size_t dot = key.find('.');
        if (dot == std::string::npos) {
          grouped[""][key] = entry.toml;
        } else {
          grouped[key.substr(0, dot)][key.substr(dot + 1)] = entry.toml;
        }
      }
      std::error_code ec;
      std::filesystem::create_directories(path.parent_path(), ec);
      const std::filesystem::path tmpPath = path.string() + ".tmp";
      {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out) {
          kLog.warn("could not write settings to {}", path.string());
          return false;
        }
        out << "# Sirinia settings - generated file, hand-editable.\n";
        for (const auto& [section, entries] : grouped) {
          if (!section.empty()) {
            out << "\n[" << section << "]\n";
          }
          for (const auto& [name, literal] : entries) {
            out << name << " = " << literal << "\n";
          }
        }
        out.flush();
        if (!out) {
          kLog.warn("could not write settings to {}", path.string());
          std::filesystem::remove(tmpPath, ec);
          return false;
        }
      }
      std::filesystem::rename(tmpPath, path, ec);
      if (ec) {
        kLog.warn("could not write settings to {}", path.string());
        std::filesystem::remove(tmpPath, ec);
        return false;
      }
      return true;
    }

    void ensureSettingsLoaded() {
      if (g_settingsLoaded) {
        return;
      }
      g_settingsLoaded = true;
      if (g_debugMode) {
        return;
      }
      std::error_code ec;
      const bool hasToml = std::filesystem::exists(configSettingsPath(), ec) ||
          std::filesystem::exists(stateSettingsPath(), ec);
      if (hasToml) {
        loadTomlSettingsFile(configSettingsPath(), g_configSettings);
        loadTomlSettingsFile(stateSettingsPath(), g_stateSettings);
        return;
      }
      const std::filesystem::path legacy = legacySettingsPath();
      if (!std::filesystem::exists(legacy, ec)) {
        return;
      }
      std::ifstream in(legacy);
      std::string line;
      while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
          line.pop_back();
        }
        const std::size_t equal = line.find('=');
        if (equal == std::string::npos || equal == 0) {
          continue;
        }
        const std::string key = line.substr(0, equal);
        const std::string value = line.substr(equal + 1);
        if (settingsIsConfigKey(key)) {
          g_configSettings[key] = makeSettingsEntry(key, value);
        } else {
          g_stateSettings[key] = makeSettingsEntry(key, value);
        }
      }
      writeTomlSettingsFile(configSettingsPath(), g_configSettings);
      writeTomlSettingsFile(stateSettingsPath(), g_stateSettings);
      std::filesystem::path backup = legacy;
      backup += ".bak";
      std::filesystem::rename(legacy, backup, ec);
      kLog.info("migrated settings.txt to config.toml/state.toml (backup: {})", backup.string());
    }

    std::optional<std::string> getSetting(const std::string& key) {
      if (g_debugMode) {
        const auto it = g_debugSettings.find(key);
        return it == g_debugSettings.end() ? std::nullopt : std::optional<std::string>(it->second);
      }
      ensureSettingsLoaded();
      if (const auto it = g_configSettings.find(key); it != g_configSettings.end()) {
        return it->second.flat;
      }
      if (const auto it = g_stateSettings.find(key); it != g_stateSettings.end()) {
        return it->second.flat;
      }
      return std::nullopt;
    }

    void setSetting(const std::string& key, const std::string& value) {
      if (g_debugMode) {
        g_debugSettings[key] = value;
        return;
      }
      ensureSettingsLoaded();
      const SettingsEntry entry = makeSettingsEntry(key, value);
      if (settingsIsConfigKey(key)) {
        g_configSettings[key] = entry;
        writeTomlSettingsFile(configSettingsPath(), g_configSettings);
      } else {
        g_stateSettings[key] = entry;
        writeTomlSettingsFile(stateSettingsPath(), g_stateSettings);
      }
    }

    bool loadArtistImagesEnabled() {
      const auto value = getSetting("artistImages");
      return !value.has_value() || *value != "0";
    }

    void saveArtistImagesEnabled(bool enabled) { setSetting("artistImages", enabled ? "1" : "0"); }

    // Outbound stream URL hint settings (Phase C): defaults mirror the
    // documented mpd.conf httpd example (port 8000, path mpd.flac).
    unsigned loadStreamPortSetting() {
      const auto value = getSetting("mpd.streamPort");
      return value.has_value() ? parseMpdPort(*value).value_or(8000) : 8000;
    }

    std::string loadStreamPathSetting() {
      const auto value = getSetting("mpd.streamPath");
      if (!value.has_value()) {
        return "mpd.flac";
      }
      std::string path = trimField(*value);
      while (!path.empty() && path.front() == '/') {
        path.erase(path.begin());
      }
      return path.empty() ? "mpd.flac" : path;
    }

    bool loadLocalStreamPlaybackSetting() {
      // Opt-in: local stream listening is OFF unless explicitly saved
      // on, so connecting to a server with a stream output enabled
      // never starts sound on this machine uninvited.
      const auto value = getSetting("stream.localPlayback");
      return value.has_value() && *value != "0";
    }

    std::string envOrEmpty(const char* name); // defined below

    BackendKind backendKindFromSetting() {
      const auto value = getSetting("backend.kind");
      if (value.has_value() && *value == "local") {
        return BackendKind::Local;
      }
      if (value.has_value() && *value == "mock" && g_debugMode) {
        // The demo library is a debug-mode source only; a persisted
        // "mock" selection from older builds falls back to MPD.
        return BackendKind::Mock;
      }
      return BackendKind::Mpd;
    }

    const char* backendKindName(BackendKind kind) {
      switch (kind) {
      case BackendKind::Local:
        return "local";
      case BackendKind::Mock:
        return "mock";
      case BackendKind::Mpd:
        return "mpd";
      }
      return "mpd";
    }

    std::string expandHomePath(const std::string& raw) {
      std::string path = trimField(raw);
      if (path.empty()) {
        const std::string home = envOrEmpty("HOME");
        return home.empty() ? std::string("Music") : (std::filesystem::path(home) / "Music").string();
      }
      if (path == "~") {
        return envOrEmpty("HOME");
      }
      if (path.starts_with("~/")) {
        return envOrEmpty("HOME") + path.substr(1);
      }
      return path;
    }

    std::string loadLocalMusicDirSetting() {
      return expandHomePath(getSetting("local.musicDir").value_or(""));
    }

    std::unique_ptr<IMusicBackend> makeBackendForKind(BackendKind kind) {
      switch (kind) {
      case BackendKind::Local:
        return std::make_unique<LocalBackend>();
      case BackendKind::Mock:
        return std::make_unique<MockBackend>();
      case BackendKind::Mpd:
        return std::make_unique<MpdBackend>();
      }
      return std::make_unique<MpdBackend>();
    }

    // Stepped grid tile sizes (Luciole zoom ladder idea, adapted to
    // Sirinia tile widths). Index 2 is the historical default.
    float gridCellWidthForStep(int step) {
      static constexpr float kSteps[] = {110.0F, 130.0F, 150.0F, 180.0F, 210.0F, 250.0F, 300.0F};
      const int clamped = std::clamp(step, 0, static_cast<int>(std::size(kSteps)) - 1);
      return kSteps[static_cast<std::size_t>(clamped)];
    }

    const char* sortSettingKey(Page page) {
      switch (page) {
      case Page::Albums:
        return "sort.albums";
      case Page::Artists:
        return "sort.artists";
      case Page::Tracks:
        return "sort.tracks";
      case Page::Playlists:
        return "sort.playlists";
      case Page::Folders:
        return "sort.folders";
      default:
        return "";
      }
    }

    // (field id, display label) choices offered per page; "name" is the
    // title field on the Folders page.
    std::vector<std::pair<const char*, const char*>> sortFieldsFor(Page page) {
      switch (page) {
      case Page::Albums:
        return {{"title", "Title"}, {"artist", "Artist"}, {"year", "Year"}, {"tracks", "Tracks"}};
      case Page::Artists:
        return {{"name", "Name"}, {"albums", "Albums"}, {"tracks", "Tracks"}};
      case Page::Tracks:
        return {{"title", "Title"}, {"artist", "Artist"}, {"album", "Album"},
                {"year", "Year"},   {"genre", "Genre"},   {"duration", "Duration"}};
      case Page::Playlists:
        return {{"name", "Name"}, {"tracks", "Tracks"}, {"modified", "Modified"}};
      case Page::Folders:
        return {{"name", "Name"}, {"duration", "Duration"}};
      default:
        return {};
      }
    }

    bool samePlaylistInfo(const PlaylistInfo& a, const PlaylistInfo& b) {
      return a.name == b.name && a.lastModified == b.lastModified && a.trackCount == b.trackCount;
    }

    bool samePlaylistInfos(const std::vector<PlaylistInfo>& a, const std::vector<PlaylistInfo>& b) {
      if (a.size() != b.size()) {
        return false;
      }
      for (std::size_t i = 0; i < a.size(); ++i) {
        if (!samePlaylistInfo(a[i], b[i])) {
          return false;
        }
      }
      return true;
    }

    const PlaylistInfo* findPlaylistInfo(const std::vector<PlaylistInfo>& infos, const std::string& name) {
      for (const PlaylistInfo& info : infos) {
        if (info.name == name) {
          return &info;
        }
      }
      return nullptr;
    }

    // Filtered+sorted copy of one folder listing level (search query +
    // folders sort), shared by the main Folders list and Miller columns.
    void filterFolderListingInto(const FolderListing& src, const std::vector<std::size_t>& srcCounts,
                                 const std::string& query, const SortSpec& sort, FolderListing& out,
                                 std::vector<std::size_t>& outCounts) {
      const auto matches = [](std::string_view text, const std::string& q) {
        return q.empty() || containsSearchText(text, q);
      };
      out.path = src.path;
      out.subfolders.clear();
      outCounts.clear();
      for (std::size_t i = 0; i < src.subfolders.size(); ++i) {
        const std::string& subfolder = src.subfolders[i];
        if (matches(subfolder, query) || matches(folderDisplayName(subfolder), query)) {
          out.subfolders.push_back(subfolder);
          outCounts.push_back(i < srcCounts.size() ? srcCounts[i] : 0);
        }
      }
      out.tracks.clear();
      for (const auto& track : src.tracks) {
        if (trackMatchesQuery(track, query)) {
          out.tracks.push_back(track);
        }
      }
      if (!sort.field.empty()) {
        std::vector<std::pair<std::string, std::size_t>> folders;
        folders.reserve(out.subfolders.size());
        for (std::size_t i = 0; i < out.subfolders.size(); ++i) {
          folders.emplace_back(out.subfolders[i], i < outCounts.size() ? outCounts[i] : 0);
        }
        std::stable_sort(folders.begin(), folders.end(), [&sort](const auto& a, const auto& b) {
          return sortLess(ciCompare(folderDisplayName(a.first), folderDisplayName(b.first)), sort.descending);
        });
        out.subfolders.clear();
        outCounts.clear();
        for (auto& [path, count] : folders) {
          out.subfolders.push_back(path);
          outCounts.push_back(count);
        }
        sortTrackList(out.tracks, sort);
      }
    }

    float loadSidebarWidthSetting() {
      if (const auto value = getSetting("sidebarWidth")) {
        try {
          const float width = std::stof(*value);
          if (width >= 48.0F && width <= 160.0F) {
            return width;
          }
        } catch (const std::exception&) {
        }
      }
      return 48.0F;
    }

    // Artwork cache keys are per-track (the track URI), not per-album:
    // compilations can carry a different embedded cover per track, and
    // an album-keyed cache would show whichever cover was fetched first
    // for every track of the album. Album displays use their first
    // track's art.
    std::string artKeyForTrack(const Track& track) { return track.uri; }

    std::string artKeyForAlbum(const Album& album) {
      return album.tracks.empty() ? album.key : album.tracks.front().uri;
    }

    std::filesystem::path localPathForTrack(const Track& track) {
      if (!track.realUri.empty()) {
        return track.realUri;
      }
      if (track.uri.empty() || track.uri.contains("://")) {
        return {};
      }
      std::filesystem::path musicDir;
      if (const char* env = std::getenv("MPD_MUSIC_DIR"); env != nullptr && env[0] != '\0') {
        musicDir = env;
      } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        musicDir = std::filesystem::path(home) / "Music";
      } else {
        return {};
      }
      return musicDir / track.uri;
    }

    bool showTrackInFileManager(const Track& track) {
      const std::filesystem::path path = localPathForTrack(track);
      std::error_code ec;
      if (path.empty() || !std::filesystem::is_regular_file(path, ec)) {
        return false;
      }
      std::string quoted = "'";
      for (const char c : path.parent_path().string()) {
        if (c == '\'') {
          quoted += "'\\''";
        } else {
          quoted += c;
        }
      }
      quoted += "'";
      return std::system(("xdg-open " + quoted + " >/dev/null 2>&1 &").c_str()) == 0;
    }

    void saveSidebarWidthSetting(float width) {
      setSetting("sidebarWidth", std::to_string(static_cast<int>(width + 0.5F)));
    }

    // --- MPD endpoint resolution -------------------------------------
    // Precedence: environment (MPD_HOST/MPD_PORT/MPD_PASSWORD, the
    // long-standing launch configuration) > saved GUI settings
    // (mpd.host/mpd.port/mpd.password set by the setup dialog) >
    // localhost:6600. The environment wins so sandbox/test launches
    // keep working unchanged after a GUI connection is saved; the UI
    // shows which source is effective.
    std::optional<MpdEndpoint> savedMpdEndpoint() {
      const auto host = getSetting("mpd.host");
      if (!host.has_value()) {
        return std::nullopt;
      }
      MpdEndpoint endpoint;
      endpoint.host = *host;
      endpoint.password = getSetting("mpd.password").value_or("");
      if (isMpdSocketHost(endpoint.host)) {
        endpoint.port = 0;
      } else if (const auto port = getSetting("mpd.port")) {
        endpoint.port = parseMpdPort(*port).value_or(6600);
      }
      return endpoint;
    }

    std::optional<MpdEndpoint> envMpdEndpoint() {
      const char* host = std::getenv("MPD_HOST");
      const char* port = std::getenv("MPD_PORT");
      const char* password = std::getenv("MPD_PASSWORD");
      const bool hostSet = host != nullptr && host[0] != '\0';
      const bool portSet = port != nullptr && port[0] != '\0';
      const bool passwordSet = password != nullptr && password[0] != '\0';
      if (!hostSet && !portSet && !passwordSet) {
        return std::nullopt;
      }
      MpdEndpoint endpoint;
      if (hostSet) {
        endpoint.host = host;
      }
      if (portSet) {
        endpoint.port = parseMpdPort(port).value_or(6600);
      }
      if (passwordSet) {
        endpoint.password = password;
      }
      if (isMpdSocketHost(endpoint.host)) {
        endpoint.port = 0;
      }
      return endpoint;
    }

    ResolvedMpdEndpoint resolveMpdEndpointFromSettings() {
      return resolveMpdEndpoint(savedMpdEndpoint(), envMpdEndpoint());
    }

    void saveMpdEndpointSettings(const MpdEndpoint& endpoint) {
      setSetting("mpd.host", endpoint.host);
      setSetting("mpd.port", std::to_string(endpoint.port));
      setSetting("mpd.password", endpoint.password);
      setSetting("mpd.setupDone", "1");
    }

    // Generic backend configuration for the active MPD endpoint
    // (single connection string; see BackendConfig).
    BackendConfig backendConfigFor(const MpdEndpoint& endpoint) {
      return BackendConfig{.endpoint = connectionStringForEndpoint(endpoint), .password = endpoint.password};
    }

    std::string envOrEmpty(const char* name) {
      const char* value = std::getenv(name);
      return value != nullptr ? value : "";
    }


    constexpr std::uint32_t kAllBindingMods = KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super | KeyMod::Shift;
    constexpr std::uint32_t kStrictBindingMods = KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super;

    const char* settingKeyFor(KeyAction action) {
      switch (action) {
      case KeyAction::TogglePause: return "bind.togglePause";
      case KeyAction::Next: return "bind.next";
      case KeyAction::Previous: return "bind.previous";
      case KeyAction::GlobalSearch: return "bind.globalSearch";
      case KeyAction::Back: return "bind.back";
      case KeyAction::Undo: return "bind.undo";
      case KeyAction::Redo: return "bind.redo";
      }
      return "bind.unknown";
    }

    std::string keysymName(std::uint32_t sym) {
      char buffer[64]{};
      const int length = xkb_keysym_get_name(sym, buffer, sizeof(buffer));
      return length > 0 ? std::string(buffer, static_cast<std::size_t>(length)) : std::string{};
    }

    std::string formatBinding(const KeyBinding& binding) {
      std::string out;
      const auto add = [&out](const std::string& part) {
        if (!out.empty()) {
          out.push_back('+');
        }
        out += part;
      };
      if ((binding.mods & KeyMod::Ctrl) != 0) {
        add("ctrl");
      }
      if ((binding.mods & KeyMod::Alt) != 0) {
        add("alt");
      }
      if ((binding.mods & KeyMod::Super) != 0) {
        add("super");
      }
      if ((binding.mods & KeyMod::Shift) != 0) {
        add("shift");
      }
      std::string name = keysymName(binding.sym);
      if (name.empty()) {
        name = std::format("0x{:x}", binding.sym);
      }
      add(name);
      return out;
    }

    KeyBinding parseBinding(const std::string& text) {
      KeyBinding binding;
      std::size_t start = 0;
      while (start <= text.size()) {
        const std::size_t plus = text.find('+', start);
        const std::string token =
            text.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        std::string lower = token;
        for (auto& c : lower) {
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (lower == "ctrl") {
          binding.mods |= KeyMod::Ctrl;
        } else if (lower == "alt") {
          binding.mods |= KeyMod::Alt;
        } else if (lower == "super") {
          binding.mods |= KeyMod::Super;
        } else if (lower == "shift") {
          binding.mods |= KeyMod::Shift;
        } else if (!token.empty()) {
          if (token.starts_with("0x") || token.starts_with("0X")) {
            int value = 0;
            const auto* begin = token.data() + 2;
            const auto* end = token.data() + token.size();
            const auto [ptr, ec] = std::from_chars(begin, end, value, 16);
            if (ec == std::errc{} && ptr == end) {
              binding.sym = static_cast<std::uint32_t>(value);
            }
          } else {
            binding.sym = static_cast<std::uint32_t>(xkb_keysym_from_name(token.c_str(), XKB_KEYSYM_CASE_INSENSITIVE));
          }
        }
        if (plus == std::string::npos) {
          break;
        }
        start = plus + 1;
      }
      return binding;
    }

    bool isModifierKeysym(std::uint32_t sym) {
      switch (sym) {
      case XKB_KEY_Shift_L:
      case XKB_KEY_Shift_R:
      case XKB_KEY_Control_L:
      case XKB_KEY_Control_R:
      case XKB_KEY_Alt_L:
      case XKB_KEY_Alt_R:
      case XKB_KEY_Super_L:
      case XKB_KEY_Super_R:
      case XKB_KEY_Meta_L:
      case XKB_KEY_Meta_R:
      case XKB_KEY_Caps_Lock:
        return true;
      default:
        return false;
      }
    }
  }

  void enableDebugMode() {
    g_debugMode = true;
    g_debugSettings.clear();
  }

  bool debugModeEnabled() { return g_debugMode; }

  std::filesystem::path siriniaConfigDir() { return configDir(); }

  Application::Application() : m_selectDropdown(m_wayland, m_renderContext) {
    m_browseKind = backendKindFromSetting();
    m_localMusicDir = loadLocalMusicDirSetting();
    m_localDirText = m_localMusicDir;
    m_browseOwned = makeBackendForKind(m_browseKind);
    m_worker = m_browseOwned.get();
    m_playbackWorker = m_worker;
    m_playbackKind = m_browseKind;
    m_backendCapabilities = m_worker->capabilities();
    m_playbackCapabilities = m_backendCapabilities;
    m_streamPlayer = std::make_unique<LocalStreamPlayer>();
    m_albumAdapter = std::make_unique<AlbumGridAdapter>();
    m_albumAdapter->artPathFor = [this](const Album& album) { return artPathFor(album); };
    m_albumAdapter->onNeedsArtwork = [this](const Album& album) { requestArtworkFor(album); };
    m_albumAdapter->onActivateAlbum = [this](std::size_t index) { openAlbumAt(index); };
    m_albumAdapter->onPlayAlbum = [this](const std::vector<std::string>& uris, bool isCurrentAlbum, bool isPlaying) {
      if (isCurrentAlbum) {
        // Pause when playing, resume when paused (toggle semantics).
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->togglePause();
        }
      } else if (!uris.empty()) {
        clearQueueUndo();
        playBrowseContext(uris, 0);
      }
    };

    m_listAdapter = std::make_unique<TrackListAdapter>();
    m_listAdapter->onPlayTrack = [this](const Track& track, int position) { playTrackInContext(track, position); };
    m_listAdapter->onPlayQueuePos = [this](int pos) { playQueuePosition(pos); };
    m_listAdapter->onDeleteQueuePos = [this](int pos) { deleteQueuePosition(pos); };
    m_listAdapter->onMoveQueuePos = [this](int from, int to) { moveQueuePosition(from, to); };
    m_listAdapter->onMovePlaylistTrack = [this](int from, int to) { moveInPlaylist(m_selectedPlaylist, from, to); };
    m_listAdapter->onOpenArtist = [this](const std::string& name) { openArtist(name); };
    m_listAdapter->onPlayArtist = [this](const std::string& name) { playArtist(name); };
    m_listAdapter->onPlayPlaylist = [this](const std::string& name) { clearQueueUndo(); playBrowsePlaylist(name); };
    m_listAdapter->onShowTrackMenu = [this](const Track& track, int queuePos, Node* anchor, float offX, float offY) {
      showTrackMenu(anchor, offX, offY, track, queuePos);
    };
    m_listAdapter->onShowAlbumMenu = [this](const Album* album, Node* anchor, float offX, float offY) {
      if (album != nullptr) {
        showAlbumMenu(anchor, offX, offY, *album);
      }
    };
    m_listAdapter->onShowArtistMenu = [this](const std::string& name, Node* anchor, float offX, float offY) {
      showArtistMenu(anchor, offX, offY, name);
    };
    m_listAdapter->onShowPlaylistMenu = [this](const std::string& name, Node* anchor, float offX, float offY) {
      showPlaylistMenu(anchor, offX, offY, name);
    };
    m_listAdapter->onShowFolderMenu = [this](const std::string& path, Node* anchor, float offX, float offY) {
      showFolderMenu(anchor, offX, offY, path);
    };
    m_listAdapter->onPlayAlbumUris = [this](const std::vector<std::string>& uris) {
      if (!uris.empty()) {
        clearQueueUndo();
        playBrowseContext(uris, 0);
      }
    };
    m_listAdapter->onToggleAlbum = [this](const std::string& albumKey) { toggleAlbumCollapsed(albumKey); };
    m_listAdapter->onOpenAlbum = [this](const std::string& albumKey, bool fromArtist) {
      m_selectedAlbumKey = albumKey;
      m_albumOpenedFromArtist = fromArtist;
      m_albumDetailScrollState = ScrollViewState{};
      m_page = Page::AlbumDetail;
      requestRebuild();
    };
    m_listAdapter->onOpenPlaylist = [this](const std::string& name) { openPlaylist(name); };
    m_listAdapter->onOpenFolder = [this](const std::string& path) { openFolder(path); };
    m_listAdapter->onPlayFolder = [this](const std::string& path) { clearQueueUndo(); playBrowseFolder(path); };
    m_listAdapter->artPathForTrack = [this](const Track& track) { return artPathForTrack(track); };
    m_listAdapter->onNeedsArtworkForTrack = [this](const Track& track) { requestArtworkForTrack(track); };
    m_listAdapter->artPathForArtist = [this](const std::string& name) { return artPathForArtist(name); };
    m_listAdapter->onNeedsArtistArtwork = [this](const std::string& name) { requestArtistArtwork(name); };

    m_entityGridAdapter = std::make_unique<EntityGridAdapter>();
    m_entityGridAdapter->onOpenArtist = [this](const std::string& name) { openArtist(name); };
    m_entityGridAdapter->onPlayArtist = [this](const std::string& name) { playArtist(name); };
    m_entityGridAdapter->onOpenPlaylist = [this](const std::string& name) { openPlaylist(name); };
    m_entityGridAdapter->onPlayPlaylist = [this](const std::string& name) { clearQueueUndo(); playBrowsePlaylist(name); };
    m_entityGridAdapter->onPlayTrack = [this](const Track& track, int position) { playTrackInContext(track, position); };
    m_entityGridAdapter->onOpenFolder = [this](const std::string& path) { openFolder(path); };
    m_entityGridAdapter->onPlayFolder = [this](const std::string& path) { clearQueueUndo(); playBrowseFolder(path); };
    m_entityGridAdapter->artPathForTrack = [this](const Track& track) { return artPathForTrack(track); };
    m_entityGridAdapter->onNeedsArtworkForTrack = [this](const Track& track) { requestArtworkForTrack(track); };
    m_entityGridAdapter->artPathForArtist = [this](const std::string& name) { return artPathForArtist(name); };
    m_entityGridAdapter->onNeedsArtistArtwork = [this](const std::string& name) { requestArtistArtwork(name); };

    const auto activationGate = [this](const std::string& key) { return activationAllowed(key); };
    m_albumAdapter->activationGate = activationGate;
    m_entityGridAdapter->activationGate = activationGate;
    m_listAdapter->activationGate = activationGate;

    m_albumAdapter->onShowAlbumMenu = [this](const Album* album, Node* anchor, float offX, float offY) {
      if (album != nullptr) {
        showAlbumMenu(anchor, offX, offY, *album);
      }
    };
    m_entityGridAdapter->onShowArtistMenu = [this](const std::string& name, Node* anchor, float offX, float offY) {
      showArtistMenu(anchor, offX, offY, name);
    };
    m_entityGridAdapter->onShowPlaylistMenu = [this](const std::string& name, Node* anchor, float offX, float offY) {
      showPlaylistMenu(anchor, offX, offY, name);
    };
    m_entityGridAdapter->onShowFolderMenu = [this](const std::string& path, Node* anchor, float offX, float offY) {
      showFolderMenu(anchor, offX, offY, path);
    };
    m_entityGridAdapter->onShowTrackMenu = [this](const Track& track, int queuePos, Node* anchor, float offX,
                                                  float offY) { showTrackMenu(anchor, offX, offY, track, queuePos); };

    const auto iconPathFor = [this](const std::string& name, int targetSize) {
      return themeIconPath(name, targetSize);
    };
    m_listAdapter->iconPathFor = iconPathFor;
    m_entityGridAdapter->iconPathFor = iconPathFor;

    // Miller column adapters: clones of the main list adapter with
    // per-column folder-open / track-play context.
    for (std::size_t i = 0; i < m_millerListAdapters.size(); ++i) {
      auto clone = std::make_unique<TrackListAdapter>(*m_listAdapter);
      clone->trackColumns = nullptr;
      clone->selectedKey.clear();
      clone->focusIndex.reset();
      clone->boundRows.clear();
      clone->contextSelectedRow = nullptr;
      const std::size_t column = i;
      clone->onOpenFolder = [this, column](const std::string& path) {
        openMillerFolder(static_cast<int>(column), path);
      };
      clone->onPlayTrack = [this, column](const Track& track, int position) {
        if (column < m_millerLevels.size()) {
          m_folderPath = m_millerLevels[column].path;
        }
        playTrackInContext(track, position);
      };
      m_millerListAdapters[i] = std::move(clone);
    }
    m_artistImagesEnabled = loadArtistImagesEnabled();
    m_artistArtwork.setEnabled(m_artistImagesEnabled);
    m_sidebarWidth = loadSidebarWidthSetting();
    m_appearanceMode = getSetting("appearance.mode").value_or("auto");
    m_appearanceBuiltin = getSetting("appearance.builtin").value_or("Ayu");
    m_appearanceCustom = getSetting("appearance.custom").value_or("");
    m_customColors.clear();
    for (const auto& def : customColorRoles()) {
      if (const auto value = getSetting(def.settingKey); value.has_value() && !value->empty()) {
        m_customColors[def.role] = *value;
      }
    }
    m_windowControls = getSetting("appearance.windowControls").value_or("0") == "1";
    m_appearanceScheme = getSetting("appearance.scheme").value_or("auto");
    m_reduceAnimations = getSetting("appearance.reduceAnimations").value_or("0") == "1";
    MotionService::instance().setEnabled(!m_reduceAnimations);
    if (const auto radius = getSetting("appearance.cornerRadius"); radius.has_value()) {
      try {
        Style::setCornerRadiusScale(std::clamp(std::stof(*radius), 0.5F, 2.0F));
      } catch (const std::exception&) {
      }
    }
    std::weak_ptr<void> artistGuard = m_aliveGuard;
    m_artistArtwork.setCallback([this, guard = artistGuard](ArtistArtworkUpdate update) mutable {
      DeferredCall::callLater([this, guard, update = std::move(update)]() mutable {
        if (guard.expired()) {
          return;
        }
        applyArtistArtwork(std::move(update));
      });
    });
    m_nextRefresh = std::chrono::steady_clock::now() + kRefreshInterval;
    if (const char* startPage = std::getenv("MPDPLAYER_START_PAGE"); startPage != nullptr) {
      const std::string_view name = startPage;
      if (name == "Artists") {
        m_page = Page::Artists;
      } else if (name == "Tracks") {
        m_page = Page::Tracks;
      } else if (name == "Playlists") {
        m_page = Page::Playlists;
      } else if (name == "Folders") {
        m_page = Page::Folders;
      } else if (name == "Queue") {
        m_page = Page::Queue;
      } else if (name == "Settings") {
        m_settingsDialogOpen = true;
        m_settingsDialogJustOpened = true;
      } else if (name == "NowPlaying") {
        m_page = Page::NowPlaying;
      }
    }
    if (const char* album = std::getenv("MPDPLAYER_TEST_OPEN_ALBUM"); album != nullptr && album[0] != '\0') {
      m_testOpenAlbum = album;
      m_page = Page::AlbumDetail;
    }
    if (const char* artist = std::getenv("MPDPLAYER_TEST_ARTIST"); artist != nullptr && artist[0] != '\0') {
      m_testArtist = artist;
    }
    if (const char* playlist = std::getenv("MPDPLAYER_TEST_PLAYLIST"); playlist != nullptr && playlist[0] != '\0') {
      m_testPlaylist = playlist;
    }
    if (std::getenv("MPDPLAYER_TEST_OUTPUTS_POPUP") != nullptr) {
      m_testOutputsPopup = true;
    }
    if (std::getenv("MPDPLAYER_TEST_SOURCE_MENU") != nullptr) {
      m_testSourceMenu = true;
    }
    if (const char* folder = std::getenv("MPDPLAYER_TEST_FOLDER"); folder != nullptr && folder[0] != '\0') {
      m_testFolder = folder;
      m_folderPath = folder;
      m_page = Page::Folders;
    }
    // Apply the active palette before the first build; the fallback
    // from main() stays in place when there is none. Appearance
    // settings (Settings -> Appearance) override the shell source
    // (Noctalia or Pollen; "auto" follows the running session shell).
    m_paletteWatcher.setAppearanceProvider([this] {
      AppearanceRequest request;
      if (m_appearanceMode == "pollen") {
        request.mode = AppearanceRequest::Mode::Pollen;
      } else if (m_appearanceMode == "system") {
        request.mode = AppearanceRequest::Mode::System;
      } else if (m_appearanceMode == "builtin") {
        request.mode = AppearanceRequest::Mode::Builtin;
        request.builtin = m_appearanceBuiltin;
      } else if (m_appearanceMode == "custom") {
        request.mode = AppearanceRequest::Mode::Custom;
        if (!m_appearanceCustom.empty()) {
          request.customPath = configDir() / "palettes" /
              (m_appearanceCustom.ends_with(".json") ? m_appearanceCustom : m_appearanceCustom + ".json");
        }
      } else if (m_appearanceMode == "noctalia") {
        request.mode = AppearanceRequest::Mode::Noctalia;
      } else {
        request.mode = AppearanceRequest::Mode::ShellAuto;
      }
      // Key-color overrides only apply to the user's own Custom
      // palette; shell-driven modes keep the shell colors and
      // builtin palettes are offered complete. While previewing,
      // the staged set replaces the stored one until kept/reverted.
      if (m_appearanceMode == "custom") {
        const auto& overrides = m_customPreview.has_value() ? *m_customPreview : m_customColors;
        for (const auto& [role, hex] : overrides) {
          if (!hex.empty()) {
            request.roleOverrides.emplace_back(role, hex);
          }
        }
      }
      switch (m_portalAppearance.scheme()) {
      case PortalColorScheme::Light: request.portalLight = true; break;
      case PortalColorScheme::Dark: request.portalLight = false; break;
      case PortalColorScheme::NoPreference: break;
      }
      if (m_appearanceScheme == "light") {
        request.systemLight = true;
      } else if (m_appearanceScheme == "dark") {
        request.systemLight = false;
      }
      return request;
    });
    m_portalAppearance.start();
    m_paletteWatcher.poll();
    m_searchHistory = loadSearchHistoryFile();
    for (const KeyAction action : {KeyAction::TogglePause, KeyAction::Next, KeyAction::Previous,
                                   KeyAction::GlobalSearch, KeyAction::Back, KeyAction::Undo, KeyAction::Redo}) {
      if (const auto saved = getSetting(settingKeyFor(action))) {
        const KeyBinding parsed = parseBinding(*saved);
        if (parsed.sym != 0) {
          bindingRef(action) = parsed;
        }
      }
    }
    if (const auto saved = getSetting("view.albums")) {
      m_albumsListView = *saved == "list";
    }
    if (const auto saved = getSetting("view.artists")) {
      m_artistsGridView = *saved == "grid";
    }
    if (const auto saved = getSetting("view.playlists")) {
      m_playlistsGridView = *saved == "grid";
    }
    if (const auto saved = getSetting("view.folders")) {
      m_foldersViewMode = *saved == "grid" ? 0 : *saved == "miller" ? 2 : 1;
    }
    const auto loadSort = [](const char* key, SortSpec& spec) {
      if (const auto saved = getSetting(key)) {
        const std::size_t colon = saved->rfind(':');
        if (colon != std::string::npos) {
          spec.field = saved->substr(0, colon);
          spec.descending = saved->substr(colon + 1) == "desc";
        }
      }
    };
    loadSort(sortSettingKey(Page::Albums), m_albumsSort);
    loadSort(sortSettingKey(Page::Artists), m_artistsSort);
    loadSort(sortSettingKey(Page::Tracks), m_tracksSort);
    loadSort(sortSettingKey(Page::Playlists), m_playlistsSort);
    loadSort(sortSettingKey(Page::Folders), m_foldersSort);
    m_trackColumns = defaultTrackColumns();
    if (const auto saved = getSetting("columns.tracks")) {
      // Legacy drag-written widths are discarded (they could leave
      // every column clamped at the old 56px drag minimum, squeezing
      // the table into the left edge); only the saved column ORDER
      // is honored, widths come from the defaults (flex columns
      // expand to fill, like the Albums/Artists lists).
      std::vector<std::string> savedOrder;
      std::size_t start = 0;
      while (start <= saved->size()) {
        const std::size_t comma = saved->find(',', start);
        const std::string entry = saved->substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const std::size_t colon = entry.rfind(':');
        if (colon != std::string::npos) {
          savedOrder.push_back(entry.substr(0, colon));
        }
        if (comma == std::string::npos) {
          break;
        }
        start = comma + 1;
      }
      const auto savedIndex = [&savedOrder](const std::string& id) {
        for (std::size_t i = 0; i < savedOrder.size(); ++i) {
          if (savedOrder[i] == id) {
            return i;
          }
        }
        return savedOrder.size();
      };
      std::stable_sort(m_trackColumns.begin(), m_trackColumns.end(), [&savedIndex](const TrackColumnDef& a,
                                                                                   const TrackColumnDef& b) {
        return savedIndex(a.id) < savedIndex(b.id);
      });
    }
    m_listAdapter->trackColumns = &m_trackColumns;
    if (const auto saved = getSetting("view.gridZoom")) {
      try {
        m_gridZoomStep = std::clamp(std::stoi(*saved), 0, 6);
      } catch (const std::exception&) {
      }
    }
    if (const auto saved = getSetting("sidebar.hidden")) {
      static constexpr std::pair<const char*, Page> kNavNames[] = {
          {"Albums", Page::Albums},
          {"Artists", Page::Artists},
          {"Tracks", Page::Tracks},
          {"Folders", Page::Folders},
          {"Playlists", Page::Playlists},
      };
      std::size_t start = 0;
      while (start <= saved->size()) {
        const std::size_t comma = saved->find(',', start);
        const std::string name = saved->substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        for (const auto& [label, page] : kNavNames) {
          if (name == label) {
            m_hiddenNavPages.insert(page);
          }
        }
        if (comma == std::string::npos) {
          break;
        }
        start = comma + 1;
      }
    }
  }

  Application::~Application() {
    Input::setTextClipboard(nullptr);
    m_clipboard.reset();
    if (m_mpris != nullptr) {
      m_mpris->stop();
    }
    if (m_surface != nullptr) {
      m_inputDispatcher.pointerLeave();
      m_inputDispatcher.setSceneRoot(nullptr);
      m_surface->setSceneRoot(nullptr);
    }
    m_sceneRoot.reset();
    m_surface.reset();
    stopAllWorkers();
  }

  int Application::run() {
    initLogFile();
    initLogLevelFromEnvironment();
    if (!g_debugMode) {
      migrateLegacyStateDir();
    }
    kLog.info("sirinia {} starting", SIRINIA_VERSION);
    if (g_debugMode) {
      kLog.info("debug mode: fresh in-memory configuration, nothing is persisted");
    }

    if (!m_wayland.connect()) {
      kLog.error("failed to connect to Wayland display");
      return 1;
    }
    if (!m_wayland.hasXdgShell()) {
      kLog.error("compositor does not provide xdg-shell");
      return 1;
    }
    // Clipboard transport for text fields (Ctrl+V paste etc.).
    m_clipboard = std::make_unique<WaylandClipboard>(m_wayland);
    Input::setTextClipboard(m_clipboard.get());

    m_glShared.initialize(m_wayland.display(), true);
    m_renderContext.initialize(m_glShared);
    m_renderContext.setAsyncTextureCache(&m_asyncTextures);
    if (!m_glShared.hasSharedContext()) {
      m_asyncTextures.setMakeCurrentCallback([this] { m_renderContext.backend().makeCurrentNoSurface(); });
    }
    m_asyncTextures.initialize(m_glShared.hasSharedContext() ? &m_glShared : nullptr);
    // Palette was applied in the constructor; push it into
    // FollowsColorScheme icon themes before the first icon decodes.
    applyIconColorScheme();

    attachWorkerCallback(m_worker);
    // Resolve the effective MPD endpoint (env > saved > default) and
    // hand it to the worker before it starts. On a first launch (no
    // completed onboarding and no legacy setup state) the onboarding
    // wizard opens over the UI instead of the old MPD-only dialog.
    m_mpdEndpoint = resolveMpdEndpointFromSettings();
    m_streamPort = loadStreamPortSetting();
    m_streamPortText = std::to_string(m_streamPort);
    m_streamPath = loadStreamPathSetting();
    m_streamPathText = m_streamPath;
    m_localStreamPlayback = loadLocalStreamPlaybackSetting();
    if (m_browseKind == BackendKind::Mpd) {
      m_worker->configureBackend(backendConfigFor(m_mpdEndpoint.endpoint));
    } else if (m_browseKind == BackendKind::Local) {
      m_worker->configureBackend(BackendConfig{.endpoint = m_localMusicDir, .password = ""});
    } else {
      m_worker->configureBackend(BackendConfig{});
    }
    kLog.info("backend {} capabilities: playlists={} outputs={} folders={} rescan={} artwork={} lyrics={}",
              backendKindName(m_browseKind), m_backendCapabilities.playlists, m_backendCapabilities.outputs,
              m_backendCapabilities.folders, m_backendCapabilities.rescan, m_backendCapabilities.artwork,
              m_backendCapabilities.lyrics);
    kLog.info("MPD endpoint {} ({})", displayMpdEndpoint(m_mpdEndpoint.endpoint),
              m_mpdEndpoint.source == MpdEndpointSource::Environment    ? "environment"
              : m_mpdEndpoint.source == MpdEndpointSource::Gui          ? "saved settings"
                                                                        : "default");
    {
      const bool suppressed = std::getenv("MPDPLAYER_NO_SETUP_DIALOG") != nullptr ||
          std::getenv("MPDPLAYER_START_PAGE") != nullptr;
      const bool forcedMpdSetup = std::getenv("MPDPLAYER_FORCE_MPD_SETUP") != nullptr;
      // Onboarding is done once the wizard finished, or implicitly for
      // installs predating it (any legacy setup/connection record).
      // In --debug the in-memory settings are empty by definition, so
      // the wizard shows (env endpoints only prefill it).
      const bool onboardingDone = getSetting("onboarding.done").value_or("") == "1" ||
          getSetting("mpd.setupDone").value_or("") == "1" || savedMpdEndpoint().has_value() ||
          getSetting("backend.kind").has_value() || getSetting("local.musicDir").has_value() ||
          (!g_debugMode && envMpdEndpoint().has_value());
      if (!suppressed && forcedMpdSetup) {
        m_setupProbe = probeLocalMpd(envOrEmpty("PATH"), envOrEmpty("XDG_RUNTIME_DIR"), envOrEmpty("HOME"));
        kLog.info("forced setup MPD probe: installed={} tcp6600={} socket={}", m_setupProbe.installed,
                  m_setupProbe.tcpResponds, m_setupProbe.socketExists ? m_setupProbe.socketPath : "-");
        openSetupDialog(true);
      } else if (!suppressed && !onboardingDone) {
        openOnboarding();
      }
    }
    if (std::getenv("MPDPLAYER_TEST_PROMPT") != nullptr) {
      promptNewPlaylist();
    }
    m_worker->start();
    m_worker->requestLoad();
    // Sync audio outputs at startup so stream-output state (and
    // local stream playback) is correct without opening Settings.
    if (m_playbackKind == BackendKind::Mpd && m_playbackWorker != nullptr) {
      m_playbackWorker->loadOutputs();
    }
    m_nextPlaylistSync = std::chrono::steady_clock::now() + kPlaylistSyncInterval;
    initMpris();
    if (m_settingsDialogOpen && m_playbackWorker != nullptr) {
      m_playbackWorker->loadOutputs();
    }

    m_wayland.setPointerEventCallback([this](const PointerEvent& event) { onPointerEvent(event); });
    m_wayland.setKeyboardEventCallback([this](const KeyboardEvent& event) { onKeyboardEvent(event); });
    m_inputDispatcher.setHoverChangeCallback(
        [this](InputArea* /*oldArea*/, InputArea* newArea) { onTooltipHoverChanged(newArea); });

    wl_output* output = m_wayland.lastPointerOutput();
    if (output == nullptr && !m_wayland.outputs().empty()) {
      output = m_wayland.outputs().front().output;
    }
    m_output = output;

    m_surface = std::make_unique<SiriniaWindowSurface>(m_wayland);
    m_surface->setUseSSD(!m_windowControls);
    m_surface->setRenderContext(&m_renderContext);
    m_surface->setAnimationManager(&m_animations);
    m_surface->setClosedCallback([this] { m_shutdown = true; });
    m_surface->setOutputChangedCallback([this](wl_output* current) {
      m_output = current;
      requestLayout();
    });
    m_surface->setConfigureCallback([this](std::uint32_t, std::uint32_t) {
      // Titlebar visibility depends on fullscreen state; rebuild when
      // it flips (the decoration listener only requests layout).
      if (m_surface->fullscreen() != m_windowFullscreen) {
        m_windowFullscreen = m_surface->fullscreen();
        requestRebuild();
        return;
      }
      requestLayout();
    });
    m_surface->setPrepareFrameCallback([this](bool needsUpdate, bool needsLayout) {
      prepareFrame(needsUpdate, needsLayout);
    });
    m_surface->setUpdateCallback([] {});
    m_surface->setDebugName("sirinia");

    const ToplevelSurfaceConfig config{
        .width = 1200,
        .height = 800,
        .minWidth = 720,
        .minHeight = 500,
        .title = "Sirinia",
        .appId = "sirinia",
    };
    if (!m_surface->initialize(output, config)) {
      kLog.error("failed to create toplevel window");
      stopAllWorkers();
      return 1;
    }
    m_surface->setOpaque(true);
    m_selectDropdown.setParent(m_surface->xdgSurface(), m_surface->wlSurface(),
                               m_wayland.outputForSurface(m_surface->wlSurface()));

    const auto dispatchPending = [this]() -> int {
      try {
        return wl_display_dispatch_pending(m_wayland.display());
      } catch (const std::exception& e) {
        kLog.error("exception in Wayland handler: {}", e.what());
        return 0;
      }
    };

    while (!m_shutdown) {
      for (auto& fn : DeferredCall::takePending()) {
        if (fn) {
          fn();
        }
      }
      m_portalAppearance.poll();
      if (m_paletteWatcher.poll()) {
        applyIconColorScheme();
        m_rebuildRequested = true;
        requestLayout();
      }

      const auto now = std::chrono::steady_clock::now();
      if (now >= m_nextRefresh) {
        if (m_worker != nullptr) {
          m_worker->requestRefresh();
        }
        if (m_playbackWorker != nullptr && m_playbackWorker != m_worker) {
          m_playbackWorker->requestRefresh();
        }
        m_nextRefresh = now + kRefreshInterval;
      }
      if (m_searchPending && now >= m_searchDeadline) {
        m_searchPending = false;
        rebuildVisibleAlbums();
        applySearchFilters();
      }
      if (m_clearArmed && now >= m_clearArmDeadline) {
        m_clearArmed = false;
        if (m_page == Page::Queue) {
          requestRebuild();
        }
      }
      if (now >= m_nextPlaylistSync) {
        if (m_worker != nullptr) {
          m_worker->requestPlaylistSync();
        }
        m_nextPlaylistSync = now + kPlaylistSyncInterval;
      }
      if (!m_playlistError.empty() && now >= m_playlistErrorDeadline) {
        m_playlistError.clear();
        refreshStatusLabels();
        requestLayout();
      }
      if (m_globalSearchPending && now >= m_globalSearchDeadline) {
        m_globalSearchPending = false;
        applyGlobalSearch();
        rebuildSearchResultsPanel();
      }
      if (m_tooltipPending && now >= m_tooltipDeadline) {
        m_tooltipPending = false;
        showTooltip();
      }
      if (m_tooltipVisible) {
        refreshTooltip();
      }
      // The vendored library never pumps its timers itself: hosts must call
      // tick() and honor pollTimeoutMs(). Without this, the first-frame
      // pending-content poll (and cursor blink / stepper repeat) never fire
      // and a held first frame can leave the window unmapped forever.
      TimerManager::instance().tick();
      while (wl_display_prepare_read(m_wayland.display()) != 0) {
        if (dispatchPending() < 0) {
          m_shutdown = true;
          break;
        }
      }
      if (m_shutdown) {
        break;
      }

      int flushResult = 0;
      do {
        flushResult = wl_display_flush(m_wayland.display());
      } while (flushResult < 0 && errno == EINTR);
      const bool flushBlocked = flushResult < 0 && errno != EAGAIN;
      if (flushResult < 0 && errno != EAGAIN) {
        wl_display_cancel_read(m_wayland.display());
        kLog.error("failed to flush Wayland display");
        break;
      }
      (void)flushBlocked;

      std::vector<pollfd> fds;
      short waylandEvents = POLLIN;
      if (flushResult < 0) {
        waylandEvents = static_cast<short>(waylandEvents | POLLOUT);
      }
      fds.push_back(pollfd{.fd = wl_display_get_fd(m_wayland.display()), .events = waylandEvents, .revents = 0});
      const int deferredFd = DeferredCall::wakeFd();
      std::size_t deferredIndex = fds.size();
      if (deferredFd >= 0) {
        fds.push_back(pollfd{.fd = deferredFd, .events = POLLIN, .revents = 0});
      } else {
        deferredIndex = fds.size();
      }
      const std::size_t asyncStart = fds.size();
      m_asyncTextures.addPollFds(fds);
      const std::size_t streamStart = fds.size();
      if (m_streamPlayer != nullptr) {
        m_streamPlayer->addPollFds(fds);
      }
      const std::size_t clipboardStart = fds.size();
      if (m_clipboard != nullptr) {
        m_clipboard->addPollFds(fds);
      }

      int timeoutMs = 250;
      if (Surface::hasPendingFrameWork() || Surface::hasPendingRenders()) {
        timeoutMs = 0;
      }
      const int timerTimeoutMs = TimerManager::instance().pollTimeoutMs();
      if (timerTimeoutMs >= 0) {
        timeoutMs = std::min(timeoutMs, timerTimeoutMs);
      }
      const int pollResult = ::poll(fds.data(), fds.size(), timeoutMs);
      if (pollResult < 0) {
        wl_display_cancel_read(m_wayland.display());
        if (errno == EINTR) {
          continue;
        }
        kLog.error("poll failed");
        break;
      }

      // Retry a blocked flush now that the socket may be writable again.
      if (flushResult < 0 && (fds[0].revents & POLLOUT) != 0) {
        do {
          flushResult = wl_display_flush(m_wayland.display());
        } while (flushResult < 0 && errno == EINTR);
        if (flushResult < 0 && errno != EAGAIN) {
          wl_display_cancel_read(m_wayland.display());
          kLog.error("failed to flush Wayland display after POLLOUT");
          break;
        }
      }

      const bool waylandReadable = (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0;
      if (waylandReadable) {
        if (wl_display_read_events(m_wayland.display()) < 0) {
          kLog.error("failed to read Wayland events");
          break;
        }
      } else {
        wl_display_cancel_read(m_wayland.display());
      }
      if (dispatchPending() < 0) {
        kLog.error("failed to dispatch Wayland events");
        break;
      }
      if ((fds[0].revents & (POLLHUP | POLLERR)) != 0) {
        kLog.info("Wayland display closed");
        break;
      }

      if (deferredFd >= 0 && deferredIndex < fds.size() && (fds[deferredIndex].revents & POLLIN) != 0) {
        DeferredCall::drainWakeFd();
      }
      bool asyncReady = false;
      for (std::size_t i = asyncStart; i < fds.size(); ++i) {
        if (fds[i].revents != 0) {
          asyncReady = true;
          break;
        }
      }
      if (asyncReady) {
        m_asyncTextures.dispatch(fds, asyncStart);
      }
      bool streamReady = false;
      for (std::size_t i = streamStart; i < fds.size(); ++i) {
        if (fds[i].revents != 0) {
          streamReady = true;
          break;
        }
      }
      if (streamReady && m_streamPlayer != nullptr) {
        m_streamPlayer->dispatchReady(fds, streamStart);
      }
      bool clipboardReady = false;
      for (std::size_t i = clipboardStart; i < fds.size(); ++i) {
        if (fds[i].revents != 0) {
          clipboardReady = true;
          break;
        }
      }
      if (clipboardReady && m_clipboard != nullptr) {
        m_clipboard->dispatchReady(fds, clipboardStart);
      }
      if (m_streamPlayer != nullptr) {
        m_streamPlayer->tick();
      }
      m_folderChooser.pump();

      Surface::drainPendingFrameWork();
      Surface::drainPendingRenders();
    }

    stopAllWorkers();
    if (m_surface != nullptr) {
      m_inputDispatcher.pointerLeave();
      m_inputDispatcher.setSceneRoot(nullptr);
      m_surface->setSceneRoot(nullptr);
    }
    m_sceneRoot.reset();
    m_surface.reset();
    kLog.info("sirinia shutdown");
    return 0;
  }

  void Application::prepareFrame(bool needsUpdate, bool needsLayout) {
    (void)needsUpdate;
    if (m_surface == nullptr) {
      return;
    }
    const std::uint32_t width = m_surface->width();
    const std::uint32_t height = m_surface->height();
    if (width == 0 || height == 0) {
      return;
    }
    m_renderContext.makeCurrent(m_surface->renderTarget());
    m_renderer = &m_surface->renderTarget().renderer();
    if (m_albumAdapter != nullptr) {
      m_albumAdapter->renderer = m_renderer;
    }
    if (m_entityGridAdapter != nullptr) {
      m_entityGridAdapter->renderer = m_renderer;
    }

    const bool firstBuild = m_sceneRoot == nullptr;
    const bool sizeChanged = !firstBuild && (m_lastWidth != width || m_lastHeight != height);
    if (firstBuild || m_rebuildRequested) {
      UiPhaseScope phase(UiPhase::Layout);
      m_inputDispatcher.stashTabFocus();
      buildScene(width, height);
      m_inputDispatcher.restoreStashedTabFocus();
      m_rebuildRequested = false;
    } else if ((needsLayout || sizeChanged) && m_sceneRoot != nullptr) {
      UiPhaseScope phase(UiPhase::Layout);
      const auto w = static_cast<float>(width);
      const auto h = static_cast<float>(height);
      m_sceneRoot->setSize(w, h);
      if (m_background != nullptr) {
        m_background->setSize(w, h);
      }
      if (m_mainColumn != nullptr) {
        m_mainColumn->setSize(w, h);
      }
      m_sceneRoot->layout(*m_renderer);
      syncSidebarHandle();
    }
    m_lastWidth = width;
    m_lastHeight = height;
  }

  void Application::applyWorkerUpdate(WorkerUpdate update, IMusicBackend* sender) {
    const bool isBrowse = sender != nullptr && sender == m_worker;
    const bool isPlayback = sender != nullptr && sender == m_playbackWorker;
    // Browsing and playback may come from different backends (the
    // playback bar keeps showing the playback source while the user
    // browses another). Library-shaped updates follow the browsing
    // sender, Playback/Outputs the playback sender; while aliased
    // both are true and behavior is unchanged. Updates from neither
    // (throwaway endpoint prober) may only carry probe results.
    if (!isBrowse && !isPlayback && update.kind != WorkerUpdate::Kind::ConnectionProbeResult) {
      return;
    }
    switch (update.kind) {
    case WorkerUpdate::Kind::Library: {
      if (!isBrowse) {
        break;
      }
      m_library = std::move(update.library);
      m_artists = summarizeArtists(m_library.albums);
      if (!m_testAlbumApplied && !m_testOpenAlbum.empty()) {
        m_testAlbumApplied = true;
        for (const auto& album : m_library.albums) {
          if (album.title.find(m_testOpenAlbum) != std::string::npos) {
            m_selectedAlbumKey = album.key;
            break;
          }
        }
      }
      if (!m_testAlbumApplied && !m_testArtist.empty()) {
        m_testAlbumApplied = true;
        m_selectedArtist = m_testArtist;
        m_page = Page::ArtistDetail;
      }
      if (!m_testAlbumApplied && !m_testPlaylist.empty()) {
        m_testAlbumApplied = true;
        for (const auto& info : m_library.playlists) {
          if (info.name == m_testPlaylist) {
            openPlaylist(info.name);
            break;
          }
        }
      }
      rebuildVisibleAlbums();
      applySearchFilters();
      rebuildArtistDetail();
      if (!m_selectedArtist.empty() &&
          std::ranges::none_of(m_artists, [this](const ArtistInfo& artist) { return artist.name == m_selectedArtist; })) {
        m_selectedArtist.clear();
        rebuildArtistDetail();
        if (m_page == Page::ArtistDetail) {
          m_page = Page::Artists;
        }
      }
      m_folderCache.clear();
      m_folderRequestedFor.reset();
      m_folderLoaded = false;
      // The open playlist may have been renamed/deleted elsewhere
      // (or by a reload): close its detail instead of showing stale
      // tracks for a playlist that no longer exists under that name.
      if (m_page == Page::PlaylistDetail && !m_selectedPlaylist.empty() &&
          findPlaylistInfo(m_library.playlists, m_selectedPlaylist) == nullptr) {
        m_selectedPlaylist.clear();
        m_playlistTracks.clear();
        m_playlistTracksLoaded = false;
        m_playlistQuery.clear();
        m_visiblePlaylistTracks.clear();
        m_page = Page::Playlists;
      }
      // Playlist mutations (ours post a fresh Library) change the open
      // detail's contents: reload its tracks. Re-mark first so the
      // flags reflect the just-loaded library even if the tracks
      // update raced ahead of it.
      if (m_page == Page::PlaylistDetail && !m_selectedPlaylist.empty() && m_playlistTracksLoaded) {
        markMissingPlaylistTracks(m_playlistTracks, m_library.allTracks);
        rebuildVisiblePlaylistTracks();
        sender->loadPlaylistTracks(m_selectedPlaylist);
      }
      // Missing artwork gets one retry per library load (e.g. after
      // reconnecting once cover files were added); hits stay cached.
      m_artRequested.clear();
      m_artFailed.clear();
      if (m_page == Page::Folders) {
        requestFolderListing(m_folderPath);
      }
      if (m_selectedAlbumKey.empty() == false && findAlbum(m_selectedAlbumKey) == nullptr) {
        m_selectedAlbumKey.clear();
        if (m_page == Page::AlbumDetail) {
          m_page = (m_albumOpenedFromArtist && !m_selectedArtist.empty()) ? Page::ArtistDetail : Page::Albums;
          m_albumOpenedFromArtist = false;
        }
      }
      if (m_globalSearchOpen) {
        applyGlobalSearch();
        rebuildSearchResultsPanel();
      }
      m_rebuildRequested = true;
      if (m_surface != nullptr) {
        m_surface->requestLayout();
      }
      break;
    }
    case WorkerUpdate::Kind::PlaylistMetadata: {
      if (!isBrowse) {
        break;
      }
      // Cross-client stored-playlist sync: replace the playlist
      // list from the targeted metadata fetch. The open detail is
      // reloaded when its playlist changed (or on idle events, which
      // also catch same-second reorders the signature cannot see),
      // and closed when the playlist was renamed/deleted elsewhere.
      const bool changed = !samePlaylistInfos(m_library.playlists, update.playlistInfos);
      const std::string selected = m_selectedPlaylist;
      std::optional<PlaylistInfo> oldSelected;
      if (!selected.empty()) {
        if (const PlaylistInfo* info = findPlaylistInfo(m_library.playlists, selected)) {
          oldSelected = *info;
        }
      }
      m_library.playlists = std::move(update.playlistInfos);
      bool selectedGone = false;
      bool selectedChanged = false;
      if (!selected.empty()) {
        const PlaylistInfo* info = findPlaylistInfo(m_library.playlists, selected);
        if (info == nullptr) {
          selectedGone = true;
        } else if (oldSelected.has_value() && !samePlaylistInfo(*oldSelected, *info)) {
          selectedChanged = true;
        }
      }
      if (selectedGone) {
        const bool wasDetail = m_page == Page::PlaylistDetail;
        m_selectedPlaylist.clear();
        m_playlistTracks.clear();
        m_playlistTracksLoaded = false;
        m_playlistQuery.clear();
        m_visiblePlaylistTracks.clear();
        if (wasDetail) {
          m_page = Page::Playlists;
        }
        applySearchFilters();
        if (wasDetail || changed) {
          m_rebuildRequested = true;
          requestLayout();
        }
        break;
      }
      if (changed) {
        applySearchFilters();
        if (m_globalSearchOpen) {
          applyGlobalSearch();
          rebuildSearchResultsPanel();
        }
        if (m_page == Page::Playlists || m_page == Page::PlaylistDetail) {
          m_rebuildRequested = true;
          requestLayout();
        }
      }
      if (m_page == Page::PlaylistDetail && !selected.empty() && (update.playlistEvent || selectedChanged)) {
        sender->loadPlaylistTracks(selected);
      }
      break;
    }
    case WorkerUpdate::Kind::PlaylistOperation: {
      if (!isBrowse) {
        break;
      }
      if (update.operationOk) {
        m_playlistError.clear();
      } else {
        m_playlistError = std::format(
            "{} failed{}: {}", update.operationLabel,
            update.operationPlaylist.empty() ? std::string{} : std::format(" '{}'", update.operationPlaylist),
            update.operationError.empty() ? std::string{"MPD command failed"} : update.operationError);
        m_playlistErrorDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        kLog.warn("{}", m_playlistError);
      }
      refreshStatusLabels();
      requestLayout();
      break;
    }
    case WorkerUpdate::Kind::ConnectionResult: {
      if (m_setupAwaitingConnection) {
        m_setupAwaitingConnection = false;
        if (update.connectionOk) {
          // Connected: close the setup dialog; the Library/Playback
          // updates that follow populate the UI. Refresh outputs too
          // (new server may expose different stream outputs).
          m_setupDialogOpen = false;
          m_setupError.clear();
          if (sender != nullptr) {
            sender->loadOutputs();
          }
        } else {
          m_setupError = std::format("Could not connect to {} — {}. Check the address (and the password) and that "
                                     "MPD is running there, then try again.",
                                     displayMpdEndpoint(update.connectionHost, update.connectionPort),
                                     update.connectionError.empty() ? std::string("no answer from the server")
                                                                    : update.connectionError);
        }
        m_rebuildRequested = true;
        if (m_surface != nullptr) {
          m_surface->requestLayout();
        }
      } else if (m_connApplyAwaiting) {
        // Settings → Apply: the reconnect outcome for the inline
        // connection editor. The candidate was verified by the probe
        // moments ago, so failure here means it died in between.
        m_connApplyAwaiting = false;
        if (update.connectionOk) {
          m_connMessage = std::format("Connected to {}.",
                                      displayMpdEndpoint(update.connectionHost, update.connectionPort));
          m_connMessageIsError = false;
          if (sender != nullptr) {
            sender->loadOutputs();
          }
        } else {
          m_connTestedValid = false;
          m_connMessage =
              std::format("Could not connect to {} — {}. Check the address (and the password) and that "
                          "MPD is running there, then test again.",
                          displayMpdEndpoint(update.connectionHost, update.connectionPort),
                          update.connectionError.empty() ? std::string("no answer from the server")
                                                         : update.connectionError);
          m_connMessageIsError = true;
        }
        m_rebuildRequested = true;
        if (m_surface != nullptr) {
          m_surface->requestLayout();
        }
      }
      break;
    }
    case WorkerUpdate::Kind::ConnectionProbeResult: {
      if (m_obProbeAwaiting) {
        m_obProbeAwaiting = false;
        if (m_mpdProber != nullptr && sender == m_mpdProber.get()) {
          m_mpdProber->setUpdateCallback(nullptr);
          m_mpdProber.reset();
        }
        if (update.connectionOk) {
          m_obMpdTestedValid = true;
          m_obTestedEndpoint = m_obPendingEndpoint;
          m_obMpdMessage = update.connectionVersion.empty()
              ? std::format("OK — MPD answering at {}.", displayMpdEndpoint(update.connectionHost, update.connectionPort))
              : std::format("OK — MPD {} answering at {}.", update.connectionVersion,
                            displayMpdEndpoint(update.connectionHost, update.connectionPort));
          m_obMpdMessageIsError = false;
        } else {
          m_obMpdTestedValid = false;
          m_obMpdMessage = std::format(
              "No answer from {} — {}. Check the address (and the password) and that MPD is running there.",
              displayMpdEndpoint(update.connectionHost, update.connectionPort),
              update.connectionError.empty() ? std::string("connection failed") : update.connectionError);
          m_obMpdMessageIsError = true;
        }
        m_rebuildRequested = true;
        if (m_surface != nullptr) {
          m_surface->requestLayout();
        }
        break;
      }
      if (!m_connProbeAwaiting) {
        break;
      }
      if (m_mpdProber != nullptr && sender == m_mpdProber.get()) {
        m_mpdProber->setUpdateCallback(nullptr);
        m_mpdProber.reset();
      }
      m_connProbeAwaiting = false;
      const std::string shown =
          displayMpdEndpoint(update.connectionHost, update.connectionPort);
      if (update.connectionOk) {
        m_connTestedValid = true;
        m_connTestedEndpoint = m_connPendingEndpoint;
        m_connMessage = update.connectionVersion.empty()
            ? std::format("OK — MPD answering at {}.", shown)
            : std::format("OK — MPD {} answering at {}.", update.connectionVersion, shown);
        m_connMessageIsError = false;
      } else {
        m_connTestedValid = false;
        m_connMessage = std::format("No answer from {} — {}. Check the address (and the password) and "
                                    "that MPD is running there.",
                                    shown,
                                    update.connectionError.empty() ? std::string("connection failed")
                                                                   : update.connectionError);
        m_connMessageIsError = true;
      }
      m_rebuildRequested = true;
      if (m_surface != nullptr) {
        m_surface->requestLayout();
      }
      break;
    }
    case WorkerUpdate::Kind::Lyrics: {
      if (!isPlayback) {
        break;
      }
      if (update.lyricsUri == m_lyricsUri) {
        m_lyricsLines = std::move(update.lyricsLines);
        m_lyricsLoaded = true;
      }
      m_rebuildRequested = true;
      if (m_surface != nullptr) {
        m_surface->requestLayout();
      }
      break;
    }
    case WorkerUpdate::Kind::Playback: {
      if (!isPlayback) {
        break;
      }
      bool queueChanged = update.playback.queueVersion != m_playback.queueVersion ||
          update.playback.queue.size() != m_playback.queue.size();
      if (!queueChanged && update.playback.queue.size() == m_playback.queue.size()) {
        for (std::size_t i = 0; i < update.playback.queue.size(); ++i) {
          if (update.playback.queue[i].uri != m_playback.queue[i].uri ||
              update.playback.queue[i].id != m_playback.queue[i].id) {
            queueChanged = true;
            break;
          }
        }
      }
      const bool wasUpdating = m_playback.updatingDb != 0;
      const bool nowUpdating = update.playback.updatingDb != 0;
      const bool songChanged = update.playback.songId != m_playback.songId ||
          update.playback.songPos != m_playback.songPos || update.playback.state != m_playback.state;
      m_playback = std::move(update.playback);
      m_playbackUpdatedAt = std::chrono::steady_clock::now();
      updateLocalStreamPlayback();
      syncPlaybackBar();
      refreshStatusLabels();
      if (nowUpdating) {
        m_databaseUpdateState = DatabaseUpdateState::Running;
      } else if (wasUpdating) {
        m_databaseUpdateState = DatabaseUpdateState::Done;
        if (isBrowse && m_worker != nullptr) {
          m_worker->requestLoad();
        }
      }
      if (wasUpdating != nowUpdating && m_settingsDialogOpen) {
        m_rebuildRequested = true;
        requestLayout();
      }
      if ((queueChanged || songChanged) && m_page == Page::Queue) {
        m_rebuildRequested = true;
        requestLayout();
      }
      break;
    }
    case WorkerUpdate::Kind::Artwork: {
      if (update.artOk) {
        m_artByKey[update.artKey] = update.artPath;
      } else {
        m_artFailed.insert(update.artKey);
      }
      if (m_albumGrid != nullptr) {
        for (std::size_t i = 0; i < m_visibleAlbums.size(); ++i) {
          if (m_visibleAlbums[i]->key == update.artKey) {
            m_albumGrid->notifyItemChanged(i);
            break;
          }
        }
      }
      syncPlaybackBar();
      if (m_page == Page::AlbumDetail && m_selectedAlbumKey == update.artKey) {
        m_rebuildRequested = true;
        requestLayout();
      }
      // Refresh every row showing this exact track (keys are per-track;
      // duplicates in a playlist share the URI and still match).
      if (m_listView != nullptr && m_listAdapter != nullptr) {
        if (m_listAdapter->mode == TrackListMode::ArtistGrouped && m_listAdapter->artistItems != nullptr) {
          // Artist page: header artwork is keyed by the album's first
          // track, which also appears as a track row — notify both.
          const auto& items = *m_listAdapter->artistItems;
          for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].track.uri == update.artKey) {
              m_listView->notifyItemChanged(i);
            }
          }
        } else if (m_listAdapter->mode == TrackListMode::Folders && m_listAdapter->folder != nullptr) {
          const auto& tracks = m_listAdapter->folder->tracks;
          for (std::size_t i = 0; i < tracks.size(); ++i) {
            if (artKeyForTrack(tracks[i]) == update.artKey) {
              m_listView->notifyItemChanged(m_listAdapter->folder->subfolders.size() + i);
            }
          }
        } else if (m_listAdapter->mode != TrackListMode::Artists &&
                   m_listAdapter->mode != TrackListMode::Playlists && m_listAdapter->tracks != nullptr) {
          const auto& tracks = *m_listAdapter->tracks;
          for (std::size_t i = 0; i < tracks.size(); ++i) {
            if (artKeyForTrack(tracks[i]) == update.artKey) {
              m_listView->notifyItemChanged(i);
            }
          }
        }
      }
      break;
    }
    case WorkerUpdate::Kind::FolderListingUpdate: {
      if (!update.folderOk) {
        if (update.folder.path == m_folderPath) {
          m_folderRequestedFor.reset();
          m_folderLoaded = false;
          m_folderError = update.folderError.empty()
              ? "Could not load folder."
              : std::format("Could not load folder: {}", update.folderError);
          m_rebuildRequested = true;
          requestLayout();
        }
        m_millerRequested.erase(update.folder.path);
        if (m_page == Page::Folders && m_foldersViewMode == 2) {
          m_rebuildRequested = true;
          requestLayout();
        }
        break;
      }
      m_folderCache[update.folder.path] = update.folder;
      m_millerRequested.erase(update.folder.path);
      if (update.folder.path == m_folderPath) {
        adoptFolderListing(update.folder);
        m_rebuildRequested = true;
        requestLayout();
      } else if (m_page == Page::Folders && m_foldersViewMode == 2) {
        m_rebuildRequested = true;
        requestLayout();
      }
      break;
    }
    case WorkerUpdate::Kind::OutputsUpdate: {
      if (!isPlayback) {
        break;
      }
      if (update.outputsOk) {
        m_audioOutputs = std::move(update.outputs);
        m_audioOutputsLoaded = true;
        m_audioOutputsError.clear();
      } else {
        m_audioOutputsLoaded = false;
        m_audioOutputsError = "Audio outputs unavailable.";
      }
      if (m_settingsDialogOpen) {
        m_rebuildRequested = true;
        requestLayout();
      }
      if (m_outputsPopupVisible) {
        refreshOutputsPopup();
      }
      updateLocalStreamPlayback();
      break;
    }
    case WorkerUpdate::Kind::PlaylistTracks:
      if (isBrowse && update.playlistName == m_selectedPlaylist) {
        m_playlistTracks = std::move(update.playlistTracks);
        // Dead entries (files replaced since the playlist was made)
        // stay in the .m3u forever — flag them against the library.
        markMissingPlaylistTracks(m_playlistTracks, m_library.allTracks);
        rebuildVisiblePlaylistTracks();
        m_playlistTracksLoaded = true;
        m_rebuildRequested = true;
        requestLayout();
      }
      break;
    }
  }

  void Application::requestLayout() {
    if (m_surface != nullptr) {
      m_surface->requestLayout();
    }
  }

  void Application::requestRebuild() {
    m_rebuildRequested = true;
    requestLayout();
  }

  void Application::openQueueView() {
    // Fresh find + disarmed Clear on every visit (the queue query is
    // an overlay-local search, cleared on open/close like other
    // pages' tab-switch clearing).
    m_queueQuery.clear();
    m_searchExpanded = false;
    m_clearArmed = false;
    if (m_page != Page::Queue && m_page != Page::Lyrics) {
      m_pageBeforeOverlay = m_page;
    }
    if (m_page != Page::Queue) {
      m_page = Page::Queue;
    }
    requestRebuild();
  }

  void Application::closeQueueView() {
    m_queueQuery.clear();
    m_searchExpanded = false;
    m_clearArmed = false;
    if (m_page == Page::Queue) {
      m_page = m_pageBeforeOverlay;
    }
    requestRebuild();
  }

  void Application::showEntityMenu(Node* anchor, float offsetX, float offsetY, std::vector<EntityMenuItem> items) {
    if (anchor == nullptr || m_sceneRoot == nullptr || m_renderer == nullptr || items.empty()) {
      return;
    }
    hideEntityMenu();
    const float sceneW = m_sceneRoot->width();
    const float sceneH = m_sceneRoot->height();

    auto overlay = ui::inputArea({
        .acceptedButtons = InputArea::buttonMask(BTN_LEFT),
        .hitShape = InputArea::HitShape::Rect,
        .width = sceneW,
        .height = sceneH,
        .zIndex = 999,
        .participatesInLayout = false,
        .onClick = [this](const InputArea::PointerData&) {
          // Deferred: destroying the menu (and this overlay area) during
          // click dispatch would free the captured area mid-release.
          DeferredCall::callLater([this] { hideEntityMenu(); });
        },
        .configure = [](InputArea& inputArea) { inputArea.setTabStop(false); },
    });
    m_menuOverlayNode = static_cast<Node*>(m_sceneRoot->addChild(std::move(overlay)));

    auto menu = ui::column({
        .align = FlexAlign::Stretch,
        .gap = 2.0F,
        .paddingV = 6.0F,
        .paddingH = 6.0F,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
        .styleRadius = Style::radiusMd,
        .border = colorSpecFromRole(ColorRole::OutlineVariant),
        .width = 240.0F,
        .participatesInLayout = false,
    });
    menu->setZIndex(1000);
    for (EntityMenuItem& item : items) {
      auto props = ui::ButtonProps{
          .text = item.label,
          .enabled = item.enabled,
          .contentAlign = ButtonContentAlign::Start,
          .variant = item.danger ? ButtonVariant::Destructive : ButtonVariant::Ghost,
          .minHeight = 36.0F,
          .styleRadius = Style::radiusSm,
          .onClick = [this, action = std::move(item.action)] {
            // Deferred: see overlay note — never destroy the menu (or
            // run rebuilding actions) inside click dispatch.
            DeferredCall::callLater([this, action = std::move(action)] {
              hideEntityMenu();
              if (action) {
                action();
              }
            });
          },
          .configure = [](Button& button) { button.setTabStop(false); },
      };
      if (!item.glyph.empty()) {
        props.glyph = item.glyph;
      }
      menu->addChild(ui::button(std::move(props)));
    }
    menu->measure(*m_renderer, LayoutConstraints::unconstrained());
    const float menuW = menu->width();
    const float menuH = menu->height();
    m_menuNode = static_cast<Node*>(m_sceneRoot->addChild(std::move(menu)));
    m_menuNode->layout(*m_renderer);

    float anchorX = 0.0F;
    float anchorY = 0.0F;
    Node::mapToScene(anchor, offsetX, offsetY, anchorX, anchorY);
    float x = std::clamp(anchorX - menuW, 4.0F, std::max(4.0F, sceneW - menuW - 4.0F));
    float y = anchorY;
    if (y + menuH > sceneH - 4.0F) {
      y = std::max(4.0F, anchorY - offsetY - menuH - 8.0F);
    }
    y = std::clamp(y, 4.0F, std::max(4.0F, sceneH - menuH - 4.0F));
    m_menuNode->setPosition(x, y);

    m_menuVisible = true;
    requestLayout();
  }

  void Application::hideEntityMenu() {
    m_menuVisible = false;
    if (m_menuNode != nullptr && m_menuNode->parent() != nullptr) {
      m_menuWidget = m_menuNode->parent()->removeChild(m_menuNode);
    }
    if (m_menuOverlayNode != nullptr && m_menuOverlayNode->parent() != nullptr) {
      m_menuOverlayWidget = m_menuOverlayNode->parent()->removeChild(m_menuOverlayNode);
    }
    m_menuWidget.reset();
    m_menuOverlayWidget.reset();
    m_menuNode = nullptr;
    m_menuOverlayNode = nullptr;
  }

  void Application::showTrackMenu(Node* anchor, float offsetX, float offsetY, const Track& track, int queuePos) {
    std::vector<EntityMenuItem> items;
    if (queuePos >= 0 && m_page == Page::PlaylistDetail) {
      // Playlist detail row: the adapter passes the track's index
      // within the playlist as queuePos (listplaylistinfo songs carry
      // no Pos), so removal targets that position in the playlist.
      items.push_back({"Remove from playlist", "trash", true, true,
                       [this, queuePos] { removeFromPlaylist(m_selectedPlaylist, queuePos); }});
    } else if (queuePos >= 0) {
      // Queue row: removal lives here now that rows have no trash
      // button (callers pass the real queue position, -1 elsewhere).
      items.push_back({"Remove from queue", "trash", true, true,
                       [this, queuePos] { deleteQueuePosition(queuePos); }});
    }
    items.push_back({"Add to queue", "playlist-add", false, true,
                     [this, track] { addTrackToQueue(track); }});
    items.push_back({"Add to playlist…", "music", false, true,
                     [this, anchor, offsetX, offsetY, track] {
                       showAddToPlaylistPicker(anchor, offsetX, offsetY, {track.uri});
                     }});
    if (!track.displayArtist().empty()) {
      items.push_back({"Open artist", "microphone", false, true,
                       [this, track] { openArtist(track.displayArtist()); }});
    }
    items.push_back({"Track information", "info-circle", false, true,
                     [this, track] {
                       m_npOverrideTrack = track;
                       openNowPlayingView();
                     }});
    {
      const std::filesystem::path local = localPathForTrack(track);
      std::error_code ec;
      if (!local.empty() && std::filesystem::is_regular_file(local, ec)) {
        items.push_back({"Show in file manager", "folder", false, true, [this, track] { showTrackInFileManager(track); }});
      }
    }
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::showAlbumMenu(Node* anchor, float offsetX, float offsetY, const Album& album) {
    std::vector<EntityMenuItem> items;
    items.push_back({"Add to queue", "playlist-add", false, !album.tracks.empty(),
                     [this, album] { addAlbumToQueue(album); }});
    std::vector<std::string> uris;
    uris.reserve(album.tracks.size());
    for (const Track& track : album.tracks) {
      uris.push_back(track.uri);
    }
    items.push_back({"Add to playlist…", "music", false, !uris.empty(),
                     [this, anchor, offsetX, offsetY, uris = std::move(uris)] {
                       showAddToPlaylistPicker(anchor, offsetX, offsetY, uris);
                     }});
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::showArtistMenu(Node* anchor, float offsetX, float offsetY, const std::string& name) {
    std::vector<EntityMenuItem> items;
    items.push_back({"Add to queue", "playlist-add", false, true,
                     [this, name] { addArtistToQueue(name); }});
    items.push_back({"Add to playlist…", "music", false, true,
                     [this, anchor, offsetX, offsetY, name] {
                       showAddToPlaylistPicker(anchor, offsetX, offsetY, artistCollectionUris(name));
                     }});
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::showPlaylistMenu(Node* anchor, float offsetX, float offsetY, const std::string& name) {
    std::vector<EntityMenuItem> items;
    items.push_back({"Open playlist", "playlist", false, true, [this, name] { openPlaylist(name); }});
    items.push_back({"Add to queue", "playlist-add", false, true,
                     [this, name] { addPlaylistToQueue(name); }});
    items.push_back({"Rename…", "edit", false, true, [this, name] { promptRenamePlaylist(name); }});
    items.push_back({"Delete playlist", "trash", true, true,
                     [this, name] { promptConfirmDeletePlaylist(name); }});
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::showFolderMenu(Node* anchor, float offsetX, float offsetY, const std::string& path) {
    std::vector<EntityMenuItem> items;
    items.push_back({"Add to queue", "playlist-add", false, true,
                     [this, path] { addFolderToQueue(path); }});
    items.push_back({"Add to playlist…", "music", false, true,
                     [this, anchor, offsetX, offsetY, path] {
                       showAddFolderToPlaylistPicker(anchor, offsetX, offsetY, path);
                     }});
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::sidebarHandlePressed(float sceneX) {
    m_sidebarDragging = true;
    m_sidebarDragStartX = sceneX;
    m_sidebarDragStartWidth = m_sidebarWidth;
  }

  void Application::sidebarHandleMoved(float sceneX) {
    if (!m_sidebarDragging || m_sidebarNode == nullptr) {
      return;
    }
    const float width = std::clamp(m_sidebarDragStartWidth + (sceneX - m_sidebarDragStartX), 48.0F, 160.0F);
    if (width == m_sidebarWidth) {
      return;
    }
    m_sidebarWidth = width;
    m_sidebarNode->setSize(width, m_sidebarNode->height());
    syncSidebarHandle();
    saveSidebarWidthSetting(width);
    requestLayout();
  }

  void Application::applyIconColorScheme() {
    const std::vector<std::string> roots = m_iconResolver.colorSchemeThemeRoots();
    codecs::setIconColorScheme(roots, palette);
    if (roots.empty()) {
      return;
    }
    // Already-decoded icon textures keep the old stylesheet: bump
    // their cache generations so visible icons re-decode.
    for (const std::string& path : m_iconResolver.resolvedIconPaths()) {
      m_asyncTextures.invalidatePath(path);
    }
  }

  void Application::syncSidebarHandle() {
    if (m_sidebarHandle != nullptr && m_sidebarNode != nullptr) {
      m_sidebarHandle->setFrameSize(10.0F, m_sidebarNode->height());
      m_sidebarHandle->setPosition(m_sidebarNode->width() - 5.0F, 0.0F);
    }
  }

  void Application::toggleQueueView() {
    if (m_page == Page::Queue) {
      closeQueueView();
    } else {
      openQueueView();
    }
  }

  void Application::openNowPlayingView() {
    if (m_page != Page::NowPlaying && m_page != Page::Lyrics) {
      m_pageBeforeOverlay = m_page;
    }
    if (m_page != Page::NowPlaying) {
      m_page = Page::NowPlaying;
    }
    requestRebuild();
  }

  void Application::closeNowPlayingView() {
    m_npOverrideTrack.reset();
    if (m_page == Page::NowPlaying) {
      m_page = m_pageBeforeOverlay;
    }
    requestRebuild();
  }

  void Application::toggleNowPlayingView() {
    m_npOverrideTrack.reset();
    if (m_page == Page::NowPlaying) {
      closeNowPlayingView();
    } else {
      openNowPlayingView();
    }
  }

  void Application::closeLyricsView() {
    if (m_page == Page::Lyrics) {
      m_page = m_pageBeforeOverlay;
    }
    requestRebuild();
  }

  void Application::toggleLyricsView() {
    if (m_page == Page::Lyrics) {
      closeLyricsView();
      return;
    }
    if (m_page != Page::Queue && m_page != Page::NowPlaying) {
      m_pageBeforeOverlay = m_page;
    }
    m_page = Page::Lyrics;
    if (m_playback.current.has_value() && m_lyricsUri != m_playback.current->uri) {
      m_lyricsUri = m_playback.current->uri;
      m_lyricsLoaded = false;
      m_lyricsLines.clear();
      m_lyricsScrollState = ScrollViewState{};
      m_lyricHighlighted = -2;
      if (m_playbackWorker != nullptr) {
        m_playbackWorker->fetchLyrics(*m_playback.current);
      }
    }
    requestRebuild();
  }

  void Application::goToPage(Page page) {
    if (page == Page::Settings) {
      openSettingsDialog();
      return;
    }
    // Switching sidebar tabs clears contextual searches so a stale
    // filter doesn't resurrect on return. Coming from the Queue /
    // track-details overlays preserves the underlying section's state.
    const bool fromOverlay = m_page == Page::Queue || m_page == Page::NowPlaying || m_page == Page::Lyrics;
    if (!fromOverlay && page != m_page) {
      m_albumsQuery.clear();
      m_artistsQuery.clear();
      m_tracksQuery.clear();
      m_foldersQuery.clear();
      m_playlistsQuery.clear();
      applySearchFilters();
    }
    m_page = page;
    if (page != Page::NowPlaying) {
      m_npOverrideTrack.reset();
    }
    m_searchExpanded = false;
    m_clearArmed = false;
    if (page == Page::Albums) {
      m_artistFilter.clear();
      rebuildVisibleAlbums();
      m_albumScrollState = ScrollViewState{};
    }
    if (page == Page::Folders) {
      requestFolderListing(m_folderPath);
    }
    if (page == Page::Playlists) {
      // Fresh names/counts on entry; idle/polling keeps them current.
      if (m_worker != nullptr) {
        m_worker->requestPlaylistSync();
      }
    }
    if (page == Page::Settings) {
      if (m_playbackWorker != nullptr) {
        m_playbackWorker->loadOutputs();
      }
    }
    m_rebuildRequested = true;
    requestLayout();
  }

  void Application::rebuildVisibleAlbums() {
    m_visibleAlbums.clear();
    for (const auto& album : m_library.albums) {
      if ((m_artistFilter.empty() || album.artist == m_artistFilter) &&
          (m_albumsQuery.empty() || containsSearchText(album.title, m_albumsQuery) ||
           containsSearchText(album.artist, m_albumsQuery))) {
        m_visibleAlbums.push_back(&album);
      }
    }
    sortAlbumPtrs(m_visibleAlbums, m_albumsSort);
  }

  const Album* Application::findAlbum(const std::string& key) const {
    for (const auto& album : m_library.albums) {
      if (album.key == key) {
        return &album;
      }
    }
    return nullptr;
  }

  void Application::openAlbumAt(std::size_t visibleIndex) {
    if (visibleIndex >= m_visibleAlbums.size()) {
      return;
    }
    m_selectedAlbumKey = m_visibleAlbums[visibleIndex]->key;
    m_albumOpenedFromArtist = false;
    m_albumDetailScrollState = ScrollViewState{};
    m_page = Page::AlbumDetail;
    requestArtworkFor(*m_visibleAlbums[visibleIndex]);
    requestRebuild();
  }

  void Application::playTrackInContext(const Track& track, int position) {
    const auto urisOfList = [](const std::vector<Track>& tracks) {
      std::vector<std::string> uris;
      uris.reserve(tracks.size());
      for (const Track& item : tracks) {
        uris.push_back(item.uri);
      }
      return uris;
    };
    const auto playList = [this, &track, position](std::vector<std::string> uris) {
      if (uris.empty()) {
        return;
      }
      int start = 0;
      if (position >= 0 && position < static_cast<int>(uris.size()) && uris[static_cast<std::size_t>(position)] == track.uri) {
        start = position;
      } else {
        for (std::size_t i = 0; i < uris.size(); ++i) {
          if (uris[i] == track.uri) {
            start = static_cast<int>(i);
            break;
          }
        }
      }
      clearQueueUndo();
      playBrowseContext(std::move(uris), start);
    };
    switch (m_page) {
    case Page::AlbumDetail:
      if (const Album* album = findAlbum(m_selectedAlbumKey)) {
        playList(urisOfList(album->tracks));
      }
      return;
    case Page::ArtistDetail:
      playList(urisOfList(m_artistTracks));
      return;
    case Page::PlaylistDetail:
      playList(urisOfList(m_playlistTracks));
      return;
    case Page::Folders:
      // Parent folder context is resolved recursively by the worker.
      clearQueueUndo();
      playBrowseFolder(m_folderPath, track.uri);
      return;
    case Page::Tracks:
      // Displayed (filtered/sorted) library order is the context.
      playList(urisOfList(m_visibleTracks));
      return;
    default:
      playList(urisOfList(m_library.allTracks));
      return;
    }
  }

  std::vector<std::string> Application::artistCollectionUris(const std::string& name) const {
    std::vector<std::string> uris;
    for (const Track& track : m_library.allTracks) {
      if (trackCreditsArtist(track, name)) {
        uris.push_back(track.uri);
      }
    }
    return uris;
  }

  void Application::playArtist(const std::string& name) {
    std::vector<std::string> uris = artistCollectionUris(name);
    if (!uris.empty()) {
      clearQueueUndo();
      playBrowseContext(std::move(uris), 0);
    }
  }

  void Application::addTrackToQueue(const Track& track) {
    if (!track.uri.empty()) {
      ensurePlaybackFollowsBrowse();
      if (m_playbackWorker != nullptr) {
        m_playbackWorker->addToQueue({track.uri});
      }
    }
  }

  void Application::addAlbumToQueue(const Album& album) {
    std::vector<std::string> uris;
    uris.reserve(album.tracks.size());
    for (const Track& track : album.tracks) {
      uris.push_back(track.uri);
    }
    if (!uris.empty()) {
      ensurePlaybackFollowsBrowse();
      if (m_playbackWorker != nullptr) {
        m_playbackWorker->addToQueue(std::move(uris));
      }
    }
  }

  void Application::addArtistToQueue(const std::string& name) {
    std::vector<std::string> uris = artistCollectionUris(name);
    if (!uris.empty()) {
      ensurePlaybackFollowsBrowse();
      if (m_playbackWorker != nullptr) {
        m_playbackWorker->addToQueue(std::move(uris));
      }
    }
  }

  void Application::addPlaylistToQueue(const std::string& name) {
    ensurePlaybackFollowsBrowse();
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->addPlaylistToQueue(name);
    }
  }

  void Application::addFolderToQueue(const std::string& path) {
    ensurePlaybackFollowsBrowse();
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->addFolderToQueue(path);
    }
  }

  void Application::createPlaylist(const std::string& name) { m_worker->createPlaylist(name); }

  void Application::deletePlaylist(const std::string& name) {
    if (m_selectedPlaylist == name) {
      m_selectedPlaylist.clear();
      m_playlistTracks.clear();
      m_playlistTracksLoaded = false;
      m_page = Page::Playlists;
    }
    m_worker->deletePlaylist(name);
  }

  void Application::renamePlaylist(const std::string& from, const std::string& to) {
    if (m_selectedPlaylist == from) {
      m_selectedPlaylist = to;
    }
    m_worker->renamePlaylist(from, to);
  }

  void Application::addTracksToPlaylist(const std::string& name, const std::vector<std::string>& uris) {
    if (!uris.empty()) {
      m_worker->addTracksToPlaylist(name, uris);
    }
  }

  void Application::addFolderToPlaylist(const std::string& name, const std::string& path) {
    m_worker->addFolderToPlaylist(name, path);
  }

  void Application::clearPlaylist(const std::string& name) { m_worker->clearPlaylist(name); }

  void Application::removeFromPlaylist(const std::string& name, int position) {
    if (position >= 0) {
      m_worker->removePlaylistTracks(name, {position});
    }
  }

  void Application::moveInPlaylist(const std::string& name, int from, int to) {
    if (from >= 0 && to >= 0 && from != to) {
      m_worker->movePlaylistTrack(name, from, to);
    }
  }

  void Application::saveQueueAsPlaylist(const std::string& name, int mode) {
    ensurePlaybackFollowsBrowse();
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->saveQueueAsPlaylist(name, mode);
    }
  }

  void Application::openPrompt(PromptPurpose purpose, std::string title, std::string caption, std::string initial,
                               std::string confirmLabel, bool confirmMode, std::string playlistName,
                               std::vector<std::string> uris, std::string folderPath) {
    m_promptPurpose = purpose;
    m_promptTitle = std::move(title);
    m_promptCaption = std::move(caption);
    m_promptInitial = initial;
    m_promptText = initial;
    m_promptConfirmLabel = std::move(confirmLabel);
    m_promptConfirm = confirmMode;
    m_promptPlaylistName = std::move(playlistName);
    m_promptPath = std::move(folderPath);
    m_promptUris = std::move(uris);
    m_promptError.clear();
    m_promptOpen = true;
    m_promptJustOpened = true;
    if (m_globalSearchOpen) {
      closeGlobalSearch();
    }
    requestRebuild();
  }

  void Application::dismissPrompt() {
    if (!m_promptOpen) {
      return;
    }
    m_promptOpen = false;
    m_promptPurpose = PromptPurpose::None;
    m_promptUris.clear();
    m_promptPlaylistName.clear();
    m_promptPath.clear();
    requestRebuild();
  }

  void Application::submitPrompt() {
    if (!m_promptOpen || m_promptPurpose == PromptPurpose::None) {
      return;
    }
    const PromptPurpose purpose = m_promptPurpose;
    const std::string target = m_promptPlaylistName;
    const std::string folderPath = m_promptPath;
    const std::vector<std::string> uris = m_promptUris;
    if (!m_promptConfirm) {
      const std::string name =
          trimField(m_promptInput != nullptr ? m_promptInput->value() : m_promptText);
      if (name.empty()) {
        m_promptError = "Enter a name first.";
        requestRebuild();
        return;
      }
      if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
        m_promptError = "Playlist names can't contain '/' — MPD stores them as files.";
        requestRebuild();
        return;
      }
      const bool isRename = purpose == PromptPurpose::RenamePlaylist;
      if (!isRename && std::ranges::any_of(m_library.playlists,
                                           [&name](const PlaylistInfo& info) { return info.name == name; })) {
        m_promptError = std::format("A playlist named '{}' already exists.", name);
        requestRebuild();
        return;
      }
      if (isRename && std::ranges::any_of(m_library.playlists,
                                          [&name](const PlaylistInfo& info) { return info.name == name; })) {
        m_promptError = std::format("A playlist named '{}' already exists.", name);
        requestRebuild();
        return;
      }
      dismissPrompt();
      switch (purpose) {
      case PromptPurpose::NewPlaylist:
        createPlaylist(name);
        break;
      case PromptPurpose::RenamePlaylist:
        renamePlaylist(target, name);
        break;
      case PromptPurpose::SaveQueueCreate:
        saveQueueAsPlaylist(name, 0);
        break;
      case PromptPurpose::AddTracksToNewPlaylist:
        addTracksToPlaylist(name, uris);
        break;
      case PromptPurpose::AddFolderToNewPlaylist:
        addFolderToPlaylist(name, folderPath);
        break;
      default:
        break;
      }
      return;
    }
    dismissPrompt();
    switch (purpose) {
    case PromptPurpose::ConfirmDeletePlaylist:
      deletePlaylist(target);
      break;
    case PromptPurpose::ConfirmClearPlaylist:
      clearPlaylist(target);
      break;
    case PromptPurpose::ConfirmReplacePlaylist:
      saveQueueAsPlaylist(target, 2);
      break;
    default:
      break;
    }
  }

  void Application::promptNewPlaylist() {
    openPrompt(PromptPurpose::NewPlaylist, "New playlist",
               "Creates an empty playlist on the MPD server — every client connected to this "
               "server will see it. Add tracks from any track, album or artist menu.",
               "", "Create playlist", false);
  }

  void Application::promptRenamePlaylist(const std::string& name) {
    openPrompt(PromptPurpose::RenamePlaylist, "Rename playlist",
               std::format("Rename '{}' on the MPD server.", name), name, "Rename", false, name);
  }

  void Application::promptSaveQueueAsNew() {
    openPrompt(PromptPurpose::SaveQueueCreate, "Save queue as playlist",
               std::format("Saves the current queue ({} tracks) as a new playlist on the MPD server.",
                           m_playback.queue.size()),
               "", "Save playlist", false);
  }

  void Application::promptConfirmDeletePlaylist(const std::string& name) {
    openPrompt(PromptPurpose::ConfirmDeletePlaylist, "Delete playlist",
               std::format("Delete the playlist '{}' from the MPD server? This affects every "
                           "connected client and can't be undone.",
                           name),
               "", "Delete playlist", true, name);
  }

  void Application::promptConfirmClearPlaylist(const std::string& name) {
    openPrompt(PromptPurpose::ConfirmClearPlaylist, "Clear playlist",
               std::format("Remove every track from '{}'? The playlist itself stays on the server.",
                           name),
               "", "Clear playlist", true, name);
  }

  void Application::showAddFolderToPlaylistPicker(Node* anchor, float offsetX, float offsetY,
                                                  const std::string& path) {
    std::vector<EntityMenuItem> items;
    items.push_back({"New playlist…", "plus", false, true,
                     [this, path] {
                       openPrompt(PromptPurpose::AddFolderToNewPlaylist, "New playlist",
                                  "Creates a playlist on the MPD server with every track in this folder.",
                                  "", "Create and add", false, "", {}, path);
                     }});
    for (const PlaylistInfo& info : m_library.playlists) {
      items.push_back({info.name, "playlist", false, true,
                       [this, name = info.name, path] { addFolderToPlaylist(name, path); }});
    }
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::showAddToPlaylistPicker(Node* anchor, float offsetX, float offsetY, std::vector<std::string> uris) {
    std::vector<EntityMenuItem> items;
    items.push_back({"New playlist…", "plus", false, true,
                     [this, uris] {
                       openPrompt(PromptPurpose::AddTracksToNewPlaylist, "New playlist",
                                  "Creates a playlist on the MPD server with the selected tracks.",
                                  "", "Create and add", false, "", uris);
                     }});
    for (const PlaylistInfo& info : m_library.playlists) {
      items.push_back({info.name, "playlist", false, true,
                       [this, name = info.name, uris] { addTracksToPlaylist(name, uris); }});
    }
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::showSaveQueuePicker(Node* anchor, float offsetX, float offsetY, int mode) {
    std::vector<EntityMenuItem> items;
    for (const PlaylistInfo& info : m_library.playlists) {
      items.push_back({info.name, "playlist", false, true, [this, name = info.name, mode] {
                         if (mode == 2) {
                           openPrompt(PromptPurpose::ConfirmReplacePlaylist, "Replace playlist contents",
                                      std::format("Replace every track in '{}' with the current queue? "
                                                  "The queue itself is not changed.",
                                                  name),
                                      "", "Replace contents", true, name);
                         } else {
                           saveQueueAsPlaylist(name, mode);
                         }
                       }});
    }
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  void Application::playLibraryTrack(const Track& track) {
    // Global-search activation: whole-library context, independent of
    // the page underneath the search overlay.
    std::vector<std::string> uris;
    uris.reserve(m_library.allTracks.size());
    int start = 0;
    for (std::size_t i = 0; i < m_library.allTracks.size(); ++i) {
      if (m_library.allTracks[i].uri == track.uri && start == 0) {
        start = static_cast<int>(i);
      }
      uris.push_back(m_library.allTracks[i].uri);
    }
    if (uris.empty()) {
      uris = {track.uri};
    }
    clearQueueUndo();
    playBrowseContext(std::move(uris), start);
  }

  void Application::playQueuePosition(int pos) {
    if (pos >= 0) {
      if (m_playbackWorker != nullptr) {
        m_playbackWorker->playQueuePos(pos);
      }
    }
  }

  void Application::deleteQueuePosition(int pos) {
    const int length = static_cast<int>(m_playback.queue.size());
    if (pos < 0 || pos >= length) {
      return;
    }
    QueueUndoAction action;
    action.kind = QueueUndoAction::Kind::Delete;
    action.pos = pos;
    action.uri = m_playback.queue[static_cast<std::size_t>(pos)].uri;
    recordQueueAction(action);
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->deleteQueuePos(pos);
    }
  }

  void Application::moveQueuePosition(int from, int to) {
    const int length = static_cast<int>(m_playback.queue.size());
    if (from >= 0 && from < length && to >= 0 && to < length && from != to) {
      QueueUndoAction action;
      action.kind = QueueUndoAction::Kind::Move;
      action.from = from;
      action.to = to;
      recordQueueAction(action);
      if (m_playbackWorker != nullptr) {
        m_playbackWorker->moveQueuePos(from, to);
      }
    }
  }

  void Application::clearQueue() {
    if (m_playback.queue.empty()) {
      return;
    }
    QueueUndoAction action;
    action.kind = QueueUndoAction::Kind::Clear;
    action.uris.reserve(m_playback.queue.size());
    for (const Track& track : m_playback.queue) {
      action.uris.push_back(track.uri);
    }
    recordQueueAction(action);
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->clearQueue();
    }
  }

  void Application::recordQueueAction(QueueUndoAction action) {
    constexpr std::size_t kMaxUndoDepth = 100;
    m_undoStack.push_back(std::move(action));
    if (m_undoStack.size() > kMaxUndoDepth) {
      m_undoStack.erase(m_undoStack.begin());
    }
    m_redoStack.clear();
  }

  void Application::clearQueueUndo() {
    m_undoStack.clear();
    m_redoStack.clear();
  }

  void Application::executeQueueAction(const QueueUndoAction& action, bool inverse) {
    const int length = static_cast<int>(m_playback.queue.size());
    switch (action.kind) {
    case QueueUndoAction::Kind::Move: {
      const int from = inverse ? action.to : action.from;
      const int to = inverse ? action.from : action.to;
      if (from >= 0 && from < length && to >= 0 && to < length) {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->moveQueuePos(from, to);
        }
      }
      break;
    }
    case QueueUndoAction::Kind::Delete:
      if (inverse) {
        if (!action.uri.empty()) {
          if (m_playbackWorker != nullptr) {
            m_playbackWorker->insertQueueAt(std::clamp(action.pos, 0, length), {action.uri});
          }
        }
      } else if (action.pos >= 0 && action.pos < length) {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->deleteQueuePos(action.pos);
        }
      }
      break;
    case QueueUndoAction::Kind::Clear:
      if (inverse) {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->replaceQueueNoPlay(action.uris);
        }
      } else if (m_playbackWorker != nullptr) {
        m_playbackWorker->clearQueue();
      }
      break;
    }
  }

  void Application::undoQueueAction() {
    if (m_undoStack.empty()) {
      return;
    }
    QueueUndoAction action = m_undoStack.back();
    m_undoStack.pop_back();
    executeQueueAction(action, true);
    // Focus the row the inverse lands on (rebuild shows the result).
    const int focusPos = action.kind == QueueUndoAction::Kind::Move    ? action.from
                         : action.kind == QueueUndoAction::Kind::Delete ? action.pos
                                                                        : 0;
    if (m_page == Page::Queue && m_listAdapter != nullptr && focusPos >= 0) {
      m_listAdapter->focusIndex = static_cast<std::size_t>(focusPos);
      m_listAdapter->selectedKey = "queuepos:" + std::to_string(focusPos);
      setKeyboardModality(true);
    }
    m_redoStack.push_back(std::move(action));
  }

  void Application::redoQueueAction() {
    if (m_redoStack.empty()) {
      return;
    }
    QueueUndoAction action = m_redoStack.back();
    m_redoStack.pop_back();
    executeQueueAction(action, false);
    const int focusPos = action.kind == QueueUndoAction::Kind::Move    ? action.to
                         : action.kind == QueueUndoAction::Kind::Delete ? action.pos
                                                                        : -1;
    if (m_page == Page::Queue && m_listAdapter != nullptr && focusPos >= 0) {
      m_listAdapter->focusIndex = static_cast<std::size_t>(focusPos);
      m_listAdapter->selectedKey = "queuepos:" + std::to_string(focusPos);
      setKeyboardModality(true);
    }
    m_undoStack.push_back(std::move(action));
  }

  void Application::openArtist(const std::string& name) {
    m_selectedArtist = name;
    rebuildArtistDetail();
    m_artistScrollState = ScrollViewState{};
    m_page = Page::ArtistDetail;
    requestRebuild();
  }

  const std::string& Application::themeIconPath(const std::string& name, int targetSize) {
    return m_iconResolver.resolve(name, targetSize);
  }

  void Application::setAlbumsListView(bool list) {
    m_albumsListView = list;
    setSetting("view.albums", list ? "list" : "grid");
    requestRebuild();
  }

  void Application::setPageGridView(Page page, bool grid) {
    const char* key = nullptr;
    switch (page) {
    case Page::Artists:
      m_artistsGridView = grid;
      key = "view.artists";
      break;
    case Page::Playlists:
      m_playlistsGridView = grid;
      key = "view.playlists";
      break;
    default:
      return;
    }
    setSetting(key, grid ? "grid" : "list");
    requestRebuild();
  }

  void Application::setFoldersViewMode(int mode) {
    m_foldersViewMode = std::clamp(mode, 0, 2);
    setSetting("view.folders", m_foldersViewMode == 0 ? "grid" : m_foldersViewMode == 2 ? "miller" : "list");
    requestRebuild();
  }

  const SortSpec* Application::sortSpecFor(Page page) const {
    switch (page) {
    case Page::Albums:
      return &m_albumsSort;
    case Page::Artists:
      return &m_artistsSort;
    case Page::Tracks:
      return &m_tracksSort;
    case Page::Playlists:
      return &m_playlistsSort;
    case Page::Folders:
      return &m_foldersSort;
    default:
      return nullptr;
    }
  }

  void Application::setSort(Page page, SortSpec spec) {
    const SortSpec* found = sortSpecFor(page);
    if (found == nullptr) {
      return;
    }
    const_cast<SortSpec&>(*found) = spec;
    setSetting(sortSettingKey(page), spec.field.empty() ? "" : spec.field + (spec.descending ? ":desc" : ":asc"));
    if (page == Page::Albums) {
      rebuildVisibleAlbums();
    } else {
      applySearchFilters();
    }
    requestRebuild();
  }

  void Application::toggleSortCycle(Page page, const std::string& field) {
    SortSpec spec;
    const SortSpec* current = sortSpecFor(page);
    if (current != nullptr && current->field == field && !current->descending) {
      spec.field = field;
      spec.descending = true;
    } else if (current != nullptr && current->field == field && current->descending) {
      spec.field = "";
      spec.descending = false;
    } else {
      spec.field = field;
      spec.descending = false;
    }
    setSort(page, spec);
  }

  std::string Application::sortSummary(Page page) const {
    const SortSpec* spec = sortSpecFor(page);
    if (spec == nullptr || spec->field.empty()) {
      return "Sort: library order";
    }
    for (const auto& [field, label] : sortFieldsFor(page)) {
      if (spec->field == field) {
        return std::format("Sort: {} ({})", label, spec->descending ? "descending" : "ascending");
      }
    }
    return "Sort: library order";
  }

  void Application::showSortMenu(Page page, Node* anchor, float offsetX, float offsetY) {
    const SortSpec* current = sortSpecFor(page);
    if (current == nullptr || anchor == nullptr) {
      return;
    }
    std::vector<EntityMenuItem> items;
    items.push_back({"Library order", "library", false, true,
                     [this, page] { setSort(page, SortSpec{}); }});
    const SortSpec cur = *current;
    for (const auto& [field, label] : sortFieldsFor(page)) {
      const bool active = cur.field == field;
      std::string text = label;
      if (active) {
        text += cur.descending ? " ↓" : " ↑";
      }
      items.push_back({text, active ? "check" : "", false, true,
                       [this, page, field = std::string(field), active, descending = cur.descending] {
                         SortSpec spec;
                         spec.field = field;
                         spec.descending = active ? !descending : false;
                         setSort(page, spec);
                       }});
    }
    showEntityMenu(anchor, offsetX, offsetY, std::move(items));
  }

  bool Application::activationAllowed(const std::string& key) {
    const auto now = std::chrono::steady_clock::now();
    const bool repeated = key == m_lastActivationKey &&
                          now - m_lastActivationTime <= std::chrono::milliseconds(400);
    if (repeated) {
      m_lastActivationKey.clear();
      return true;
    }
    m_lastActivationKey = key;
    m_lastActivationTime = now;
    return false;
  }

  void Application::setNavPageHidden(Page page, bool hidden) {
    if (hidden) {
      m_hiddenNavPages.insert(page);
    } else {
      m_hiddenNavPages.erase(page);
    }
    static constexpr std::pair<const char*, Page> kNavOrder[] = {
        {"Albums", Page::Albums},
        {"Artists", Page::Artists},
        {"Tracks", Page::Tracks},
        {"Folders", Page::Folders},
        {"Playlists", Page::Playlists},
    };
    std::string joined;
    for (const auto& [label, navPage] : kNavOrder) {
      if (m_hiddenNavPages.contains(navPage)) {
        if (!joined.empty()) {
          joined += ',';
        }
        joined += label;
      }
    }
    setSetting("sidebar.hidden", joined);
    if (hidden && m_page == page) {
      // Never strand the user on a hidden tab: fall back to the first
      // visible destination.
      Page fallback = Page::Albums;
      for (const auto& [label, navPage] : kNavOrder) {
        (void)label;
        if (!m_hiddenNavPages.contains(navPage)) {
          fallback = navPage;
          break;
        }
      }
      goToPage(fallback);
      return;
    }
    requestRebuild();
  }

  void Application::toggleAlbumCollapsed(const std::string& albumKey) {
    if (m_collapsedAlbums.contains(albumKey)) {
      m_collapsedAlbums.erase(albumKey);
    } else {
      m_collapsedAlbums.insert(albumKey);
    }
    rebuildArtistDetail();
    requestRebuild();
  }

  void Application::rebuildArtistDetail() {
    m_artistAlbums.clear();
    m_artistTracks.clear();
    m_artistGroupedItems.clear();
    if (m_selectedArtist.empty()) {
      return;
    }
    // A track belongs to the artist when either its own artist credit or
    // its album artist matches (guest spots on other artists' albums
    // count), grouped into per-album sections, newest album first.
    const auto matches = [this](const Track& track) { return trackCreditsArtist(track, m_selectedArtist); };
    struct Section {
      const Album* album;
      std::vector<Track> tracks;
    };
    std::vector<Section> sections;
    for (const auto& album : m_library.albums) {
      std::vector<Track> sub;
      for (const Track& track : album.tracks) {
        if (matches(track)) {
          sub.push_back(track);
        }
      }
      if (!sub.empty()) {
        sections.push_back({&album, std::move(sub)});
      }
    }
    std::ranges::sort(sections, [](const Section& a, const Section& b) {
      if (a.album->year != b.album->year) {
        return a.album->year > b.album->year;
      }
      return a.album->title < b.album->title;
    });
    for (const Section& section : sections) {
      m_artistAlbums.push_back(section.album);
      const bool collapsed = m_collapsedAlbums.contains(section.album->key);
      ArtistGroupedItem header;
      header.isHeader = true;
      header.collapsed = collapsed;
      header.album = section.album;
      header.track = section.tracks.front();
      for (const Track& track : section.tracks) {
        header.albumUris.push_back(track.uri);
      }
      m_artistGroupedItems.push_back(std::move(header));
      for (const Track& track : section.tracks) {
        m_artistTracks.push_back(track);
        if (!collapsed) {
          ArtistGroupedItem item;
          item.track = track;
          m_artistGroupedItems.push_back(std::move(item));
        }
      }
    }
  }

  void Application::openFolder(const std::string& path) {
    m_folderPath = path;
    m_detailScrollState = ScrollViewState{};
    requestFolderListing(path);
    requestRebuild();
  }

  void Application::navigateUpFolder() {
    const std::string parent = parentFolderPath(m_folderPath);
    if (parent != m_folderPath) {
      openFolder(parent);
    }
  }

  void Application::requestFolderListing(const std::string& path) {
    auto it = m_folderCache.find(path);
    if (it != m_folderCache.end()) {
      adoptFolderListing(it->second);
      return;
    }
    m_folderLoaded = false;
    if (m_folderRequestedFor.has_value() && *m_folderRequestedFor == path) {
      return;
    }
    m_folderRequestedFor = path;
    m_folderError.clear();
    m_worker->loadFolder(path);
  }

  void Application::adoptFolderListing(const FolderListing& listing) {
    m_folderListing = listing;
    m_folderLoaded = true;
    m_folderRequestedFor.reset();
    m_folderError.clear();
    m_folderTrackCounts.clear();
    m_folderTrackCounts.reserve(listing.subfolders.size());
    for (const auto& subfolder : listing.subfolders) {
      m_folderTrackCounts.push_back(countTracksUnderFolder(m_library.allTracks, subfolder));
    }
    applySearchFilters();
  }

  void Application::initMillerFromPath(const std::string& path) {
    std::vector<std::string> chain;
    std::string cur = path;
    while (true) {
      chain.push_back(cur);
      if (cur.empty()) {
        break;
      }
      const std::string parent = parentFolderPath(cur);
      if (parent == cur) {
        break;
      }
      cur = parent;
    }
    std::reverse(chain.begin(), chain.end());
    if (chain.size() > 6) {
      chain.erase(chain.begin(), chain.end() - 6);
    }
    m_millerLevels.clear();
    for (auto& levelPath : chain) {
      MillerLevel level;
      level.path = std::move(levelPath);
      m_millerLevels.push_back(std::move(level));
    }
    for (auto& state : m_millerScrollStates) {
      state = ScrollViewState{};
    }
  }

  void Application::refreshMillerLevels() {
    if (m_millerLevels.empty() || m_millerLevels.back().path != m_folderPath) {
      initMillerFromPath(m_folderPath);
    }
    for (auto& level : m_millerLevels) {
      const auto it = m_folderCache.find(level.path);
      if (it == m_folderCache.end()) {
        requestMillerListing(level.path);
        level.loaded = false;
        level.filtered = FolderListing{};
        level.filtered.path = level.path;
        level.filteredCounts.clear();
        continue;
      }
      const FolderListing& cached = it->second;
      const bool stale = !level.loaded || level.listing.subfolders.size() != cached.subfolders.size() ||
                         level.listing.tracks.size() != cached.tracks.size() ||
                         (!cached.tracks.empty() &&
                          (level.listing.tracks.empty() || level.listing.tracks.front().uri != cached.tracks.front().uri ||
                           level.listing.tracks.back().uri != cached.tracks.back().uri));
      if (stale) {
        level.listing = cached;
        level.counts.clear();
        level.counts.reserve(cached.subfolders.size());
        for (const auto& subfolder : cached.subfolders) {
          level.counts.push_back(countTracksUnderFolder(m_library.allTracks, subfolder));
        }
        level.loaded = true;
      }
      filterFolderListingInto(level.listing, level.counts, m_foldersQuery, m_foldersSort, level.filtered,
                              level.filteredCounts);
    }
  }

  void Application::requestMillerListing(const std::string& path) {
    if (m_worker == nullptr || m_folderCache.contains(path) || m_millerRequested.contains(path)) {
      return;
    }
    m_millerRequested.insert(path);
    m_worker->loadFolder(path);
  }

  void Application::openMillerFolder(int column, const std::string& path) {
    if (column < 0) {
      return;
    }
    if (column + 1 >= static_cast<int>(m_millerLevels.size())) {
      if (m_millerLevels.size() >= 6) {
        initMillerFromPath(path);
      } else {
        MillerLevel level;
        level.path = path;
        m_millerLevels.push_back(std::move(level));
        if (column + 1 < static_cast<int>(m_millerScrollStates.size())) {
          m_millerScrollStates[static_cast<std::size_t>(column + 1)] = ScrollViewState{};
        }
      }
    } else {
      m_millerLevels.resize(static_cast<std::size_t>(column + 2));
      auto& level = m_millerLevels[static_cast<std::size_t>(column + 1)];
      if (level.path != path) {
        level = MillerLevel{};
        level.path = path;
        if (column + 1 < static_cast<int>(m_millerScrollStates.size())) {
          m_millerScrollStates[static_cast<std::size_t>(column + 1)] = ScrollViewState{};
        }
      }
    }
    m_folderPath = path;
    requestRebuild();
  }

  void Application::openPlaylist(const std::string& name) {
    m_selectedPlaylist = name;
    m_playlistTracks.clear();
    m_playlistTracksLoaded = false;
    m_playlistQuery.clear();
    m_visiblePlaylistTracks.clear();
    m_page = Page::PlaylistDetail;
    m_worker->loadPlaylistTracks(name);
    requestRebuild();
  }

  std::filesystem::path Application::artCachePathForKey(const std::string& key) const {
    std::filesystem::path base;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && xdg[0] != '\0') {
      base = xdg;
    } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
      base = std::filesystem::path(home) / ".cache";
    } else {
      base = "/tmp";
    }
    return base / "sirinia" / "art" / artCacheFileName(key);
  }

  std::filesystem::path Application::artCachePathFor(const Album& album) const {
    return artCachePathForKey(artKeyForAlbum(album));
  }

  std::string Application::artPathForKey(const std::string& key) {
    auto it = m_artByKey.find(key);
    if (it != m_artByKey.end()) {
      return it->second;
    }
    if (m_artRequested.contains(key) || m_artFailed.contains(key)) {
      return {};
    }
    // One stat for a not-yet-requested track: a warm cache from a previous
    // run makes most artwork available on the first bind. Keyed by track
    // URI, so queue/folder tracks work even outside the library.
    const auto path = artCachePathForKey(key);
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec) && std::filesystem::file_size(path, ec) > 0 && !ec) {
      m_artByKey[key] = path.string();
      return path.string();
    }
    return {};
  }

  const std::string& Application::artPathFor(const Album& album) {
    static const std::string empty;
    const std::string key = artKeyForAlbum(album);
    const std::string path = artPathForKey(key);
    if (path.empty()) {
      return empty;
    }
    return m_artByKey[key];
  }

  void Application::requestArtworkFor(const Album& album) {
    if (m_library.mock) {
      return;
    }
    if (!m_library.connected) {
      return;
    }
    const std::string key = artKeyForAlbum(album);
    if (m_artRequested.contains(key) || m_artFailed.contains(key)) {
      return;
    }
    if (!artPathForKey(key).empty()) {
      return;
    }
    m_artRequested.insert(key);
    const std::string realUri = album.tracks.empty() ? std::string{} : album.tracks.front().realUri;
    if (m_worker != nullptr) {
      m_worker->fetchArtwork(key, album.firstUri, realUri, artCachePathFor(album));
    }
  }

  std::string Application::artPathForTrack(const Track& track) { return artPathForKey(artKeyForTrack(track)); }

  void Application::requestArtworkForTrack(const Track& track) {
    if (m_library.mock) {
      return;
    }
    if (!m_library.connected) {
      return;
    }
    const std::string key = artKeyForTrack(track);
    if (m_artRequested.contains(key) || m_artFailed.contains(key)) {
      return;
    }
    if (!artPathForKey(key).empty()) {
      return;
    }
    m_artRequested.insert(key);
    if (m_worker != nullptr) {
      m_worker->fetchArtwork(key, track.uri, track.realUri, artCachePathForKey(key));
    }
  }

  std::string Application::artPathForArtist(const std::string& name) {
    if (const auto it = m_artistArtByName.find(name); it != m_artistArtByName.end()) {
      return it->second;
    }
    if (const auto cached = m_artistArtwork.cachedPath(name)) {
      m_artistArtByName[name] = *cached;
      return *cached;
    }
    return {};
  }

  void Application::requestArtistArtwork(const std::string& name) {
    if (name.empty() || !m_artistImagesEnabled) {
      return;
    }
    m_artistArtwork.request(name);
  }

  void Application::applyArtistArtwork(ArtistArtworkUpdate update) {
    if (!update.ok || update.path.empty()) {
      return;
    }
    m_artistArtByName[update.artist] = update.path;
    if (m_page == Page::ArtistDetail && m_selectedArtist == update.artist) {
      m_rebuildRequested = true;
      requestLayout();
      return;
    }
    if (m_page == Page::Artists && m_listView != nullptr) {
      for (std::size_t i = 0; i < m_artists.size(); ++i) {
        if (m_artists[i].name == update.artist) {
          m_listView->notifyItemChanged(i);
          break;
        }
      }
    }
  }

  void Application::setArtistImagesEnabled(bool enabled) {
    m_artistImagesEnabled = enabled;
    m_artistArtwork.setEnabled(enabled);
    saveArtistImagesEnabled(enabled);
    requestRebuild();
  }

  void Application::setAppearanceMode(const std::string& mode) {
    m_appearanceMode = mode;
    setSetting("appearance.mode", mode);
    if (mode != "custom") {
      // A live preview must not leak into other modes.
      m_customPreview.reset();
      m_customStaged.clear();
      m_colorPickerRole.reset();
    }
    requestRebuild();
  }

  void Application::setAppearanceBuiltin(const std::string& name) {
    m_appearanceBuiltin = name;
    setSetting("appearance.builtin", name);
    if (m_appearanceMode != "builtin") {
      m_appearanceMode = "builtin";
      setSetting("appearance.mode", "builtin");
    }
    requestRebuild();
  }

  void Application::previewCustomColors(std::map<ColorRole, std::string> staged) {
    // Temporary: the watcher applies the staged set instead of the
    // stored one; Keep (apply) or Revert ends the preview. Staged
    // field texts are kept in sync so the rebuild below preserves them.
    m_customStaged = staged;
    m_customPreview = std::move(staged);
    m_colorPickerRole.reset();
    m_appearanceNote.clear();
    requestRebuild();
  }

  void Application::applyCustomColors(std::map<ColorRole, std::string> staged) {
    m_customColors.clear();
    for (const auto& def : customColorRoles()) {
      const auto it = staged.find(def.role);
      const std::string value = it == staged.end() ? std::string{} : it->second;
      setSetting(def.settingKey, value);
      if (!value.empty()) {
        m_customColors[def.role] = value;
      }
    }
    m_customPreview.reset();
    m_customStaged.clear();
    m_colorPickerRole.reset();
    m_appearanceNote = "Custom colors applied.";
    requestRebuild();
  }

  std::map<ColorRole, std::string> Application::captureCustomColorFields() {
    std::map<ColorRole, std::string> staged;
    const auto roles = customColorRoles();
    for (std::size_t i = 0; i < roles.size() && i < m_customColorInputs.size(); ++i) {
      if (m_customColorInputs[i] == nullptr) {
        continue;
      }
      std::string text = m_customColorInputs[i]->value();
      const auto first = text.find_first_not_of(" \t");
      if (first == std::string::npos) {
        continue;
      }
      const auto last = text.find_last_not_of(" \t");
      text = text.substr(first, last - first + 1);
      if (text.front() != '#') {
        text = "#" + text;
      }
      staged[roles[i].role] = text;
    }
    return staged;
  }

  void Application::previewCustomColorFields() {
    auto staged = captureCustomColorFields();
    for (const auto& [role, hex] : staged) {
      Color parsed;
      if (hex.size() != 7 || !tryParseHexColor(hex, parsed)) {
        std::string label = "color";
        for (const auto& def : customColorRoles()) {
          if (def.role == role) {
            label = def.label;
          }
        }
        m_customStaged = staged;
        m_appearanceNote = std::format("Invalid hex {} for {}; nothing applied.", hex, label);
        requestRebuild();
        return;
      }
    }
    previewCustomColors(std::move(staged));
  }

  void Application::applyCustomColorFields() {
    auto staged = captureCustomColorFields();
    for (const auto& [role, hex] : staged) {
      Color parsed;
      if (hex.size() != 7 || !tryParseHexColor(hex, parsed)) {
        std::string label = "color";
        for (const auto& def : customColorRoles()) {
          if (def.role == role) {
            label = def.label;
          }
        }
        m_customStaged = staged;
        m_appearanceNote = std::format("Invalid hex {} for {}; nothing applied.", hex, label);
        requestRebuild();
        return;
      }
    }
    applyCustomColors(std::move(staged));
  }

  void Application::revertCustomColors() {
    m_customPreview.reset();
    m_customStaged.clear();
    m_colorPickerRole.reset();
    m_appearanceNote.clear();
    requestRebuild();
  }

  void Application::setAppearanceCustom(const std::string& name) {
    m_appearanceCustom = name;
    setSetting("appearance.custom", name);
    m_appearanceMode = "custom";
    setSetting("appearance.mode", "custom");
    requestRebuild();
  }

  void Application::setAppearanceScheme(const std::string& scheme) {
    m_appearanceScheme = scheme;
    setSetting("appearance.scheme", scheme);
    requestRebuild();
  }

  void Application::setReduceAnimations(bool reduce) {
    m_reduceAnimations = reduce;
    setSetting("appearance.reduceAnimations", reduce ? "1" : "0");
    MotionService::instance().setEnabled(!reduce);
  }

  void Application::setCornerRadiusScale(double scale) {
    const float clamped = std::clamp(static_cast<float>(scale), 0.5F, 2.0F);
    Style::setCornerRadiusScale(clamped);
    setSetting("appearance.cornerRadius", std::format("{:.2f}", clamped));
    if (m_surface != nullptr) {
      m_surface->requestLayout();
    }
  }

  void Application::resetAppearanceSettings() {
    m_appearanceMode = "auto";
    setSetting("appearance.mode", "auto");
    m_appearanceScheme = "auto";
    setSetting("appearance.scheme", "auto");
    m_appearanceBuiltin = "Ayu";
    setSetting("appearance.builtin", "Ayu");
    m_appearanceCustom.clear();
    setSetting("appearance.custom", "");
    m_customColors.clear();
    m_customStaged.clear();
    m_customPreview.reset();
    m_colorPickerRole.reset();
    for (const auto& def : customColorRoles()) {
      setSetting(def.settingKey, "");
    }
    m_reduceAnimations = false;
    setSetting("appearance.reduceAnimations", "0");
    MotionService::instance().setEnabled(true);
    Style::setCornerRadiusScale(1.0F);
    setSetting("appearance.cornerRadius", "1.00");
    m_windowControls = false;
    setSetting("appearance.windowControls", "0");
    if (m_surface != nullptr) {
      m_surface->setUseSSD(true);
    }
    m_appearanceNote.clear();
    requestRebuild();
  }

  void Application::setWindowControlsEnabled(bool enabled) {
    m_windowControls = enabled;
    setSetting("appearance.windowControls", enabled ? "1" : "0");
    if (m_surface != nullptr) {
      m_surface->setUseSSD(!enabled);
    }
    requestRebuild();
  }

  void Application::commitStreamPort(const std::string& text) {
    const auto parsed = parseMpdPort(text);
    if (!parsed.has_value()) {
      m_streamPortText = std::to_string(m_streamPort);
      m_streamSettingsError = std::format("Stream port must be 1–65535 — reverted to {}.", m_streamPort);
      requestRebuild();
      return;
    }
    m_streamPort = *parsed;
    m_streamPortText = std::to_string(m_streamPort);
    m_streamSettingsError.clear();
    setSetting("mpd.streamPort", m_streamPortText);
    requestRebuild();
  }

  void Application::commitStreamPath(const std::string& text) {
    std::string path = trimField(text);
    while (!path.empty() && path.front() == '/') {
      path.erase(path.begin());
    }
    const bool hasWhitespace =
        std::ranges::any_of(path, [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
    if (path.empty() || hasWhitespace) {
      m_streamPathText = m_streamPath;
      m_streamSettingsError = "Stream path must be non-empty and contain no spaces — reverted to '" +
          m_streamPath + "'.";
      requestRebuild();
      return;
    }
    m_streamPath = path;
    m_streamPathText = path;
    m_streamSettingsError.clear();
    setSetting("mpd.streamPath", m_streamPath);
    requestRebuild();
  }

  std::string Application::mpvExecutablePath() const {
    return findExecutableOnPath("mpv", envOrEmpty("PATH"));
  }

  void Application::attachWorkerCallback(IMusicBackend* worker) {
    if (worker == nullptr) {
      return;
    }
    std::weak_ptr<void> guard = m_aliveGuard;
    worker->setUpdateCallback([this, guard, worker](WorkerUpdate update) mutable {
      if (guard.expired()) {
        return;
      }
      applyWorkerUpdate(std::move(update), worker);
    });
  }

  void Application::refreshWorkerAliases() {
    if (m_browseOwned != nullptr && m_playbackOwned != nullptr) {
      m_worker = m_browseOwned.get();
      m_playbackWorker = m_playbackOwned.get();
    } else if (m_browseOwned != nullptr) {
      m_worker = m_browseOwned.get();
      m_playbackWorker = m_worker;
      m_playbackKind = m_browseKind;
      m_playbackCapabilities = m_backendCapabilities;
    } else if (m_playbackOwned != nullptr) {
      m_playbackWorker = m_playbackOwned.get();
      m_worker = m_playbackWorker;
      m_browseKind = m_playbackKind;
      m_backendCapabilities = m_playbackCapabilities;
    }
  }

  void Application::stopAllWorkers() {
    if (m_mpdProber != nullptr) {
      m_mpdProber->setUpdateCallback(nullptr);
      m_mpdProber->stop();
      m_mpdProber.reset();
    }
    m_obProbeAwaiting = false;
    if (m_browseOwned != nullptr) {
      m_browseOwned->setUpdateCallback(nullptr);
      m_browseOwned->stop();
    }
    if (m_playbackOwned != nullptr) {
      m_playbackOwned->setUpdateCallback(nullptr);
      m_playbackOwned->stop();
    }
    m_browseOwned.reset();
    m_playbackOwned.reset();
    m_worker = nullptr;
    m_playbackWorker = nullptr;
  }

  void Application::ensurePlaybackFollowsBrowse() {
    if (m_worker == nullptr) {
      return;
    }
    if (m_playbackWorker == m_worker) {
      m_playbackKind = m_browseKind;
      m_playbackCapabilities = m_backendCapabilities;
      return;
    }
    // Distinct playback backend: starting playback from the browsing
    // source replaces it (its queue/playback belong to that source).
    // No cross-source coordination beyond this hand-over — except
    // pausing audible playback first when the old source's stop()
    // would not silence it (server-side MPD playback survives a
    // disconnect; the local engine process does not).
    if (m_playback.state == PlayState::Play) {
      m_playbackWorker->pauseForHandover();
    }
    if (m_playbackOwned != nullptr) {
      m_playbackOwned->setUpdateCallback(nullptr);
      m_playbackOwned->stop();
      m_playbackOwned.reset();
    }
    m_playback = PlaybackSnapshot{};
    m_playbackUpdatedAt = std::chrono::steady_clock::now();
    m_audioOutputs.clear();
    m_audioOutputsLoaded = false;
    m_audioOutputsError.clear();
    if (m_streamPlayer != nullptr) {
      m_streamPlayer->stop();
    }
    hideOutputsPopup();
    clearQueueUndo();
    m_lyricsUri.clear();
    m_lyricsLines.clear();
    m_lyricsLoaded = false;
    m_npOverrideTrack.reset();
    refreshWorkerAliases();
    if (m_browseKind == BackendKind::Mpd && m_worker != nullptr) {
      m_worker->loadOutputs();
    }
    syncPlaybackBar();
    refreshStatusLabels();
  }

  void Application::playBrowseContext(std::vector<std::string> uris, int startIndex) {
    if (uris.empty()) {
      return;
    }
    ensurePlaybackFollowsBrowse();
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->playContext(std::move(uris), startIndex);
    }
  }

  void Application::playBrowsePlaylist(const std::string& name) {
    ensurePlaybackFollowsBrowse();
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->playPlaylist(name);
    }
  }

  void Application::playBrowseFolder(const std::string& path, const std::string& startUri) {
    ensurePlaybackFollowsBrowse();
    if (m_playbackWorker != nullptr) {
      m_playbackWorker->playFolder(path, startUri);
    }
  }

  std::string Application::sourceName(BackendKind kind) const {
    switch (kind) {
    case BackendKind::Local:
      return "Local Library";
    case BackendKind::Mock:
      return "Demo library";
    case BackendKind::Mpd:
      return "MPD server";
    }
    return "MPD server";
  }

  const char* Application::sourceGlyph(BackendKind kind) const {
    switch (kind) {
    case BackendKind::Local:
      return "database";
    case BackendKind::Mock:
      return "ghost";
    case BackendKind::Mpd:
      return "server";
    }
    return "server";
  }

  bool Application::sourceConfigured(BackendKind kind) const {
    switch (kind) {
    case BackendKind::Mock:
      // Demo library: available only in --debug mode.
      return g_debugMode;
    case BackendKind::Local: {
      if (const auto value = getSetting("sources.local")) {
        return *value == "1";
      }
      return getSetting("backend.kind").value_or("") == "local" ||
          getSetting("local.musicDir").has_value();
    }
    case BackendKind::Mpd: {
      if (const auto value = getSetting("sources.mpd")) {
        return *value == "1";
      }
      return envMpdEndpoint().has_value() || savedMpdEndpoint().has_value() ||
          getSetting("mpd.setupDone").value_or("") == "1" ||
          getSetting("backend.kind").value_or("") == "mpd";
    }
    }
    return false;
  }

  std::vector<BackendKind> Application::configuredSources() const {
    std::vector<BackendKind> sources;
    for (const BackendKind kind : {BackendKind::Local, BackendKind::Mpd, BackendKind::Mock}) {
      if (sourceConfigured(kind)) {
        sources.push_back(kind);
      }
    }
    return sources;
  }

  void Application::showSourceMenu(Node* anchor, float offsetX, float offsetY) {
    // Horizontal glyph-only strip (no labels; names are in tooltips),
    // opening to the right of the rail-top selector button. Reuses the
    // entity-menu overlay/member machinery so Esc, outside-click and
    // scene rebuilds dismiss it exactly like other menus.
    if (anchor == nullptr || m_sceneRoot == nullptr || m_renderer == nullptr) {
      return;
    }
    hideEntityMenu();
    const float sceneW = m_sceneRoot->width();
    const float sceneH = m_sceneRoot->height();

    auto overlay = ui::inputArea({
        .acceptedButtons = InputArea::buttonMask(BTN_LEFT),
        .hitShape = InputArea::HitShape::Rect,
        .width = sceneW,
        .height = sceneH,
        .zIndex = 999,
        .participatesInLayout = false,
        .onClick = [this](const InputArea::PointerData&) {
          DeferredCall::callLater([this] { hideEntityMenu(); });
        },
        .configure = [](InputArea& inputArea) { inputArea.setTabStop(false); },
    });
    m_menuOverlayNode = static_cast<Node*>(m_sceneRoot->addChild(std::move(overlay)));

    auto strip = ui::row({
        .align = FlexAlign::Center,
        .gap = 6.0F,
        .padding = 6.0F,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
        .styleRadius = Style::radiusMd,
        .border = colorSpecFromRole(ColorRole::OutlineVariant),
    });
    strip->setZIndex(1000);
    const auto addStripButton = [&](BackendKind kind) {
      const bool active = kind == m_browseKind;
      // MPD has an official icon in system icon themes (mpd.svg);
      // fall back to the generic server glyph when the theme has none.
      const std::string iconPath =
          kind == BackendKind::Mpd ? std::string(themeIconPath("mpd", 48)) : std::string{};
      auto props = ui::ButtonProps{
          .selected = active,
          .variant = ButtonVariant::Ghost,
          .tooltip = active ? std::format("{} (current)", sourceName(kind)) : sourceName(kind),
          .minWidth = 40.0F,
          .minHeight = 40.0F,
          .styleRadius = Style::radiusMd,
          .width = 40.0F,
          .height = 40.0F,
          .onClick = [this, kind] {
            DeferredCall::callLater([this, kind] {
              hideEntityMenu();
              switchBrowseSource(kind);
            });
          },
          .configure = [](Button& button) {
            button.setTabStop(false);
            button.setClipChildren(true);
          },
      };
      if (iconPath.empty()) {
        props.glyph = sourceGlyph(kind);
        props.glyphSize = 20.0F;
      }
      Button* raw = static_cast<Button*>(strip->addChild(ui::button(std::move(props))));
      if (!iconPath.empty()) {
        // Plain image child, NOT setGlyphImageSource: the latter renders
        // as a palette-tinted alpha mask (solid silhouette), while the
        // official icon should keep its colors.
        auto img = ui::image({.fit = ImageFit::Cover, .participatesInLayout = false});
        Image* imgRaw = static_cast<Image*>(raw->addChild(std::move(img)));
        imgRaw->setSourceFile(*m_renderer, iconPath, ImageSourceOptions{.targetSize = 96});
        imgRaw->setFrameSize(28.0F, 28.0F);
        imgRaw->setPosition(6.0F, 6.0F);
      }
    };
    for (const BackendKind kind : configuredSources()) {
      addStripButton(kind);
    }

    strip->measure(*m_renderer, LayoutConstraints::unconstrained());
    const float menuW = strip->width();
    const float menuH = strip->height();
    m_menuNode = static_cast<Node*>(m_sceneRoot->addChild(std::move(strip)));
    m_menuNode->layout(*m_renderer);

    float anchorX = 0.0F;
    float anchorY = 0.0F;
    Node::mapToScene(anchor, offsetX, offsetY, anchorX, anchorY);
    const float x = std::clamp(anchorX, 4.0F, std::max(4.0F, sceneW - menuW - 4.0F));
    const float y = std::clamp(anchorY, 4.0F, std::max(4.0F, sceneH - menuH - 4.0F));
    m_menuNode->setPosition(x, y);

    m_menuVisible = true;
    requestLayout();
  }

  IMusicBackend* Application::ensureMpdProber() {
    if (m_mpdProber == nullptr) {
      m_mpdProber = makeBackendForKind(BackendKind::Mpd);
      attachWorkerCallback(m_mpdProber.get());
      m_mpdProber->start();
    }
    return m_mpdProber.get();
  }

  IMusicBackend* Application::mpdConfigWorker() {
    if (m_browseKind == BackendKind::Mpd && m_worker != nullptr) {
      return m_worker;
    }
    if (m_playbackKind == BackendKind::Mpd && m_playbackWorker != nullptr) {
      return m_playbackWorker;
    }
    return ensureMpdProber();
  }

  void Application::switchBrowseSource(BackendKind kind, bool resetPlayback) {
    if (kind == m_browseKind && m_worker != nullptr && !resetPlayback) {
      return;
    }
    const BackendKind oldPlaybackKind = m_playbackKind;
    const bool hadDistinctPlayback =
        m_playbackWorker != nullptr && m_worker != nullptr && m_playbackWorker != m_worker;
    // Preserve a distinct playback backend (the bar keeps showing
    // that source) unless the caller resets playback. Aliased at
    // switch time: ownership of the shared instance moves to the
    // playback slot so it survives the browsing switch.
    const bool preservePlayback = !resetPlayback && m_playbackWorker != nullptr;
    bool reusePlayback = false;
    if (preservePlayback) {
      if (!hadDistinctPlayback && m_browseOwned != nullptr) {
        m_playbackOwned = std::move(m_browseOwned);
        m_playbackWorker = m_playbackOwned.get();
      } else if (hadDistinctPlayback && kind == oldPlaybackKind && m_playbackOwned != nullptr) {
        reusePlayback = true;
      }
    }
    // Stop the old browsing instance when it is not surviving as the
    // playback backend.
    if (m_browseOwned != nullptr) {
      m_browseOwned->setUpdateCallback(nullptr);
      m_browseOwned->stop();
      m_browseOwned.reset();
    }
    m_worker = nullptr;
    if (reusePlayback) {
      m_browseOwned = std::move(m_playbackOwned);
    } else if (!preservePlayback && hadDistinctPlayback && m_playbackOwned != nullptr) {
      m_playbackOwned->setUpdateCallback(nullptr);
      m_playbackOwned->stop();
      m_playbackOwned.reset();
    }
    if (!preservePlayback) {
      m_playbackWorker = nullptr;
    }

    setSetting("backend.kind", backendKindName(kind));
    m_browseKind = kind;
    // Replace the browsing surface wholesale (sources are never
    // merged); the playback snapshot only resets with playback.
    hideOutputsPopup();
    m_connTestedValid = false;
    m_connProbeAwaiting = false;
    m_connApplyAwaiting = false;
    m_connMessage.clear();
    m_connMessageIsError = false;
    if (!preservePlayback) {
      m_audioOutputs.clear();
      m_audioOutputsLoaded = false;
      m_audioOutputsError.clear();
      if (m_streamPlayer != nullptr) {
        m_streamPlayer->stop();
      }
      clearQueueUndo();
      m_lyricsUri.clear();
      m_lyricsLines.clear();
      m_lyricsLoaded = false;
      m_npOverrideTrack.reset();
      m_playback = PlaybackSnapshot{};
      m_playbackKind = kind;
    }
    m_library = LibrarySnapshot{};
    m_playlistTracks.clear();
    m_playlistTracksLoaded = false;
    m_selectedPlaylist.clear();
    m_playlistQuery.clear();
    m_visiblePlaylistTracks.clear();
    m_selectedArtist.clear();
    m_artistAlbums.clear();
    m_artistTracks.clear();
    m_artistGroupedItems.clear();
    m_selectedAlbumKey.clear();
    m_artistFilter.clear();
    m_albumOpenedFromArtist = false;
    m_folderPath.clear();
    m_folderListing = FolderListing{};
    m_folderLoaded = false;
    m_folderRequestedFor.reset();
    m_folderError.clear();
    m_folderCache.clear();
    m_millerLevels.clear();
    m_millerRequested.clear();
    m_albumsQuery.clear();
    m_artistsQuery.clear();
    m_tracksQuery.clear();
    m_foldersQuery.clear();
    m_playlistsQuery.clear();
    m_queueQuery.clear();
    if (m_globalSearchOpen) {
      closeGlobalSearch();
    }

    const bool freshBrowse = !reusePlayback;
    if (freshBrowse) {
      m_browseOwned = makeBackendForKind(kind);
    }
    m_worker = m_browseOwned.get();
    m_backendCapabilities = m_worker->capabilities();
    if (m_playbackOwned != nullptr) {
      m_playbackWorker = m_playbackOwned.get();
    } else {
      m_playbackWorker = m_worker;
      m_playbackKind = kind;
      m_playbackCapabilities = m_backendCapabilities;
    }
    // Adopt the new source as the playback backend when nothing is
    // audibly playing on the preserved one: the bar then syncs to the
    // new backend's current playback state (e.g. an MPD server that is
    // already streaming) instead of showing the idle old source. An
    // actively playing preserved backend still wins; the usual
    // handover applies when the user next plays from the browsed source.
    if (preservePlayback && m_playbackOwned != nullptr && m_playback.state != PlayState::Play) {
      m_playbackOwned->setUpdateCallback(nullptr);
      m_playbackOwned->stop();
      m_playbackOwned.reset();
      m_playbackWorker = m_worker;
      m_playbackKind = kind;
      m_playbackCapabilities = m_backendCapabilities;
      m_playback = PlaybackSnapshot{};
      m_audioOutputs.clear();
      m_audioOutputsLoaded = false;
      m_audioOutputsError.clear();
      if (m_streamPlayer != nullptr) {
        m_streamPlayer->stop();
      }
      clearQueueUndo();
      m_lyricsUri.clear();
      m_lyricsLines.clear();
      m_lyricsLoaded = false;
    }
    if (freshBrowse) {
      attachWorkerCallback(m_worker);
    }
    if (kind == BackendKind::Mpd) {
      m_mpdEndpoint = resolveMpdEndpointFromSettings();
      m_worker->configureBackend(backendConfigFor(m_mpdEndpoint.endpoint));
    } else if (kind == BackendKind::Local) {
      m_worker->configureBackend(BackendConfig{.endpoint = m_localMusicDir, .password = ""});
    } else {
      m_worker->configureBackend(BackendConfig{});
    }
    kLog.info("switching browsing source to {} (playlists={} outputs={} folders={} rescan={} artwork={} lyrics={})",
              backendKindName(kind), m_backendCapabilities.playlists, m_backendCapabilities.outputs,
              m_backendCapabilities.folders, m_backendCapabilities.rescan, m_backendCapabilities.artwork,
              m_backendCapabilities.lyrics);
    m_worker->start();
    m_worker->requestLoad();
    if (kind == BackendKind::Mpd && m_playbackWorker == m_worker) {
      m_worker->loadOutputs();
    }
    // First section the new source actually supports.
    if (m_backendCapabilities.albums) {
      m_page = Page::Albums;
    } else if (m_backendCapabilities.artists) {
      m_page = Page::Artists;
    } else if (m_backendCapabilities.tracks) {
      m_page = Page::Tracks;
    } else if (m_backendCapabilities.playlists) {
      m_page = Page::Playlists;
    } else {
      m_page = Page::Albums;
    }
    m_pageBeforeOverlay = m_page;
    // After the new backend is running: applySearchFilters can reach
    // requestMillerListing (Miller view), which needs a live worker.
    // rebuildVisibleAlbums first: m_visibleAlbums holds pointers into
    // m_library.albums, which we cleared above — leaving them stale
    // would let the Albums grid bind freed Album objects.
    rebuildVisibleAlbums();
    applySearchFilters();
    requestRebuild();
  }

  void Application::openOnboarding() {
    if (m_onboardingOpen) {
      return;
    }
    std::error_code ec;
    const bool localDirExists = std::filesystem::is_directory(m_localMusicDir, ec);
    m_setupProbe = probeLocalMpd(envOrEmpty("PATH"), envOrEmpty("XDG_RUNTIME_DIR"), envOrEmpty("HOME"));
    m_obEnableLocal = localDirExists || sourceConfigured(BackendKind::Local);
    m_obEnableMpd = m_setupProbe.tcpResponds || m_setupProbe.installed || sourceConfigured(BackendKind::Mpd);
    m_obLocalDir = m_localMusicDir;
    m_obLocalValidated = sourceConfigured(BackendKind::Local) && localDirExists;
    m_obLocalError.clear();
    const MpdEndpoint& current = m_mpdEndpoint.endpoint;
    m_obMpdHost = current.host;
    m_obMpdPortText = isMpdSocketHost(current.host) ? "" : std::to_string(current.port == 0 ? 6600 : current.port);
    m_obMpdPassword = current.password;
    m_obMpdMessage.clear();
    m_obMpdMessageIsError = false;
    m_obProbeAwaiting = false;
    m_obMpdTestedValid = false;
    m_obTestedEndpoint = MpdEndpoint{};
    m_obPendingEndpoint = MpdEndpoint{};
    m_obMpdWasConfigured = sourceConfigured(BackendKind::Mpd);
    m_obStep = 0;
    m_onboardingOpen = true;
    m_onboardingJustOpened = true;
    if (m_globalSearchOpen) {
      closeGlobalSearch();
    }
    requestRebuild();
  }

  std::optional<MpdEndpoint> Application::onboardingMpdCandidate(std::string& error) const {
    const std::string host = trimField(m_obMpdHost);
    MpdEndpoint endpoint;
    endpoint.host = host;
    endpoint.password = m_obMpdPassword;
    if (host.empty()) {
      error = "Enter a host name (e.g. localhost) or a Unix socket path.";
      return std::nullopt;
    }
    if (isMpdSocketHost(host)) {
      endpoint.port = 0;
    } else if (const auto port = parseMpdPort(m_obMpdPortText)) {
      endpoint.port = *port;
    } else {
      error = "Port must be a number between 1 and 65535.";
      return std::nullopt;
    }
    return endpoint;
  }

  bool Application::onboardingMpdTested() const {
    if (!m_obMpdTestedValid) {
      return false;
    }
    std::string error;
    const auto candidate = onboardingMpdCandidate(error);
    return candidate.has_value() && *candidate == m_obTestedEndpoint;
  }

  void Application::testOnboardingMpd() {
    if (m_obProbeAwaiting) {
      return;
    }
    std::string error;
    const auto candidate = onboardingMpdCandidate(error);
    if (!candidate.has_value()) {
      m_obMpdMessage = error;
      m_obMpdMessageIsError = true;
      m_obMpdTestedValid = false;
      requestRebuild();
      return;
    }
    m_obPendingEndpoint = *candidate;
    m_obMpdTestedValid = false;
    m_obProbeAwaiting = true;
    m_obMpdMessage = std::format("Testing {}…", displayMpdEndpoint(*candidate));
    m_obMpdMessageIsError = false;
    kLog.info("onboarding: testing MPD connection at {}", displayMpdEndpoint(*candidate));
    ensureMpdProber()->probeEndpoint(backendConfigFor(*candidate));
    requestRebuild();
  }

  void Application::onboardingContinueFromWelcome() {
    m_obStep = m_obEnableLocal ? 1 : (m_obEnableMpd ? 2 : 3);
    requestRebuild();
  }

  void Application::onboardingBack() {
    int step = m_obStep - 1;
    while (step == 1 && !m_obEnableLocal) {
      step = 0;
    }
    while (step == 2 && !m_obEnableMpd) {
      step = 1;
    }
    m_obStep = std::max(0, step);
    requestRebuild();
  }

  void Application::onboardingContinueFromLocal() {
    const std::string dir = expandHomePath(m_obLocalInput != nullptr ? m_obLocalInput->value() : m_obLocalDir);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
      m_obLocalError = "Music folder not found: " + dir;
      m_obLocalValidated = false;
      requestRebuild();
      return;
    }
    m_obLocalDir = dir;
    m_obLocalValidated = true;
    m_obLocalError.clear();
    m_obStep = m_obEnableMpd ? 2 : 3;
    requestRebuild();
  }

  void Application::onboardingSkipLocal() {
    m_obEnableLocal = false;
    m_obLocalValidated = false;
    m_obStep = m_obEnableMpd ? 2 : 3;
    requestRebuild();
  }

  void Application::onboardingSkipMpd() {
    m_obEnableMpd = false;
    m_obMpdTestedValid = false;
    m_obMpdWasConfigured = false;
    m_obStep = 3;
    requestRebuild();
  }

  void Application::onboardingContinueFromMpd() {
    if (!onboardingMpdTested()) {
      m_obMpdMessage = "Test the connection first — Continue unlocks once the test "
                       "passes for exactly these values (or skip MPD on this step).";
      m_obMpdMessageIsError = true;
      requestRebuild();
      return;
    }
    m_obStep = 3;
    requestRebuild();
  }

  void Application::finishOnboarding() {
    if (!m_onboardingOpen) {
      return;
    }
    m_obProbeAwaiting = false;
    if (m_mpdProber != nullptr) {
      m_mpdProber->setUpdateCallback(nullptr);
      m_mpdProber->stop();
      m_mpdProber.reset();
    }
    bool useLocal = m_obEnableLocal && m_obLocalValidated;
    bool useMpd = m_obEnableMpd && (onboardingMpdTested() || m_obMpdWasConfigured);
    if (useLocal) {
      const std::string dir = expandHomePath(m_obLocalDir);
      std::error_code ec;
      if (!std::filesystem::is_directory(dir, ec)) {
        useLocal = false;
      } else {
        m_localMusicDir = dir;
        m_localDirText = dir;
        setSetting("local.musicDir", dir);
      }
    }
    if (useMpd) {
      std::string error;
      if (const auto candidate = onboardingMpdCandidate(error)) {
        saveMpdEndpointSettings(*candidate);
        m_mpdEndpoint = resolveMpdEndpointFromSettings();
      } else {
        useMpd = false;
      }
    }
    if (!useLocal && !useMpd && !g_debugMode) {
      // Neither configured in normal mode: start on the default MPD
      // connection (the demo library is debug-only).
      useMpd = true;
    }
    setSetting("sources.local", useLocal ? "1" : "0");
    setSetting("sources.mpd", useMpd ? "1" : "0");
    setSetting("onboarding.done", "1");
    setSetting("mpd.setupDone", "1");
    const BackendKind chosen = useLocal ? BackendKind::Local : (useMpd ? BackendKind::Mpd : BackendKind::Mock);
    kLog.info("onboarding finished: local={} mpd={} -> browsing {}", useLocal, useMpd, backendKindName(chosen));
    m_onboardingOpen = false;
    switchBrowseSource(chosen, true);
    requestRebuild();
  }

  void Application::commitLocalMusicDir(const std::string& text) {
    const std::string dir = expandHomePath(text);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
      m_localDirError = "Music folder not found: " + dir;
      requestRebuild();
      return;
    }
    m_localDirError.clear();
    m_localMusicDir = dir;
    m_localDirText = dir;
    setSetting("local.musicDir", dir);
    setSetting("sources.local", "1");
    if (m_browseKind == BackendKind::Local && m_worker != nullptr) {
      m_worker->requestReconnect(BackendConfig{.endpoint = dir, .password = ""});
    }
    requestRebuild();
  }

  double Application::effectivePlaybackSeconds() const {
    double elapsed = m_playback.elapsedSeconds;
    if (m_playback.state == PlayState::Play) {
      const double delta =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - m_playbackUpdatedAt).count();
      if (delta > 0.0 && delta < 10.0) {
        elapsed += delta;
      }
    }
    return elapsed;
  }

  void Application::syncConnectionFields(const MpdEndpoint& endpoint) {
    m_connText = connectionStringForEndpoint(endpoint);
    m_connPassword = endpoint.password;
    m_connProbeAwaiting = false;
    m_connApplyAwaiting = false;
    m_connTestedValid = false;
    m_connMessage.clear();
    m_connMessageIsError = false;
  }

  std::optional<MpdEndpoint> Application::connectionCandidate(std::string& error) const {
    // Member texts only: onChange keeps them synced with the widgets,
    // and this also runs during scene builds where the Input pointers
    // may still refer to the previous (destroyed) scene.
    const std::string text = m_connText;
    const std::string password = m_connPassword;
    ConnectionStringParse parsed = parseMpdConnectionString(text);
    if (!parsed.error.empty()) {
      error = parsed.error;
      return std::nullopt;
    }
    parsed.endpoint.password = password;
    return parsed.endpoint;
  }

  bool Application::connectionCandidateTested() const {
    if (!m_connTestedValid) {
      return false;
    }
    std::string ignored;
    const auto candidate = connectionCandidate(ignored);
    return candidate.has_value() && *candidate == m_connTestedEndpoint;
  }

  void Application::testConnectionCandidate() {
    if (m_connProbeAwaiting || m_connApplyAwaiting) {
      return;
    }
    std::string error;
    const auto candidate = connectionCandidate(error);
    if (!candidate.has_value()) {
      m_connTestedValid = false;
      m_connMessage = error;
      m_connMessageIsError = true;
      requestRebuild();
      return;
    }
    m_connPendingEndpoint = *candidate;
    m_connTestedValid = false;
    m_connProbeAwaiting = true;
    m_connMessage = std::format("Testing {}…", displayMpdEndpoint(*candidate));
    m_connMessageIsError = false;
    kLog.info("testing MPD connection at {}", displayMpdEndpoint(*candidate));
    if (IMusicBackend* prober = mpdConfigWorker()) {
      prober->probeEndpoint(backendConfigFor(*candidate));
    }
    requestRebuild();
  }

  void Application::applyConnectionCandidate() {
    if (m_connProbeAwaiting || m_connApplyAwaiting) {
      return;
    }
    std::string error;
    const auto candidate = connectionCandidate(error);
    if (!candidate.has_value()) {
      m_connMessage = error;
      m_connMessageIsError = true;
      requestRebuild();
      return;
    }
    if (!connectionCandidateTested()) {
      m_connMessage = "Test the connection first — Apply unlocks once the test "
                      "passes for exactly these values.";
      m_connMessageIsError = true;
      requestRebuild();
      return;
    }
    saveMpdEndpointSettings(*candidate);
    setSetting("sources.mpd", "1");
    m_mpdEndpoint = ResolvedMpdEndpoint{*candidate, MpdEndpointSource::Gui};
    m_connPendingEndpoint = *candidate;
    IMusicBackend* target = m_browseKind == BackendKind::Mpd
        ? m_worker
        : (m_playbackKind == BackendKind::Mpd ? m_playbackWorker : nullptr);
    if (target != nullptr) {
      m_connApplyAwaiting = true;
      m_connMessage = std::format("Connecting to {}…", displayMpdEndpoint(*candidate));
      m_connMessageIsError = false;
      kLog.info("connecting to MPD at {} (saved from Settings)", displayMpdEndpoint(*candidate));
      target->requestReconnect(backendConfigFor(*candidate));
    } else {
      // No live MPD source right now: the saved server joins the
      // source selector; switching to it connects.
      m_connApplyAwaiting = false;
      m_connMessage = std::format(
          "Saved {} — it is now in the source selector (top right). Switch to MPD to connect.",
          displayMpdEndpoint(*candidate));
      m_connMessageIsError = false;
    }
    requestRebuild();
  }

  void Application::setLocalStreamPlaybackEnabled(bool enabled) {
    m_localStreamPlayback = enabled;
    setSetting("stream.localPlayback", enabled ? "1" : "0");
    updateLocalStreamPlayback();
  }

  // Local listening: while the server plays with a stream (httpd/
  // shout) output enabled, mpv plays that stream on this machine.
  // Transport/queue stay on MPD; pause/track changes ride the
  // continuous stream (encoder silence while paused). Called on
  // every Playback/Outputs update (1 Hz poll included), so URL or
  // port/path setting changes apply within a second.
  void Application::updateLocalStreamPlayback() {
    if (m_streamPlayer == nullptr) {
      return;
    }
    if (m_playbackKind != BackendKind::Mpd) {
      m_streamPlayer->stop();
      return;
    }
    bool streamOutputOn = false;
    for (const AudioOutputInfo& output : m_audioOutputs) {
      if (output.enabled && isStreamOutputPlugin(output.plugin)) {
        streamOutputOn = true;
        break;
      }
    }
    const auto url = streamUrlHint(m_mpdEndpoint.endpoint, m_streamPort, m_streamPath);
    const bool want =
        m_localStreamPlayback && m_playback.connected && streamOutputOn && url.has_value();
    if (want) {
      m_streamPlayer->start(*url, m_playback.volume >= 0 ? m_playback.volume : 100);
    } else {
      m_streamPlayer->stop();
    }
  }

  void Application::refreshStatusLabels() {
    if (m_statusLabel != nullptr) {
      if (m_browseKind == BackendKind::Local) {
        m_statusLabel->setText(m_library.connected ? "Local music folder"
                             : !m_library.error.empty()                       ? m_library.error
                             : !m_playback.error.empty()                      ? m_playback.error
                                                                              : "Loading local library…");
      } else if (m_browseKind == BackendKind::Mock) {
        m_statusLabel->setText("Demo library");
      } else if (m_library.connected) {
        m_statusLabel->setText("Connected to MPD");
      } else if (m_library.mock || m_playback.mock) {
        m_statusLabel->setText("Disconnected — mock library");
      } else if (!m_library.albums.empty()) {
        m_statusLabel->setText("Disconnected");
      } else {
        m_statusLabel->setText("Connecting to MPD…");
      }
    }
    if (m_errorLabel != nullptr) {
      const std::string& error = !m_library.error.empty() ? m_library.error : m_playback.error;
      const bool showPlaylistError =
          !m_playlistError.empty() && std::chrono::steady_clock::now() < m_playlistErrorDeadline;
      const bool show = !error.empty() || showPlaylistError;
      m_errorLabel->setVisible(show);
      if (!error.empty()) {
        if (m_browseKind == BackendKind::Mpd) {
          const std::string& host = !m_playback.serverHost.empty() ? m_playback.serverHost : m_mpdEndpoint.endpoint.host;
          const unsigned port = !m_playback.serverHost.empty() ? m_playback.serverPort : m_mpdEndpoint.endpoint.port;
          m_errorLabel->setText(std::format("{} — {}", displayMpdEndpoint(host, port), error));
        } else {
          m_errorLabel->setText(error);
        }
      } else if (showPlaylistError) {
        m_errorLabel->setText(m_playlistError);
      }
    }
    if (m_statsLabel != nullptr) {
      if (m_library.albums.empty()) {
        m_statsLabel->setText("Loading library…");
      } else {
        m_statsLabel->setText(std::format("{} albums · {} tracks", m_library.albums.size(), m_library.allTracks.size()));
      }
    }
  }

  bool headerDragContains(float x, float y) { return y < 56.0F && x >= 0.0F; }

  void Application::onPointerEvent(const PointerEvent& event) {
    if (m_surface == nullptr || m_sceneRoot == nullptr) {
      return;
    }
    if (m_selectDropdown.isSelectDropdownOpen()) {
      if (event.surface == m_selectDropdown.wlSurface()) {
        m_selectDropdown.onPointerEvent(event);
        return;
      }
      if (event.type == PointerEvent::Type::Button && event.pressed) {
        // Native-select semantics: a press outside only closes.
        m_selectDropdown.closeSelectDropdown();
        return;
      }
    }
    const bool onThis = event.surface != nullptr && event.surface == m_surface->wlSurface();
    switch (event.type) {
    case PointerEvent::Type::Enter:
      if (onThis) {
        m_pointerInside = true;
        m_inputDispatcher.pointerEnter(static_cast<float>(event.sx), static_cast<float>(event.sy), event.serial);
      }
      break;
    case PointerEvent::Type::Leave:
      if (onThis) {
        m_pointerInside = false;
        m_inputDispatcher.pointerLeave();
      }
      break;
    case PointerEvent::Type::Motion:
      if (onThis || m_pointerInside) {
        if (onThis) {
          m_pointerInside = true;
        }
        m_inputDispatcher.pointerMotion(
            static_cast<float>(event.sx), static_cast<float>(event.sy), m_wayland.lastInputSerial());
      }
      break;
    case PointerEvent::Type::Button:
      if (event.pressed) {
        setKeyboardModality(false);
      }
      if (onThis || m_pointerInside) {
        if (onThis) {
          m_pointerInside = true;
        }
        const float x = static_cast<float>(event.sx);
        const float y = static_cast<float>(event.sy);
        m_inputDispatcher.pointerMotion(x, y, event.serial);
        if (event.pressed && event.button == BTN_LEFT && m_inputDispatcher.hoveredArea() == nullptr &&
            headerDragContains(x, y)) {
          m_surface->beginMove(event.serial);
          break;
        }
        if (event.pressed) {
          dismissTooltipPopup();
        }
        m_inputDispatcher.pointerButton(x, y, event.button, event.pressed, event.serial, event.time, event.touch);
      }
      break;
    case PointerEvent::Type::Axis:
      if (m_pointerInside) {
        const bool ctrlOnly = (m_keyboardModifiers & KeyMod::Ctrl) != 0 &&
                              (m_keyboardModifiers & (KeyMod::Alt | KeyMod::Super | KeyMod::Shift)) == 0;
        if (ctrlOnly && showingGrid() && event.axis == 0) {
          float steps = 0.0F;
          if (event.axisDiscrete != 0) {
            steps = static_cast<float>(event.axisDiscrete);
          } else if (event.axisValue120 != 0) {
            steps = static_cast<float>(event.axisValue120) / 120.0F;
          } else {
            steps = static_cast<float>(event.axisValue) / 15.0F;
          }
          m_zoomScrollAccum -= steps;
          int step = m_gridZoomStep;
          while (m_zoomScrollAccum >= 1.0F) {
            ++step;
            m_zoomScrollAccum -= 1.0F;
          }
          while (m_zoomScrollAccum <= -1.0F) {
            --step;
            m_zoomScrollAccum += 1.0F;
          }
          if (step != m_gridZoomStep) {
            setGridZoomStep(step);
          }
          break;
        }
        m_inputDispatcher.pointerAxis(static_cast<float>(event.sx), static_cast<float>(event.sy), event.axis,
                                      event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120,
                                      event.axisLines);
      }
      break;
    }
    if (m_sceneRoot->layoutDirty()) {
      m_surface->requestLayout();
    } else if (m_sceneRoot->paintDirty()) {
      m_surface->requestRedraw();
    }
  }

  void Application::queueSearchApply() {
    m_searchPending = true;
    m_searchDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
  }

  void Application::queueGlobalSearchApply() {
    m_globalSearchPending = true;
    m_globalSearchDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
  }

  void Application::rebuildVisiblePlaylistTracks() {
    // Filtered copy for the playlist-detail find: entries keep their
    // real playlist index in Track::pos (listplaylistinfo songs carry
    // no Pos), so remove/move act on the right entry while filtered.
    m_visiblePlaylistTracks.clear();
    m_visiblePlaylistTracks.reserve(m_playlistTracks.size());
    for (std::size_t i = 0; i < m_playlistTracks.size(); ++i) {
      const Track& track = m_playlistTracks[i];
      if (trackMatchesQuery(track, m_playlistQuery) || containsSearchText(track.uri, m_playlistQuery)) {
        Track copy = track;
        copy.pos = static_cast<int>(i);
        m_visiblePlaylistTracks.push_back(copy);
      }
    }
  }

  void Application::rebuildVisibleQueue() {
    m_visibleQueue.clear();
    m_visibleQueue.reserve(m_playback.queue.size());
    for (const auto& track : m_playback.queue) {
      if (trackMatchesQuery(track, m_queueQuery) || containsSearchText(track.uri, m_queueQuery)) {
        m_visibleQueue.push_back(track);
      }
    }
  }

  void Application::applySearchFilters() {
    const auto matches = [](std::string_view text, const std::string& query) {
      return query.empty() || containsSearchText(text, query);
    };
    m_visibleTracks.clear();
    for (const auto& track : m_library.allTracks) {
      if (trackMatchesQuery(track, m_tracksQuery) || matches(track.uri, m_tracksQuery)) {
        m_visibleTracks.push_back(track);
      }
    }
    sortTrackList(m_visibleTracks, m_tracksSort);
    m_visibleArtists.clear();
    for (const auto& artist : m_artists) {
      if (matches(artist.name, m_artistsQuery)) {
        m_visibleArtists.push_back(artist);
      }
    }
    sortArtistList(m_visibleArtists, m_artistsSort);
    m_visiblePlaylists.clear();
    for (const auto& playlist : m_library.playlists) {
      if (matches(playlist.name, m_playlistsQuery)) {
        m_visiblePlaylists.push_back(playlist);
      }
    }
    sortPlaylistList(m_visiblePlaylists, m_playlistsSort);
    rebuildVisibleQueue();
    rebuildVisiblePlaylistTracks();
    filterFolderListingInto(m_folderListing, m_folderTrackCounts, m_foldersQuery, m_foldersSort,
                            m_filteredFolderListing, m_filteredFolderCounts);
    if (m_foldersViewMode == 2) {
      refreshMillerLevels();
    }

    if (m_searchCountLabel != nullptr) {
      switch (m_page) {
      case Page::Albums:
        m_searchCountLabel->setText(std::format("{} albums", m_visibleAlbums.size()));
        break;
      case Page::Artists:
        m_searchCountLabel->setText(std::format("{} artists", m_visibleArtists.size()));
        break;
      case Page::Tracks:
        m_searchCountLabel->setText(std::format("{} tracks", m_visibleTracks.size()));
        break;
      case Page::Playlists:
        m_searchCountLabel->setText(std::format("{} playlists", m_visiblePlaylists.size()));
        break;
      case Page::Folders:
        m_searchCountLabel->setText(std::format("{} folders · {} tracks", m_filteredFolderListing.subfolders.size(),
                                                m_filteredFolderListing.tracks.size()));
        break;
      case Page::Queue:
        m_searchCountLabel->setText(std::format("{} of {} tracks", m_visibleQueue.size(), m_playback.queue.size()));
        break;
      case Page::PlaylistDetail:
        m_searchCountLabel->setText(
            std::format("{} of {} tracks", m_visiblePlaylistTracks.size(), m_playlistTracks.size()));
        break;
      default:
        break;
      }
    }
    switch (m_page) {
    case Page::Albums:
      if (m_albumGrid != nullptr) {
        m_albumGrid->notifyDataChanged();
      }
      break;
    case Page::Queue:
    case Page::PlaylistDetail:
      if (m_listView != nullptr) {
        m_listView->notifyDataChanged();
      }
      break;
    case Page::Artists:
    case Page::Tracks:
    case Page::Playlists:
    case Page::Folders:
      if (m_foldersViewMode == 2) {
        for (VirtualListView* view : m_millerListViews) {
          if (view != nullptr) {
            view->notifyDataChanged();
          }
        }
      } else if (m_listView != nullptr) {
        m_listView->notifyDataChanged();
      }
      break;
    default:
      break;
    }
  }

  void Application::applyGlobalSearch() {
    m_globalResults = {};
    m_globalFlat.clear();
    const std::string& query = m_globalQuery;
    if (!query.empty()) {
      for (const auto& artist : m_artists) {
        if (m_globalResults.artists.size() >= 6) {
          break;
        }
        if (containsSearchText(artist.name, query)) {
          m_globalFlat.emplace_back(GlobalSearchKind::Artist, m_globalResults.artists.size());
          m_globalResults.artists.push_back(&artist);
        }
      }
      for (const auto& album : m_library.albums) {
        if (m_globalResults.albums.size() >= 6) {
          break;
        }
        if (containsSearchText(album.title, query) || containsSearchText(album.artist, query)) {
          m_globalFlat.emplace_back(GlobalSearchKind::Album, m_globalResults.albums.size());
          m_globalResults.albums.push_back(&album);
        }
      }
      for (const auto& track : m_library.allTracks) {
        if (m_globalResults.tracks.size() >= 10) {
          break;
        }
        if (trackMatchesQuery(track, query)) {
          m_globalFlat.emplace_back(GlobalSearchKind::Track, m_globalResults.tracks.size());
          m_globalResults.tracks.push_back(&track);
        }
      }
      for (const auto& playlist : m_library.playlists) {
        if (m_globalResults.playlists.size() >= 6) {
          break;
        }
        if (containsSearchText(playlist.name, query)) {
          m_globalFlat.emplace_back(GlobalSearchKind::Playlist, m_globalResults.playlists.size());
          m_globalResults.playlists.push_back(&playlist);
        }
      }
    }
    if (m_globalResults.total() == 0) {
      m_searchSelection = 0;
    } else {
      m_searchSelection = std::clamp(m_searchSelection, 0, static_cast<int>(m_globalResults.total()) - 1);
    }
  }

  void Application::recordSearchHistory(const std::string& query) {
    bool blank = true;
    for (const unsigned char c : query) {
      if (std::isspace(c) == 0) {
        blank = false;
        break;
      }
    }
    if (blank) {
      return;
    }
    std::erase(m_searchHistory, query);
    m_searchHistory.insert(m_searchHistory.begin(), query);
    if (m_searchHistory.size() > 8) {
      m_searchHistory.resize(8);
    }
    saveSearchHistoryFile(m_searchHistory);
  }

  void Application::initMpris() {
    m_mpris = std::make_unique<MprisServer>();
    MprisActions actions;
    // All actions run on the bus thread; marshal to the UI thread so
    // worker calls happen exactly like button clicks do.
    const auto toggle = [this] {
      DeferredCall::callLater([this] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->togglePause();
        }
      });
    };
    actions.play = toggle;
    actions.pause = toggle;
    actions.playPause = toggle;
    actions.stop = [this] {
      DeferredCall::callLater([this] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->stopPlayback();
        }
      });
    };
    actions.next = [this] {
      DeferredCall::callLater([this] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->playNext();
        }
      });
    };
    actions.previous = [this] {
      DeferredCall::callLater([this] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->playPrevious();
        }
      });
    };
    actions.seekTo = [this](double seconds) {
      DeferredCall::callLater([this, seconds] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->seekCurrent(seconds);
        }
      });
    };
    actions.setVolume = [this](double volume) {
      const int level = static_cast<int>(std::round(std::clamp(volume, 0.0, 1.0) * 100.0));
      DeferredCall::callLater([this, level] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->setVolume(level);
        }
        if (m_streamPlayer != nullptr) {
          m_streamPlayer->setVolume(level);
        }
      });
    };
    actions.setShuffle = [this](bool shuffle) {
      DeferredCall::callLater([this, shuffle] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->setShuffle(shuffle);
        }
      });
    };
    actions.setLoopStatus = [this](const std::string& status) {
      const int mode = status == "Playlist" ? 1 : status == "Track" ? 2 : 0;
      DeferredCall::callLater([this, mode] {
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->setRepeatMode(mode);
        }
      });
    };
    actions.openUri = [this](const std::string& uri) {
      std::string path = uri;
      if (path.starts_with("file://")) {
        path = path.substr(7);
      }
      DeferredCall::callLater([this, path] {
        if (!path.empty()) {
          clearQueueUndo();
          playBrowseContext({path}, 0);
        }
      });
    };
    actions.quit = [this] { DeferredCall::callLater([this] { m_shutdown = true; }); };
    // actions.raise intentionally unset: CanRaise is false.
    m_mpris->setActions(std::move(actions));
    if (!m_mpris->start()) {
      kLog.warn("MPRIS unavailable (no session bus?); continuing without it");
      m_mpris.reset();
    }
  }

  void Application::openSettingsDialog() {
    if (m_settingsDialogOpen) {
      return;
    }
    hideOutputsPopup();
    if (m_globalSearchOpen) {
      closeGlobalSearch();
    }
    m_settingsDialogOpen = true;
    m_settingsDialogJustOpened = true;
    syncConnectionFields(m_mpdEndpoint.endpoint);
    m_settingsScrollState = ScrollViewState{};
    if (m_playbackWorker != nullptr && m_playbackCapabilities.outputs) {
      m_playbackWorker->loadOutputs();
    }
    requestRebuild();
  }

  void Application::closeSettingsDialog() {
    if (!m_settingsDialogOpen) {
      return;
    }
    m_settingsDialogOpen = false;
    m_selectDropdown.closeSelectDropdown();
    m_settingsResetArmed = false;
    m_settingsTitle = nullptr;
    m_settingsResetButton = nullptr;
    requestRebuild();
  }

  ResolvedMpdEndpoint Application::resolveEffectiveMpdEndpoint() const {
    return resolveMpdEndpointFromSettings();
  }

  void Application::openSetupDialog(bool firstRun) {
    if (m_setupDialogOpen) {
      return;
    }
    m_setupFirstRun = firstRun;
    // Re-probe so the detection rows reflect the machine right now
    // (mpd installed? answering on 6600? local socket present?).
    m_setupProbe = probeLocalMpd(envOrEmpty("PATH"), envOrEmpty("XDG_RUNTIME_DIR"), envOrEmpty("HOME"));
    const MpdEndpoint& current = m_mpdEndpoint.endpoint;
    m_setupHost = current.host;
    m_setupPortText = isMpdSocketHost(current.host) ? "" : std::to_string(current.port == 0 ? 6600 : current.port);
    m_setupPassword = current.password;
    m_setupError.clear();
    m_setupAwaitingConnection = false;
    m_setupDialogOpen = true;
    m_setupDialogJustOpened = true;
    if (m_globalSearchOpen) {
      closeGlobalSearch();
    }
    requestRebuild();
  }

  void Application::dismissSetupDialog() {
    if (!m_setupDialogOpen) {
      return;
    }
    m_setupDialogOpen = false;
    m_setupAwaitingConnection = false;
    m_setupError.clear();
    if (m_setupFirstRun) {
      // Any dismissal (Esc, outside click, "continue without MPD")
      // completes first-run setup so the dialog does not nag on every
      // launch; the endpoint can be changed later in Settings → MPD.
      setSetting("mpd.setupDone", "1");
    }
    requestRebuild();
  }

  void Application::submitSetupDialog() {
    if (m_setupAwaitingConnection) {
      return;
    }
    const std::string host = trimField(m_setupHostInput != nullptr ? m_setupHostInput->value() : m_setupHost);
    const std::string portText = trimField(m_setupPortInput != nullptr ? m_setupPortInput->value() : m_setupPortText);
    const std::string password = m_setupPasswordInput != nullptr ? m_setupPasswordInput->value() : m_setupPassword;
    MpdEndpoint endpoint;
    endpoint.host = host;
    endpoint.password = password;
    if (host.empty()) {
      m_setupError = "Enter a host name (e.g. localhost) or a Unix socket path.";
      requestRebuild();
      return;
    }
    if (isMpdSocketHost(host)) {
      endpoint.port = 0;
    } else if (const auto port = parseMpdPort(portText)) {
      endpoint.port = *port;
    } else {
      m_setupError = "Port must be a number between 1 and 65535.";
      requestRebuild();
      return;
    }
    saveMpdEndpointSettings(endpoint);
    setSetting("sources.mpd", "1");
    m_mpdEndpoint = ResolvedMpdEndpoint{endpoint, MpdEndpointSource::Gui};
    m_setupError.clear();
    IMusicBackend* target = m_browseKind == BackendKind::Mpd
        ? m_worker
        : (m_playbackKind == BackendKind::Mpd ? m_playbackWorker : nullptr);
    if (target != nullptr) {
      m_setupAwaitingConnection = true;
      kLog.info("connecting to MPD at {} (saved from setup dialog)", displayMpdEndpoint(endpoint));
      target->requestReconnect(backendConfigFor(endpoint));
    } else {
      m_setupDialogOpen = false;
    }
    requestRebuild();
  }

  void Application::toggleGlobalSearch() {
    if (!m_backendCapabilities.search) {
      return;
    }
    if (m_settingsDialogOpen) {
      closeSettingsDialog();
    }
    if (m_globalSearchOpen) {
      closeGlobalSearch();
      return;
    }
    m_globalSearchOpen = true;
    m_searchSelection = 0;
    applyGlobalSearch();
    m_rebuildRequested = true;
    requestLayout();
  }

  void Application::closeGlobalSearch() {
    if (!m_globalSearchOpen) {
      return;
    }
    m_globalSearchOpen = false;
    m_rebuildRequested = true;
    requestLayout();
  }

  void Application::moveSearchSelection(int delta) {
    if (m_globalResults.total() == 0) {
      return;
    }
    m_searchSelection =
        std::clamp(m_searchSelection + delta, 0, static_cast<int>(m_globalResults.total()) - 1);
    rebuildSearchResultsPanel();
  }

  void Application::activateSearchSelection() {
    if (m_searchSelection < 0 || static_cast<std::size_t>(m_searchSelection) >= m_globalFlat.size()) {
      return;
    }
    const auto [kind, index] = m_globalFlat[static_cast<std::size_t>(m_searchSelection)];
    activateSearchResult(kind, index);
  }

  void Application::activateSearchResult(GlobalSearchKind kind, std::size_t index) {
    recordSearchHistory(m_globalQuery);
    m_globalSearchOpen = false;
    switch (kind) {
    case GlobalSearchKind::Artist:
      openArtist(m_globalResults.artists[index]->name);
      break;
    case GlobalSearchKind::Album: {
      m_selectedAlbumKey = m_globalResults.albums[index]->key;
      m_albumOpenedFromArtist = false;
      m_albumDetailScrollState = ScrollViewState{};
      m_page = Page::AlbumDetail;
      m_rebuildRequested = true;
      requestLayout();
      break;
    }
    case GlobalSearchKind::Track:
      playLibraryTrack(*m_globalResults.tracks[index]);
      m_rebuildRequested = true;
      requestLayout();
      break;
    case GlobalSearchKind::Playlist:
      openPlaylist(m_globalResults.playlists[index]->name);
      break;
    }
  }

  void Application::setSearchExpanded(bool expanded) {
    // Guard against re-entry: collapsing calls setFocus(nullptr), which
    // synchronously fires onFocusLoss on the still-focused area, whose
    // handler tries to collapse again — without this the nesting never
    // unwinds (the dispatcher's focus pointer updates only afterwards).
    if (!expanded && !m_searchExpanded) {
      return;
    }
    m_searchExpanded = expanded;
    if (m_searchSpacer != nullptr) {
      m_searchSpacer->setVisible(!expanded);
    }
    if (m_searchIconButton != nullptr) {
      m_searchIconButton->setVisible(!expanded);
    }
    if (m_searchInput != nullptr) {
      m_searchInput->setVisible(expanded);
    }
    if (m_searchCountLabel != nullptr) {
      m_searchCountLabel->setVisible(expanded);
    }
    if (expanded) {
      if (m_searchInput != nullptr) {
        m_inputDispatcher.setFocus(m_searchInput->inputArea());
        m_searchFieldFocused = true;
      }
    } else {
      m_inputDispatcher.setFocus(nullptr);
      m_searchFieldFocused = false;
    }
    requestLayout();
  }

  void Application::clearActiveSearch() {
    std::string* query = nullptr;
    switch (m_page) {
    case Page::Albums: query = &m_albumsQuery; break;
    case Page::Artists: query = &m_artistsQuery; break;
    case Page::Tracks: query = &m_tracksQuery; break;
    case Page::Folders: query = &m_foldersQuery; break;
    case Page::Playlists: query = &m_playlistsQuery; break;
    case Page::Queue: query = &m_queueQuery; break;
    default: return;
    }
    if (query->empty()) {
      return;
    }
    query->clear();
    if (m_searchInput != nullptr) {
      m_searchInput->setValue("");
    }
    queueSearchApply();
  }

  KeyBinding& Application::bindingRef(KeyAction action) {
    switch (action) {
    case KeyAction::TogglePause: return m_bindTogglePause;
    case KeyAction::Next: return m_bindNext;
    case KeyAction::Previous: return m_bindPrevious;
    case KeyAction::GlobalSearch: return m_bindGlobalSearch;
    case KeyAction::Back: return m_bindBack;
    case KeyAction::Undo: return m_bindUndo;
    case KeyAction::Redo: return m_bindRedo;
    }
    return m_bindTogglePause;
  }

  KeyBinding Application::bindingFor(KeyAction action) const {
    switch (action) {
    case KeyAction::TogglePause: return m_bindTogglePause;
    case KeyAction::Next: return m_bindNext;
    case KeyAction::Previous: return m_bindPrevious;
    case KeyAction::GlobalSearch: return m_bindGlobalSearch;
    case KeyAction::Back: return m_bindBack;
    case KeyAction::Undo: return m_bindUndo;
    case KeyAction::Redo: return m_bindRedo;
    }
    return m_bindTogglePause;
  }

  KeyBinding Application::defaultBindingFor(KeyAction action) {
    switch (action) {
    case KeyAction::TogglePause: return {XKB_KEY_space, 0};
    case KeyAction::Next: return {XKB_KEY_n, KeyMod::Ctrl};
    case KeyAction::Previous: return {XKB_KEY_p, KeyMod::Ctrl};
    case KeyAction::GlobalSearch: return {XKB_KEY_k, KeyMod::Ctrl};
    case KeyAction::Back: return {XKB_KEY_Escape, 0};
    case KeyAction::Undo: return {XKB_KEY_z, KeyMod::Ctrl};
    case KeyAction::Redo: return {XKB_KEY_y, KeyMod::Ctrl};
    }
    return {XKB_KEY_space, 0};
  }

  std::string Application::describeBinding(const KeyBinding& binding) {
    std::string out;
    const auto add = [&out](const std::string& part) {
      if (!out.empty()) {
        out += " + ";
      }
      out += part;
    };
    if ((binding.mods & KeyMod::Ctrl) != 0) {
      add("Ctrl");
    }
    if ((binding.mods & KeyMod::Alt) != 0) {
      add("Alt");
    }
    if ((binding.mods & KeyMod::Super) != 0) {
      add("Super");
    }
    if ((binding.mods & KeyMod::Shift) != 0) {
      add("Shift");
    }
    std::string name = keysymName(binding.sym);
    if (name == "space") {
      name = "Space";
    } else if (name.size() == 1) {
      name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
    } else if (name.empty()) {
      name = std::format("0x{:x}", binding.sym);
    }
    add(name);
    return out;
  }

  void Application::setBinding(KeyAction action, const KeyBinding& binding) {
    bindingRef(action) = binding;
    setSetting(settingKeyFor(action), formatBinding(binding));
  }

  void Application::resetBinding(KeyAction action) {
    setBinding(action, defaultBindingFor(action));
    requestRebuild();
  }

  void Application::resetAllBindings() {
    for (const KeyAction action : {KeyAction::TogglePause, KeyAction::Next, KeyAction::Previous,
                                   KeyAction::GlobalSearch, KeyAction::Back, KeyAction::Undo, KeyAction::Redo}) {
      resetBinding(action);
    }
    m_captureAction.reset();
    requestRebuild();
  }

  void Application::beginCapture(KeyAction action) {
    if (m_captureAction.has_value() && *m_captureAction == action) {
      m_captureAction.reset();
    } else {
      m_captureAction = action;
    }
    requestRebuild();
  }

  bool Application::matchesBinding(const KeyBinding& binding, const KeyboardEvent& event) const {
    if (event.sym != binding.sym) {
      return false;
    }
    if ((event.modifiers & kStrictBindingMods) != (binding.mods & kStrictBindingMods)) {
      return false;
    }
    if ((binding.mods & KeyMod::Shift) != 0 && (event.modifiers & KeyMod::Shift) == 0) {
      return false;
    }
    return true;
  }

  float Application::gridCellWidth() const { return gridCellWidthForStep(m_gridZoomStep); }

  bool Application::showingGrid() const {
    switch (m_page) {
    case Page::Albums:
      return !m_albumsListView;
    case Page::Artists:
      return m_artistsGridView;
    case Page::Playlists:
      return m_playlistsGridView;
    case Page::Folders:
      return m_foldersViewMode == 0;
    default:
      return false;
    }
  }

  void Application::setGridZoomStep(int step) {
    const int clamped = std::clamp(step, 0, 6);
    if (clamped == m_gridZoomStep) {
      return;
    }
    m_gridZoomStep = clamped;
    setSetting("view.gridZoom", std::to_string(clamped));
    requestRebuild();
  }

  void Application::setKeyboardModality(bool on) {
    if (m_keyboardModality == on) {
      return;
    }
    m_keyboardModality = on;
    if (m_albumAdapter != nullptr) {
      m_albumAdapter->focusRingVisible = on;
    }
    if (m_entityGridAdapter != nullptr) {
      m_entityGridAdapter->focusRingVisible = on;
    }
    if (m_listAdapter != nullptr) {
      m_listAdapter->focusRingVisible = on;
    }
    if (m_albumGrid != nullptr) {
      m_albumGrid->notifyDataChanged();
    }
    if (m_entityGrid != nullptr) {
      m_entityGrid->notifyDataChanged();
    }
    if (m_listView != nullptr) {
      m_listView->notifyDataChanged();
    }
  }

  bool Application::handleQueueKeyboard(const KeyboardEvent& event) {
    // Playlist detail: Delete removes the focused track from the
    // stored playlist, Alt+Up/Down reorders it there. Positions are
    // indexes within the playlist (listplaylistinfo has no Pos).
    if (m_page == Page::PlaylistDetail && event.pressed && !event.preedit && m_listAdapter != nullptr &&
        m_listAdapter->mode == TrackListMode::PlaylistTracks && !m_selectedPlaylist.empty()) {
      auto& adapter = *m_listAdapter;
      // The adapter always indexes m_visiblePlaylistTracks (a full
      // copy with real indexes in Track::pos when unfiltered).
      const std::vector<Track>& visible = m_visiblePlaylistTracks;
      const std::size_t count = visible.size();
      if (count == 0) {
        return false;
      }
      const auto focusedIndex = [&adapter, count]() -> std::optional<std::size_t> {
        if (adapter.focusIndex && *adapter.focusIndex < count) {
          return *adapter.focusIndex;
        }
        if (!adapter.selectedKey.empty()) {
          for (std::size_t i = 0; i < count; ++i) {
            if (adapter.keyForIndex(i) == adapter.selectedKey) {
              return i;
            }
          }
        }
        return std::nullopt;
      };
      if ((event.sym == XKB_KEY_Delete || event.sym == XKB_KEY_KP_Delete) &&
          (event.modifiers & kStrictBindingMods) == 0) {
        const auto index = focusedIndex();
        if (!index) {
          return false;
        }
        const Track& focused = visible[*index];
        removeFromPlaylist(m_selectedPlaylist, focused.pos >= 0 ? focused.pos : static_cast<int>(*index));
        adapter.focusIndex = *index;
        setKeyboardModality(true);
        requestLayout();
        return true;
      }
      const bool altOnly =
          (event.modifiers & KeyMod::Alt) != 0 && (event.modifiers & (KeyMod::Ctrl | KeyMod::Super)) == 0;
      if (altOnly && (event.sym == XKB_KEY_Up || event.sym == XKB_KEY_Down)) {
        if (!m_playlistQuery.empty()) {
          return false; // filtered indexes are not playlist positions
        }
        const auto index = focusedIndex();
        if (!index) {
          return false;
        }
        const int from = static_cast<int>(*index);
        const int to = event.sym == XKB_KEY_Down ? from + 1 : from - 1;
        if (to < 0 || to >= static_cast<int>(count)) {
          return true;
        }
        moveInPlaylist(m_selectedPlaylist, from, to);
        adapter.focusIndex = static_cast<std::size_t>(to);
        setKeyboardModality(true);
        requestLayout();
        return true;
      }
      return false;
    }
    if (m_page != Page::Queue || !event.pressed || event.preedit || m_listAdapter == nullptr ||
        m_listAdapter->mode != TrackListMode::Queue || m_listAdapter->tracks == nullptr) {
      return false;
    }
    auto& adapter = *m_listAdapter;
    const std::size_t count = adapter.itemCount();
    if (count == 0) {
      return false;
    }
    const auto focusedIndex = [&adapter, count]() -> std::optional<std::size_t> {
      if (adapter.focusIndex && *adapter.focusIndex < count) {
        return *adapter.focusIndex;
      }
      if (!adapter.selectedKey.empty()) {
        for (std::size_t i = 0; i < count; ++i) {
          if (adapter.keyForIndex(i) == adapter.selectedKey) {
            return i;
          }
        }
      }
      return std::nullopt;
    };
    const auto realPos = [&adapter](std::size_t index) {
      const Track& track = (*adapter.tracks)[index];
      return track.pos >= 0 ? track.pos : static_cast<int>(index);
    };
    if (event.sym == XKB_KEY_Delete || event.sym == XKB_KEY_KP_Delete) {
      if ((event.modifiers & kStrictBindingMods) != 0) {
        return false;
      }
      const auto index = focusedIndex();
      if (!index) {
        return false;
      }
      const int pos = realPos(*index);
      deleteQueuePosition(pos);
      // Focus stays at this index: the next track slides into it.
      adapter.focusIndex = *index;
      adapter.selectedKey = "queuepos:" + std::to_string(pos);
      setKeyboardModality(true);
      // No notifyDataChanged: it would rebind slots from the stale
      // pre-move snapshot (and cancel pressed slots); the worker's
      // playback update rebuilds the queue right after the job.
      requestLayout();
      return true;
    }
    const bool altOnly =
        (event.modifiers & KeyMod::Alt) != 0 && (event.modifiers & (KeyMod::Ctrl | KeyMod::Super)) == 0;
    if (altOnly && (event.sym == XKB_KEY_Up || event.sym == XKB_KEY_Down)) {
      if (!m_queueQuery.empty()) {
        return false; // filtered indices are not queue positions
      }
      const auto index = focusedIndex();
      if (!index) {
        return false;
      }
      const int from = static_cast<int>(*index);
      const int to = event.sym == XKB_KEY_Down ? from + 1 : from - 1;
      if (to < 0 || to >= static_cast<int>(count)) {
        return true; // at the edge: consume, no movement
      }
      moveQueuePosition(from, to);
      adapter.focusIndex = static_cast<std::size_t>(to);
      adapter.selectedKey = "queuepos:" + std::to_string(to);
      setKeyboardModality(true);
      // No notifyDataChanged: it would rebind slots from the stale
      // pre-move snapshot (and cancel pressed slots); the worker's
      // playback update rebuilds the queue right after the job.
      requestLayout();
      return true;
    }
    return false;
  }

  void Application::jumpToCurrentQueueTrack() {
    if (m_page != Page::Queue || m_listView == nullptr || m_listAdapter == nullptr ||
        m_listAdapter->tracks == nullptr || m_playback.songPos < 0) {
      return;
    }
    const auto& tracks = *m_listAdapter->tracks;
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      if (tracks[i].pos == m_playback.songPos) {
        found = i;
        break;
      }
    }
    if (!found && m_playback.current.has_value()) {
      for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (tracks[i].uri == m_playback.current->uri) {
          found = i;
          break;
        }
      }
    }
    if (!found) {
      return; // filtered out by the find query, or stale snapshot
    }
    m_listAdapter->focusIndex = *found;
    m_listAdapter->selectedKey = m_listAdapter->keyForIndex(*found);
    setKeyboardModality(true);
    m_listView->scrollToIndex(*found);
    m_listView->notifyDataChanged();
    requestLayout();
  }

  bool Application::handleListNavigation(const KeyboardEvent& event) {
    auto& adapter = *m_listAdapter;
    const std::size_t count = adapter.itemCount();
    if (count == 0) {
      return false;
    }
    enum class Nav { None, Enter, Down, Up, PageDown, PageUp, Home, End };
    Nav nav = Nav::None;
    if (event.sym == XKB_KEY_Return || event.sym == XKB_KEY_KP_Enter) {
      nav = Nav::Enter;
    } else if (event.sym == XKB_KEY_Down) {
      nav = Nav::Down;
    } else if (event.sym == XKB_KEY_Up) {
      nav = Nav::Up;
    } else if (event.sym == XKB_KEY_Page_Down) {
      nav = Nav::PageDown;
    } else if (event.sym == XKB_KEY_Page_Up) {
      nav = Nav::PageUp;
    } else if (event.sym == XKB_KEY_Home) {
      nav = Nav::Home;
    } else if (event.sym == XKB_KEY_End) {
      nav = Nav::End;
    }
    if (nav == Nav::None) {
      return false;
    }
    setKeyboardModality(true);
    const bool has = adapter.focusIndex && *adapter.focusIndex < count;
    if (nav == Nav::Enter) {
      const std::size_t index = has ? *adapter.focusIndex : 0;
      adapter.focusIndex = index;
      adapter.activateIndex(index, false);
      if (m_listView != nullptr) {
        m_listView->notifyDataChanged();
      }
      if (m_surface != nullptr) {
        m_surface->requestLayout();
      }
      return true;
    }
    const int stride = m_lastHeight > 0 ? std::max(1, static_cast<int>(m_lastHeight) / 54 - 1) : 10;
    std::size_t next = 0;
    if (nav == Nav::Home) {
      next = 0;
    } else if (nav == Nav::End) {
      next = count - 1;
    } else if (!has) {
      next = 0;
    } else if (nav == Nav::Down) {
      next = std::min(count - 1, *adapter.focusIndex + 1);
    } else if (nav == Nav::Up) {
      next = *adapter.focusIndex > 0 ? *adapter.focusIndex - 1 : 0;
    } else if (nav == Nav::PageDown) {
      next = std::min(count - 1, *adapter.focusIndex + static_cast<std::size_t>(stride));
    } else {
      next = *adapter.focusIndex > static_cast<std::size_t>(stride)
                 ? *adapter.focusIndex - static_cast<std::size_t>(stride)
                 : 0;
    }
    adapter.focusIndex = next;
    adapter.selectedKey = adapter.keyForIndex(next);
    if (m_listView != nullptr) {
      m_listView->scrollToIndex(next);
      m_listView->notifyDataChanged();
    }
    if (m_surface != nullptr) {
      m_surface->requestLayout();
    }
    return true;
  }

  bool Application::handleGridNavigation(const KeyboardEvent& event, VirtualGridAdapter* adapter, VirtualGridView* view,
                                         const std::function<std::optional<std::size_t>()>& getFocus,
                                         const std::function<void(std::optional<std::size_t>)>& setFocus,
                                         const std::function<void(std::size_t)>& activateForced) {
    if (adapter == nullptr) {
      return false;
    }
    const std::size_t count = adapter->itemCount();
    if (count == 0) {
      return false;
    }
    const bool isEnter = event.sym == XKB_KEY_Return || event.sym == XKB_KEY_KP_Enter;
    const bool isNav = event.sym == XKB_KEY_Up || event.sym == XKB_KEY_Down || event.sym == XKB_KEY_Left ||
                       event.sym == XKB_KEY_Right || event.sym == XKB_KEY_Page_Up || event.sym == XKB_KEY_Page_Down ||
                       event.sym == XKB_KEY_Home || event.sym == XKB_KEY_End;
    if (!isEnter && !isNav) {
      return false;
    }
    setKeyboardModality(true);
    const auto cur = getFocus();
    const bool has = cur && *cur < count;
    if (isEnter) {
      const std::size_t index = has ? *cur : 0;
      setFocus(index);
      if (view != nullptr) {
        view->setSelectedIndex(index, false);
        view->notifyDataChanged();
      }
      activateForced(index);
      return true;
    }
    std::size_t next = 0;
    if (event.sym == XKB_KEY_Home) {
      next = 0;
    } else if (event.sym == XKB_KEY_End) {
      next = count - 1;
    } else if (!has) {
      next = 0;
    } else if (event.sym == XKB_KEY_Left) {
      next = *cur > 0 ? *cur - 1 : 0;
    } else if (event.sym == XKB_KEY_Right) {
      next = std::min(count - 1, *cur + 1);
    } else if (view != nullptr) {
      const int dir = (event.sym == XKB_KEY_Down || event.sym == XKB_KEY_Page_Down) ? 1 : -1;
      const bool page = event.sym == XKB_KEY_Page_Down || event.sym == XKB_KEY_Page_Up;
      next = view->verticalIndex(*cur, dir, page);
    } else if (event.sym == XKB_KEY_Down) {
      next = std::min(count - 1, *cur + 1);
    } else {
      next = *cur > 0 ? *cur - 1 : 0;
    }
    next = std::min(next, count - 1);
    setFocus(next);
    if (view != nullptr) {
      view->setSelectedIndex(next, true);
      view->notifyDataChanged();
    }
    if (m_surface != nullptr) {
      m_surface->requestLayout();
    }
    return true;
  }

  bool Application::handleViewKeyboard(const KeyboardEvent& event) {
    if (!event.pressed || event.preedit) {
      return false;
    }
    const bool ctrlOnly = (event.modifiers & KeyMod::Ctrl) != 0 &&
                          (event.modifiers & (KeyMod::Alt | KeyMod::Super | KeyMod::Shift)) == 0;
    if (ctrlOnly) {
      int mode = -1;
      if (event.sym == XKB_KEY_1) {
        mode = 0;
      } else if (event.sym == XKB_KEY_2) {
        mode = 1;
      } else if (event.sym == XKB_KEY_3) {
        mode = 2;
      }
      if (mode >= 0) {
        switch (m_page) {
        case Page::Albums:
          if (mode == 2) {
            return false;
          }
          setAlbumsListView(mode == 1);
          return true;
        case Page::Artists:
          if (mode == 2) {
            return false;
          }
          setPageGridView(Page::Artists, mode == 0);
          return true;
        case Page::Playlists:
          if (mode == 2) {
            return false;
          }
          setPageGridView(Page::Playlists, mode == 0);
          return true;
        case Page::Folders:
          setFoldersViewMode(mode);
          return true;
        default:
          return false;
        }
      }
      if (showingGrid()) {
        if (event.sym == XKB_KEY_equal || event.sym == XKB_KEY_KP_Add || event.sym == XKB_KEY_plus) {
          setGridZoomStep(m_gridZoomStep + 1);
          return true;
        }
        if (event.sym == XKB_KEY_minus || event.sym == XKB_KEY_KP_Subtract) {
          setGridZoomStep(m_gridZoomStep - 1);
          return true;
        }
        if (event.sym == XKB_KEY_0 || event.sym == XKB_KEY_KP_0) {
          setGridZoomStep(2);
          return true;
        }
      }
      return false;
    }
    if ((event.modifiers & kStrictBindingMods) != 0) {
      return false;
    }
    switch (m_page) {
    case Page::Albums:
      if (m_albumsListView) {
        return handleListNavigation(event);
      }
      return handleGridNavigation(event, m_albumAdapter.get(), m_albumGrid,
                                  [this] { return m_albumAdapter->focusIndex; },
                                  [this](std::optional<std::size_t> v) { m_albumAdapter->focusIndex = v; },
                                  [this](std::size_t i) { m_albumAdapter->activateIndex(i, false); });
    case Page::Artists:
      if (m_artistsGridView) {
        return handleGridNavigation(event, m_entityGridAdapter.get(), m_entityGrid,
                                    [this] { return m_entityGridAdapter->focusIndex; },
                                    [this](std::optional<std::size_t> v) { m_entityGridAdapter->focusIndex = v; },
                                    [this](std::size_t i) { m_entityGridAdapter->activateIndex(i, false); });
      }
      return handleListNavigation(event);
    case Page::Playlists:
      if (m_playlistsGridView) {
        return handleGridNavigation(event, m_entityGridAdapter.get(), m_entityGrid,
                                    [this] { return m_entityGridAdapter->focusIndex; },
                                    [this](std::optional<std::size_t> v) { m_entityGridAdapter->focusIndex = v; },
                                    [this](std::size_t i) { m_entityGridAdapter->activateIndex(i, false); });
      }
      return handleListNavigation(event);
    case Page::Tracks:
    case Page::AlbumDetail:
    case Page::PlaylistDetail:
    case Page::Queue:
      return handleListNavigation(event);
    case Page::Folders:
      if (m_foldersViewMode == 1) {
        return handleListNavigation(event);
      }
      if (m_foldersViewMode == 0) {
        return handleGridNavigation(event, m_entityGridAdapter.get(), m_entityGrid,
                                    [this] { return m_entityGridAdapter->focusIndex; },
                                    [this](std::optional<std::size_t> v) { m_entityGridAdapter->focusIndex = v; },
                                    [this](std::size_t i) { m_entityGridAdapter->activateIndex(i, false); });
      }
      return false;
    default:
      return false;
    }
  }

  void Application::onKeyboardEvent(const KeyboardEvent& event) {
    if (m_surface == nullptr) {
      return;
    }
    if (m_selectDropdown.isSelectDropdownOpen()) {
      m_selectDropdown.onKeyboardEvent(event);
      return;
    }
    m_keyboardModifiers = event.modifiers;
    // Keybinding capture (Settings): swallow input until a key is
    // pressed; Escape cancels, other keys become the new binding.
    if (m_captureAction.has_value()) {
      if (event.pressed && !event.preedit) {
        if (event.sym == XKB_KEY_Escape) {
          m_captureAction.reset();
          requestRebuild();
          return;
        }
        if (event.sym != 0 && !isModifierKeysym(event.sym)) {
          setBinding(*m_captureAction, KeyBinding{event.sym, event.modifiers & kAllBindingMods});
          m_captureAction.reset();
          requestRebuild();
        }
      }
      return;
    }
    if (!m_onboardingOpen && !m_setupDialogOpen && !m_promptOpen && !m_outputsPopupVisible && event.pressed && !event.preedit && matchesBinding(m_bindGlobalSearch, event)) {
      toggleGlobalSearch();
      return;
    }
    if (m_menuVisible && event.pressed && !event.preedit &&
        (event.sym == XKB_KEY_Escape || matchesBinding(m_bindBack, event))) {
      hideEntityMenu();
      return;
    }
    // The prompt modal renders topmost, so it gets Esc first.
    if (m_promptOpen && event.pressed && !event.preedit &&
        (event.sym == XKB_KEY_Escape || matchesBinding(m_bindBack, event))) {
      dismissPrompt();
      return;
    }
    // The onboarding wizard renders topmost, so it gets Esc/Enter
    // first. Enter advances (buttons are not tab stops app-wide):
    // welcome -> next step, local folder -> validate+advance, MPD
    // fields -> test, Ctrl+Enter on the MPD step -> continue (once
    // tested), summary -> finish.
    if (m_onboardingOpen && event.pressed && !event.preedit) {
      if (event.sym == XKB_KEY_Escape || matchesBinding(m_bindBack, event)) {
        finishOnboarding();
        return;
      }
      if (event.sym == XKB_KEY_Return || event.sym == XKB_KEY_KP_Enter) {
        const bool ctrl = (event.modifiers & KeyMod::Ctrl) != 0;
        if (m_obStep == 0) {
          onboardingContinueFromWelcome();
        } else if (m_obStep == 1) {
          onboardingContinueFromLocal();
        } else if (m_obStep == 2) {
          if (ctrl) {
            onboardingContinueFromMpd();
          } else {
            testOnboardingMpd();
          }
        } else {
          finishOnboarding();
        }
        return;
      }
    }
    // The setup dialog renders above Settings, so it gets Esc next.
    if (m_setupDialogOpen && event.pressed && !event.preedit &&
        (event.sym == XKB_KEY_Escape || matchesBinding(m_bindBack, event))) {
      dismissSetupDialog();
      return;
    }
    if (m_settingsDialogOpen && event.pressed && !event.preedit &&
        (event.sym == XKB_KEY_Escape || matchesBinding(m_bindBack, event))) {
      closeSettingsDialog();
      return;
    }
    if (m_outputsPopupVisible && event.pressed && !event.preedit &&
        (event.sym == XKB_KEY_Escape || matchesBinding(m_bindBack, event))) {
      hideOutputsPopup();
      return;
    }
    // Start typing anywhere outside a text field to jump straight into
    // the current page's search field; the character is delivered there
    // by the dispatch below. Keys already bound to actions keep their
    // shortcuts, and pages without a search field are unaffected.
    const bool boundToAction = matchesBinding(m_bindTogglePause, event) || matchesBinding(m_bindNext, event) ||
        matchesBinding(m_bindPrevious, event) || matchesBinding(m_bindBack, event);
    if (!boundToAction && !m_onboardingOpen && !m_onboardingOpen && !m_settingsDialogOpen && !m_setupDialogOpen && !m_promptOpen && !m_outputsPopupVisible && !m_globalSearchOpen && !m_searchFieldFocused &&
        m_searchInput != nullptr && event.pressed &&
        !event.preedit && event.utf32 >= 0x21 && event.utf32 != 0x7f &&
        (event.modifiers & kStrictBindingMods) == 0) {
      // Expands the collapsed magnifier field (or refocuses it) — the
      // character itself is delivered by the dispatch below.
      setSearchExpanded(true);
    }
    if (m_globalSearchOpen) {
      if (event.pressed && !event.preedit) {
        if (event.sym == XKB_KEY_Escape || matchesBinding(m_bindBack, event)) {
          closeGlobalSearch();
          return;
        }
        if (event.sym == XKB_KEY_Up) {
          moveSearchSelection(-1);
          return;
        }
        if (event.sym == XKB_KEY_Down) {
          moveSearchSelection(1);
          return;
        }
        if (event.sym == XKB_KEY_Return || event.sym == XKB_KEY_KP_Enter) {
          activateSearchSelection();
          return;
        }
      }
    } else if (m_searchFieldFocused && !m_onboardingOpen && !m_settingsDialogOpen && !m_setupDialogOpen && !m_promptOpen && !m_outputsPopupVisible) {
      if (event.pressed && !event.preedit && matchesBinding(m_bindBack, event)) {
        clearActiveSearch();
        setSearchExpanded(false);
        return;
      }
    } else if (!m_onboardingOpen && !m_settingsDialogOpen && !m_setupDialogOpen && !m_promptOpen && !m_outputsPopupVisible) {
      if (event.pressed && !event.preedit) {
        bool handled = true;
        if (matchesBinding(m_bindTogglePause, event)) {
          if (m_playbackWorker != nullptr) {
            m_playbackWorker->togglePause();
          }
        } else if (matchesBinding(m_bindNext, event)) {
          if (m_playbackWorker != nullptr) {
            m_playbackWorker->playNext();
          }
        } else if (matchesBinding(m_bindPrevious, event)) {
          if (m_playbackWorker != nullptr) {
            m_playbackWorker->playPrevious();
          }
        } else if (matchesBinding(m_bindUndo, event)) {
          undoQueueAction();
        } else if (matchesBinding(m_bindRedo, event)) {
          redoQueueAction();
        } else if (handleQueueKeyboard(event)) {
          handled = true;
        } else if (handleViewKeyboard(event)) {
          handled = true;
        } else if (matchesBinding(m_bindBack, event)) {
          if (m_page == Page::Queue) {
            // Same resets as closeQueueView (this path bypasses it).
            m_queueQuery.clear();
            m_searchExpanded = false;
            m_clearArmed = false;
            m_page = m_pageBeforeOverlay;
          } else if (m_page == Page::NowPlaying) {
            m_page = m_pageBeforeOverlay;
          } else if (m_page == Page::Lyrics) {
            m_page = m_pageBeforeOverlay;
          } else if (m_page == Page::AlbumDetail) {
            m_page = (m_albumOpenedFromArtist && !m_selectedArtist.empty()) ? Page::ArtistDetail : Page::Albums;
            m_albumOpenedFromArtist = false;
          } else if (m_page == Page::ArtistDetail) {
            m_page = Page::Artists;
          } else if (m_page == Page::Folders) {
            if (m_folderPath.empty()) {
              handled = false;
            } else {
              navigateUpFolder();
            }
          } else if (m_page == Page::PlaylistDetail) {
            m_page = Page::Playlists;
          } else if (!m_artistFilter.empty()) {
            m_artistFilter.clear();
            rebuildVisibleAlbums();
          } else if (handleViewKeyboard(event)) {
            handled = true;
          } else {
            handled = false;
          }
          if (handled) {
            requestRebuild();
          }
        } else {
          handled = false;
        }
        if (handled) {
          return;
        }
      }
    }
    m_inputDispatcher.keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
    if (m_sceneRoot != nullptr && m_sceneRoot->layoutDirty()) {
      m_surface->requestLayout();
    } else if (m_sceneRoot != nullptr && m_sceneRoot->paintDirty()) {
      m_surface->requestRedraw();
    }
  }

} // namespace mpdplayer
