#include "theme/noctalia_palette.hpp"

#include "core/log.h"

#include <array>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mpdplayer {

  namespace {
    constexpr Logger kLog("theme");

    std::string trim(std::string_view text) {
      const std::size_t begin = text.find_first_not_of(" \t\r\n");
      if (begin == std::string_view::npos) {
        return {};
      }
      const std::size_t end = text.find_last_not_of(" \t\r\n");
      return std::string(text.substr(begin, end - begin + 1));
    }

    std::filesystem::path homeDir() {
      const char* home = std::getenv("HOME");
      return home != nullptr && home[0] != '\0' ? std::filesystem::path(home) : std::filesystem::path{};
    }

    std::string envValue(const char* name) {
      const char* value = std::getenv(name);
      return value != nullptr && value[0] != '\0' ? value : std::string{};
    }

    std::filesystem::path configNoctaliaDir() {
      if (const std::string base = envValue("NOCTALIA_CONFIG_HOME"); !base.empty()) {
        return std::filesystem::path(base) / "noctalia";
      }
      if (const std::string base = envValue("XDG_CONFIG_HOME"); !base.empty()) {
        return std::filesystem::path(base) / "noctalia";
      }
      const auto home = homeDir();
      return home.empty() ? std::filesystem::path{} : home / ".config" / "noctalia";
    }

    std::filesystem::path stateNoctaliaDir() {
      if (const std::string base = envValue("NOCTALIA_STATE_HOME"); !base.empty()) {
        return std::filesystem::path(base) / "noctalia";
      }
      if (const std::string base = envValue("XDG_STATE_HOME"); !base.empty()) {
        return std::filesystem::path(base) / "noctalia";
      }
      const auto home = homeDir();
      return home.empty() ? std::filesystem::path{} : home / ".local" / "state" / "noctalia";
    }

    std::filesystem::path configHomeDir() {
      if (const std::string base = envValue("XDG_CONFIG_HOME"); !base.empty()) {
        return std::filesystem::path(base);
      }
      const auto home = homeDir();
      return home.empty() ? std::filesystem::path{} : home / ".config";
    }

    std::filesystem::path configPollenDir() {
      const auto base = configHomeDir();
      return base.empty() ? std::filesystem::path{} : base / "pollen";
    }

    std::filesystem::path statePollenDir() {
      if (const std::string base = envValue("XDG_STATE_HOME"); !base.empty()) {
        return std::filesystem::path(base) / "pollen";
      }
      const auto home = homeDir();
      return home.empty() ? std::filesystem::path{} : home / ".local" / "state" / "pollen";
    }

    // Pollen's builtin Luciole template output: a full M3 palette
    // ([colors] follows the desktop mode) regenerated on every theme
    // change, for every palette source (builtin, community, custom,
    // wallpaper). This is the palette file third-party apps read.
    std::filesystem::path lucioleColorsPath() {
      const auto base = configHomeDir();
      return base.empty() ? std::filesystem::path{} : base / "luciole" / "colors.toml";
    }

    // Optional dedicated file a Pollen community template may render
    // for Sirinia (pollen-templates convention: pollen-theme.toml).
    // Preferred over the Luciole file when present.
    std::filesystem::path siriniaPollenThemePath() {
      const auto base = configHomeDir();
      return base.empty() ? std::filesystem::path{} : base / "sirinia" / "pollen-theme.toml";
    }

    // True when the session desktop names Pollen (pollen:umbriel).
    bool sessionIsPollen() {
      const auto containsPollen = [](std::string_view value) {
        std::string lowered(value);
        for (char& c : lowered) {
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return lowered.find("pollen") != std::string::npos;
      };
      return containsPollen(envValue("XDG_CURRENT_DESKTOP")) || containsPollen(envValue("XDG_SESSION_DESKTOP")) ||
             envValue("DESKTOP_SESSION") == "pollen";
    }

    std::filesystem::file_time_type stampOf(const std::filesystem::path& path) {
      if (path.empty()) {
        return {};
      }
      std::error_code ec;
      const auto stamp = std::filesystem::last_write_time(path, ec);
      return ec ? std::filesystem::file_time_type{} : stamp;
    }

    std::optional<std::string> readFile(const std::filesystem::path& path) {
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        return std::nullopt;
      }
      std::ostringstream buffer;
      buffer << in.rdbuf();
      return buffer.str();
    }

    std::string percentEncode(std::string_view name) {
      static constexpr char kHex[] = "0123456789ABCDEF";
      std::string out;
      out.reserve(name.size());
      for (const unsigned char c : name) {
        const bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
            c == '_' || c == '-' || c == '~' || c == '%';
        // '%' stays so already-encoded names (Ayu%20Red) pass through.
        if (keep) {
          out.push_back(static_cast<char>(c));
        } else {
          out.push_back('%');
          out.push_back(kHex[(c >> 4) & 0xF]);
          out.push_back(kHex[c & 0xF]);
        }
      }
      return out;
    }

    std::string withJsonSuffix(const std::string& name) {
      return name.ends_with(".json") ? name : name + ".json";
    }

    struct ThemeSettings {
      std::string source;
      std::string mode;
      std::string communityPalette;
      std::string customPalette;
      std::string builtin;
    };

    ThemeSettings parseThemeSettings(const std::string& toml) {
      ThemeSettings settings;
      bool inTheme = false;
      std::istringstream lines(toml);
      std::string line;
      while (std::getline(lines, line)) {
        const std::string trimmed = trim(line);
        if (trimmed.starts_with('[')) {
          const std::size_t close = trimmed.find(']');
          inTheme = close != std::string::npos && trim(std::string_view(trimmed).substr(1, close - 1)) == "theme";
          continue;
        }
        if (!inTheme) {
          continue;
        }
        const std::size_t eq = trimmed.find('=');
        if (eq == std::string::npos) {
          continue;
        }
        const std::string key = trim(std::string_view(trimmed).substr(0, eq));
        std::string value = trim(std::string_view(trimmed).substr(eq + 1));
        if (value.starts_with('"')) {
          const std::size_t endQuote = value.find('"', 1);
          value = endQuote == std::string::npos ? value.substr(1) : value.substr(1, endQuote - 1);
        }
        if (key == "source") {
          settings.source = value;
        } else if (key == "mode") {
          settings.mode = value;
        } else if (key == "community_palette") {
          settings.communityPalette = value;
        } else if (key == "custom_palette") {
          settings.customPalette = value;
        } else if (key == "builtin") {
          settings.builtin = value;
        }
      }
      return settings;
    }

    // Collects key = "value" pairs from one [section] of a TOML
    // document (Pollen's generated colors.toml tables).
    std::unordered_map<std::string, std::string> tomlSectionValues(std::string_view toml, std::string_view section) {
      std::unordered_map<std::string, std::string> values;
      bool inSection = false;
      std::istringstream lines{std::string(toml)};
      std::string line;
      while (std::getline(lines, line)) {
        const std::string trimmed = trim(line);
        if (trimmed.starts_with('#')) {
          continue;
        }
        if (trimmed.starts_with('[')) {
          const std::size_t close = trimmed.find(']');
          inSection = close != std::string::npos &&
                      trim(std::string_view(trimmed).substr(1, close - 1)) == section;
          continue;
        }
        if (!inSection) {
          continue;
        }
        const std::size_t eq = trimmed.find('=');
        if (eq == std::string::npos) {
          continue;
        }
        const std::string key = trim(std::string_view(trimmed).substr(0, eq));
        std::string value = trim(std::string_view(trimmed).substr(eq + 1));
        if (value.starts_with('"')) {
          const std::size_t endQuote = value.find('"', 1);
          value = endQuote == std::string::npos ? value.substr(1) : value.substr(1, endQuote - 1);
        }
        values[key] = value;
      }
      return values;
    }

    std::optional<std::string> tomlSectionValue(std::string_view toml, std::string_view section,
                                                std::string_view key) {
      const auto values = tomlSectionValues(toml, section);
      const auto it = values.find(std::string(key));
      return it == values.end() ? std::nullopt : std::optional<std::string>(it->second);
    }

    // Extracts the {...} object following "name": in a JSON document.
    std::optional<std::string> extractObjectField(std::string_view json, const std::string& name) {
      const std::string needle = "\"" + name + "\"";
      const std::size_t keyPos = json.find(needle);
      if (keyPos == std::string_view::npos) {
        return std::nullopt;
      }
      const std::size_t open = json.find('{', keyPos + needle.size());
      if (open == std::string_view::npos) {
        return std::nullopt;
      }
      int depth = 0;
      bool inString = false;
      bool escaped = false;
      for (std::size_t i = open; i < json.size(); ++i) {
        const char c = json[i];
        if (inString) {
          if (escaped) {
            escaped = false;
          } else if (c == '\\') {
            escaped = true;
          } else if (c == '"') {
            inString = false;
          }
          continue;
        }
        if (c == '"') {
          inString = true;
        } else if (c == '{') {
          ++depth;
        } else if (c == '}' && --depth == 0) {
          return std::string(json.substr(open, i - open + 1));
        }
      }
      return std::nullopt;
    }

    // Collects flat "key": "value" string pairs from a JSON object.
    std::vector<std::pair<std::string, std::string>> jsonStringPairs(std::string_view obj) {
      std::vector<std::pair<std::string, std::string>> pairs;
      std::size_t i = 0;
      const auto readString = [&obj](std::size_t pos, std::string& out, std::size_t& after) {
        if (pos >= obj.size() || obj[pos] != '"') {
          return false;
        }
        out.clear();
        ++pos;
        while (pos < obj.size()) {
          const char c = obj[pos];
          if (c == '\\' && pos + 1 < obj.size()) {
            out.push_back(obj[pos + 1]);
            pos += 2;
            continue;
          }
          if (c == '"') {
            after = pos + 1;
            return true;
          }
          out.push_back(c);
          ++pos;
        }
        return false;
      };
      std::string key;
      std::string value;
      std::size_t after = 0;
      while (i < obj.size()) {
        const std::size_t quote = obj.find('"', i);
        if (quote == std::string_view::npos || !readString(quote, key, after)) {
          break;
        }
        std::size_t colon = obj.find(':', after);
        if (colon == std::string_view::npos) {
          break;
        }
        ++colon;
        while (colon < obj.size() && std::isspace(static_cast<unsigned char>(obj[colon])) != 0) {
          ++colon;
        }
        if (colon < obj.size() && obj[colon] == '"' && readString(colon, value, after)) {
          pairs.emplace_back(key, value);
          i = after;
        } else {
          i = after;
        }
      }
      return pairs;
    }

    std::optional<int> jsonVersion(std::string_view json) {
      const std::string needle = "\"version\"";
      const std::size_t keyPos = json.find(needle);
      if (keyPos == std::string_view::npos) {
        return 1;
      }
      const std::size_t colon = json.find(':', keyPos + needle.size());
      if (colon == std::string_view::npos) {
        return std::nullopt;
      }
      std::size_t pos = colon + 1;
      while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos])) != 0) {
        ++pos;
      }
      int value = 0;
      const auto* begin = json.data() + pos;
      const auto* end = json.data() + json.size();
      const auto [ptr, ec] = std::from_chars(begin, end, value);
      return ec == std::errc{} && ptr != begin ? std::optional<int>(value) : std::nullopt;
    }

    float contrastRatio(const Color& a, const Color& b) {
      const float la = relativeLuminance(a);
      const float lb = relativeLuminance(b);
      return (std::max(la, lb) + 0.05F) / (std::min(la, lb) + 0.05F);
    }

    // Mirrors the shell's ensureContrast: nudge lightness away from the
    // background until the pair reaches minRatio.
    Color ensureContrast(Color fg, const Color& bg, float minRatio) {
      if (contrastRatio(fg, bg) >= minRatio) {
        return fg;
      }
      float h = 0.0F;
      float s = 0.0F;
      float l = 0.0F;
      rgbToHsl(fg, h, s, l);
      const float step = relativeLuminance(bg) > 0.35F ? -0.01F : 0.01F;
      for (int i = 0; i < 100; ++i) {
        l = std::clamp(l + step, 0.0F, 1.0F);
        const Color candidate = hsl(h, s, l, fg.a);
        if (contrastRatio(candidate, bg) >= minRatio) {
          return candidate;
        }
        if (l <= 0.0F || l >= 1.0F) {
          break;
        }
      }
      const Color black{0.0F, 0.0F, 0.0F, fg.a};
      const Color white{1.0F, 1.0F, 1.0F, fg.a};
      return contrastRatio(black, bg) >= contrastRatio(white, bg) ? black : white;
    }

    Color shiftedLightness(const Color& color, float delta, float lightFloor, float darkCeil, bool light) {
      float h = 0.0F;
      float s = 0.0F;
      float l = 0.0F;
      rgbToHsl(color, h, s, l);
      const float shifted = light ? std::max(l - delta, lightFloor) : std::min(l + delta, darkCeil);
      return hsl(h, s, shifted, color.a);
    }

    // Format v1 keys (m-prefixed camelCase) mapped to v2 role tokens.
    const std::pair<const char*, const char*> kV1Keys[] = {
        {"mPrimary", "primary"},           {"mOnPrimary", "on_primary"},
        {"mSecondary", "secondary"},       {"mOnSecondary", "on_secondary"},
        {"mTertiary", "tertiary"},         {"mOnTertiary", "on_tertiary"},
        {"mError", "error"},               {"mOnError", "on_error"},
        {"mSurface", "surface"},           {"mOnSurface", "on_surface"},
        {"mSurfaceVariant", "surface_container"},
        {"mOnSurfaceVariant", "on_surface_variant"},
        {"mOutline", "outline_variant"},   {"mShadow", "shadow"},
        {"mHover", "hover"},               {"mOnHover", "on_hover"},
    };

    // Built-in palette tokens ported from the shells' builtin tables
    // (noctalia-dev/noctalia and noctalia-dev/pollen, both MIT): the
    // 10 shared palettes plus Pollen's own. The 15 FixedPalette
    // tokens per mode, in kBuiltinTokenRoles order. Terminal colors
    // from upstream are omitted (Sirinia has no terminal palette).
    // Hover follows the shared-table convention (hover = tertiary).
    struct BuiltinPaletteTokens {
      const char* name;
      std::array<const char*, 15> dark;
      std::array<const char*, 15> light;
    };
    constexpr std::array<ColorRole, 15> kBuiltinTokenRoles = {
        ColorRole::Primary, ColorRole::OnPrimary, ColorRole::Secondary, ColorRole::OnSecondary, ColorRole::Tertiary, ColorRole::OnTertiary, ColorRole::Error, ColorRole::OnError, ColorRole::Surface, ColorRole::OnSurface, ColorRole::SurfaceContainer, ColorRole::OnSurfaceVariant, ColorRole::OutlineVariant, ColorRole::Hover, ColorRole::OnHover};
    constexpr std::array<BuiltinPaletteTokens, 11> kBuiltinPalettes = {{
        {"Ayu", {"#E6B450", "#0B0E14", "#AAD94C", "#0B0E14", "#39BAE6", "#0B0E14", "#D95757", "#0B0E14", "#0B0E14", "#D1D1C7", "#1e222a", "#8E959E", "#565B66", "#39BAE6", "#0B0E14"}, {"#FF8F40", "#F8F9FA", "#86B300", "#F8F9FA", "#55B4D4", "#F8F9FA", "#E65050", "#F8F9FA", "#F8F9FA", "#42474C", "#E4E6E9", "#6E757C", "#8A9199", "#55B4D4", "#F8F9FA"}},
        {"Catppuccin", {"#cba6f7", "#11111b", "#fab387", "#11111b", "#94e2d5", "#11111b", "#f38ba8", "#11111b", "#1e1e2e", "#cdd6f4", "#313244", "#a3b4eb", "#4c4f69", "#94e2d5", "#11111b"}, {"#8839ef", "#eff1f5", "#fe640b", "#eff1f5", "#40a02b", "#eff1f5", "#d20f39", "#dce0e8", "#eff1f5", "#4c4f69", "#ccd0da", "#6c6f85", "#a5adcb", "#40a02b", "#eff1f5"}},
        {"Dracula", {"#bd93f9", "#282A36", "#ff79c6", "#4e1d32", "#8be9fd", "#003543", "#FF5555", "#282A36", "#282A36", "#F8F8F2", "#44475A", "#d6d8e0", "#5a5e77", "#8be9fd", "#003543"}, {"#8332f4", "#ffffff", "#ff1399", "#ffffff", "#0398b9", "#ffffff", "#FF5555", "#282A36", "#f8f8f2", "#282a36", "#e6e6ea", "#44475a", "#cacad3", "#0398b9", "#ffffff"}},
        {"Eldritch", {"#37f499", "#171928", "#04d1f9", "#171928", "#a48cf2", "#171928", "#f16c75", "#171928", "#212337", "#ebfafa", "#292e42", "#ABB4DA", "#3b4261", "#a48cf2", "#171928"}, {"#fb5bb6", "#1e2029", "#0ad6ff", "#1e2029", "#8a69f7", "#1e2029", "#fb5b66", "#1e2029", "#f0f3f4", "#1e2029", "#d5d9db", "#1e2029", "#c9cbcd", "#8a69f7", "#1e2029"}},
        {"Gruvbox", {"#b8bb26", "#282828", "#fabd2F", "#282828", "#83a598", "#282828", "#fb4934", "#282828", "#282828", "#fbf1c7", "#3c3836", "#ebdbb2", "#57514e", "#83a598", "#282828"}, {"#98971a", "#fbf1c7", "#d79921", "#fbf1c7", "#458588", "#fbf1c7", "#cc241d", "#fbf1c7", "#fbf1c7", "#3c3836", "#ebdbb2", "#7c6f64", "#bdae93", "#458588", "#fbf1c7"}},
        {"Kanagawa", {"#76946a", "#1f1f28", "#c0a36e", "#1f1f28", "#7e9cd8", "#1f1f28", "#c34043", "#1f1f28", "#1f1f28", "#c8c093", "#2a2a37", "#717c7c", "#363646", "#7e9cd8", "#1f1f28"}, {"#6f894e", "#f2ecbc", "#77713F", "#f2ecbc", "#4d699b", "#f2ecbc", "#c84053", "#f2ecbc", "#f2ecbc", "#545464", "#e5ddb0", "#8a8980", "#cfc49c", "#4d699b", "#f2ecbc"}},
        {"Noctalia", {"#f7e9a8", "#302c1e", "#b3b8ed", "#252740", "#a0ddc0", "#1d3029", "#ed8296", "#3b2029", "#15162e", "#ece9f4", "#20213d", "#a5a7c6", "#3e4166", "#a0ddc0", "#1d3029"}, {"#5058b1", "#f0eff7", "#555e88", "#f0eff7", "#3b4168", "#fff0bd", "#a53c59", "#f0eff7", "#dcddea", "#292b45", "#cfd2e4", "#414765", "#a4aac9", "#3b4168", "#fff0bd"}},
        {"Nord", {"#8fbcbb", "#2e3440", "#88c0d0", "#2e3440", "#5e81ac", "#2e3440", "#bf616a", "#2e3440", "#2e3440", "#eceff4", "#3b4252", "#d8dee9", "#505a70", "#5e81ac", "#2e3440"}, {"#5e81ac", "#eceff4", "#64adc2", "#eceff4", "#6fa9a8", "#eceff4", "#bf616a", "#eceff4", "#eceff4", "#2e3440", "#e5e9f0", "#4c566a", "#c5cedd", "#6fa9a8", "#eceff4"}},
        {"Pollen", {"#fd9900", "#241b10", "#a9bccb", "#1b1b1b", "#f3cb8e", "#241b10", "#ff6e5a", "#1b1b1b", "#1b1b1b", "#f0f0f0", "#2e2e2e", "#ababab", "#656565", "#f3cb8e", "#241b10"}, {"#935900", "#ffffff", "#4a5f70", "#ffffff", "#80521d", "#ffffff", "#c43a26", "#ffffff", "#faf8f4", "#2e2e2e", "#f0ece6", "#65615b", "#8c8377", "#80521d", "#ffffff"}},
        {"Rosé Pine", {"#ebbcba", "#191724", "#9ccfd8", "#191724", "#31748F", "#e0def4", "#eb6f92", "#191724", "#191724", "#e0def4", "#26233a", "#908caa", "#403d52", "#524f67", "#e0def4"}, {"#d7827e", "#faf4ed", "#56949F", "#faf4ed", "#286983", "#faf4ed", "#b4637a", "#faf4ed", "#fffaf3", "#575279", "#f2e9e1", "#797593", "#dfdad9", "#cecacd", "#575279"}},
        {"Tokyo-Night", {"#7aa2f7", "#16161e", "#bb9af7", "#16161e", "#9ece6a", "#16161e", "#f7768e", "#16161e", "#1a1b26", "#c0caf5", "#24283b", "#9aa5ce", "#353D57", "#9ece6a", "#16161e"}, {"#2e7de9", "#e1e2e7", "#9854f1", "#e1e2e7", "#587539", "#e1e2e7", "#f52a65", "#e1e2e7", "#e1e2e7", "#3760bf", "#d0d5e3", "#6172b0", "#b4b5b9", "#587539", "#e1e2e7"}},
    }};

    Palette expandPaletteColors(const std::unordered_map<ColorRole, Color>& colors, bool light) {
    Palette palette{};
    const auto direct = [&colors](ColorRole role) {
      const auto it = colors.find(role);
      return it == colors.end() ? clearColor() : it->second;
    };
    palette.primary = direct(ColorRole::Primary);
    palette.onPrimary = direct(ColorRole::OnPrimary);
    palette.secondary = direct(ColorRole::Secondary);
    palette.onSecondary = direct(ColorRole::OnSecondary);
    palette.tertiary = direct(ColorRole::Tertiary);
    palette.onTertiary = direct(ColorRole::OnTertiary);
    palette.error = direct(ColorRole::Error);
    palette.onError = direct(ColorRole::OnError);
    palette.surface = direct(ColorRole::Surface);
    palette.onSurface = direct(ColorRole::OnSurface);
    palette.onSurfaceVariant = direct(ColorRole::OnSurfaceVariant);
    palette.surfaceContainer = direct(ColorRole::SurfaceContainer);
    palette.outlineVariant = direct(ColorRole::OutlineVariant);
    palette.shadow = direct(ColorRole::Shadow);
    palette.hover = direct(ColorRole::Hover);
    palette.onHover = direct(ColorRole::OnHover);

    // Derivation mirrors the shell's expandFixedPaletteMode: containers
    // are the accent mixed into the surface, surface ramp steps by
    // lightness. Roles present in the file always win.
    const auto derivedOr = [&colors](ColorRole role, const Color& derived) {
      const auto it = colors.find(role);
      return it == colors.end() ? derived : it->second;
    };
    const auto makeContainer = [&palette](const Color& accent) {
      return lerpColor(palette.surface, accent, 0.30F);
    };
    palette.primaryContainer = derivedOr(ColorRole::PrimaryContainer, makeContainer(palette.primary));
    palette.secondaryContainer = derivedOr(ColorRole::SecondaryContainer, makeContainer(palette.secondary));
    palette.tertiaryContainer = derivedOr(ColorRole::TertiaryContainer, makeContainer(palette.tertiary));
    palette.errorContainer = derivedOr(ColorRole::ErrorContainer, makeContainer(palette.error));
    palette.onPrimaryContainer =
        derivedOr(ColorRole::OnPrimaryContainer, ensureContrast(palette.primary, palette.primaryContainer, 4.5F));
    palette.onSecondaryContainer = derivedOr(ColorRole::OnSecondaryContainer,
                                             ensureContrast(palette.secondary, palette.secondaryContainer, 4.5F));
    palette.onTertiaryContainer =
        derivedOr(ColorRole::OnTertiaryContainer, ensureContrast(palette.tertiary, palette.tertiaryContainer, 4.5F));
    palette.onErrorContainer =
        derivedOr(ColorRole::OnErrorContainer, ensureContrast(palette.error, palette.errorContainer, 4.5F));
    palette.surfaceContainerLow = derivedOr(ColorRole::SurfaceContainerLow,
                                            lerpColor(palette.surface, palette.surfaceContainer, 0.5F));
    palette.surfaceContainerHigh = derivedOr(
        ColorRole::SurfaceContainerHigh, shiftedLightness(palette.surfaceContainer, 0.04F, 0.60F, 0.40F, light));
    palette.surfaceContainerHighest = derivedOr(
        ColorRole::SurfaceContainerHighest,
        shiftedLightness(palette.surfaceContainer, 0.08F, 0.55F, 0.45F, light));
    palette.scrim = derivedOr(ColorRole::Scrim, Color{0.0F, 0.0F, 0.0F, 1.0F});
    // Pollen palettes (generated TOML, format v3 JSON) carry no
    // hover roles; upstream derives highlights from the surface
    // ramp. Mirror the fallback palette's convention.
    if (!colors.contains(ColorRole::Hover)) {
      palette.hover = palette.surfaceContainerHigh;
    }
    if (!colors.contains(ColorRole::OnHover)) {
      palette.onHover = palette.onSurface;
    }
    return palette;
    }

    std::optional<Palette> builtinPalette(const std::string& name, bool light) {
      const auto folded = [](std::string text) {
        for (char& c : text) {
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return text;
      };
      for (const auto& entry : kBuiltinPalettes) {
        if (folded(name) != folded(entry.name)) {
          continue;
        }
        const auto& tokens = light ? entry.light : entry.dark;
        std::unordered_map<ColorRole, Color> colors;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
          Color color{};
          if (tryParseHexColor(tokens[i], color)) {
            colors[kBuiltinTokenRoles[i]] = color;
          }
        }
        if (!colors.contains(ColorRole::Primary) || !colors.contains(ColorRole::Surface)) {
          return std::nullopt;
        }
        return expandPaletteColors(colors, light);
      }
      return std::nullopt;
    }

    // Built-in fallback used when the shell theme has no palette file
    // (builtin/wallpaper sources, missing or unusable file, or no
    // Noctalia settings at all): Material baseline tokens, so the app
    // still follows the resolved light/dark mode instead of freezing on
    // a stale palette or starting from the lib's all-black default.
    Palette fallbackPalette(bool light) {
      const auto hex = [](const char* text) {
        Color color{};
        tryParseHexColor(text, color);
        return color;
      };
      Palette palette{};
      if (light) {
        palette.primary = hex("#6750A4");
        palette.onPrimary = hex("#FFFFFF");
        palette.primaryContainer = hex("#EADDFF");
        palette.onPrimaryContainer = hex("#21005D");
        palette.secondary = hex("#625B71");
        palette.onSecondary = hex("#FFFFFF");
        palette.secondaryContainer = hex("#E8DEF8");
        palette.onSecondaryContainer = hex("#1D192B");
        palette.tertiary = hex("#7D5260");
        palette.onTertiary = hex("#FFFFFF");
        palette.tertiaryContainer = hex("#FFD8E4");
        palette.onTertiaryContainer = hex("#31111D");
        palette.error = hex("#B3261E");
        palette.onError = hex("#FFFFFF");
        palette.errorContainer = hex("#F9DEDC");
        palette.onErrorContainer = hex("#93000A");
        palette.surface = hex("#FEF7FF");
        palette.onSurface = hex("#1D1B20");
        palette.onSurfaceVariant = hex("#49454F");
        palette.surfaceContainerLow = hex("#F7F2FA");
        palette.surfaceContainer = hex("#F3EDF7");
        palette.surfaceContainerHigh = hex("#ECE6F0");
        palette.surfaceContainerHighest = hex("#E6E0E9");
        palette.outlineVariant = hex("#CAC4D0");
        palette.shadow = hex("#000000");
        palette.scrim = hex("#000000");
        palette.hover = palette.surfaceContainerHigh;
        palette.onHover = palette.onSurface;
      } else {
        palette.primary = hex("#D0BCFF");
        palette.onPrimary = hex("#381E72");
        palette.primaryContainer = hex("#4F378B");
        palette.onPrimaryContainer = hex("#EADDFF");
        palette.secondary = hex("#CCC2DC");
        palette.onSecondary = hex("#332D41");
        palette.secondaryContainer = hex("#4A4458");
        palette.onSecondaryContainer = hex("#E8DEF8");
        palette.tertiary = hex("#EFB8C8");
        palette.onTertiary = hex("#633B48");
        palette.tertiaryContainer = hex("#633B48");
        palette.onTertiaryContainer = hex("#FFD8E4");
        palette.error = hex("#F2B8B5");
        palette.onError = hex("#601410");
        palette.errorContainer = hex("#8C1D18");
        palette.onErrorContainer = hex("#F9DEDC");
        palette.surface = hex("#141218");
        palette.onSurface = hex("#E6E1E5");
        palette.onSurfaceVariant = hex("#CAC4D0");
        palette.surfaceContainerLow = hex("#1D1B20");
        palette.surfaceContainer = hex("#211F26");
        palette.surfaceContainerHigh = hex("#2B2930");
        palette.surfaceContainerHighest = hex("#36343B");
        palette.outlineVariant = hex("#49454F");
        palette.shadow = hex("#000000");
        palette.scrim = hex("#000000");
        palette.hover = palette.surfaceContainerHigh;
        palette.onHover = palette.onSurface;
      }
      return palette;
    }

  } // namespace

  std::vector<std::string> builtinPaletteNames() {
    std::vector<std::string> names;
    names.reserve(kBuiltinPalettes.size());
    for (const auto& palette : kBuiltinPalettes) {
      names.emplace_back(palette.name);
    }
    return names;
  }

  std::vector<CustomColorRole> customColorRoles() {
    return {
        {ColorRole::Primary, "Primary", "appearance.accent"},
        {ColorRole::Secondary, "Secondary", "appearance.customSecondary"},
        {ColorRole::Tertiary, "Tertiary", "appearance.customTertiary"},
        {ColorRole::Error, "Error", "appearance.customError"},
        {ColorRole::Surface, "Surface", "appearance.customSurface"},
        {ColorRole::OnSurface, "On surface", "appearance.customOnSurface"},
    };
  }

  std::optional<Palette> parseNoctaliaPalette(std::string_view json, bool light) {
    const auto version = jsonVersion(json);
    // Format v3 (Pollen custom palettes) keeps the v2 snake_case
    // token layout; upstream derives hover from the surface ramp
    // instead of reading hover roles, which expandPaletteColors
    // mirrors when the file omits them.
    if (!version.has_value() || *version < 1 || *version > 3) {
      return std::nullopt;
    }
    const auto darkObj = extractObjectField(json, "dark");
    const auto lightObj = extractObjectField(json, "light");
    const bool hasModes = darkObj.has_value() || lightObj.has_value();
    std::string modeText;
    if (light) {
      if (lightObj.has_value()) {
        modeText = *lightObj;
      } else if (hasModes) {
        return std::nullopt;
      } else {
        modeText = std::string(json);
      }
    } else {
      if (darkObj.has_value()) {
        modeText = *darkObj;
      } else if (hasModes) {
        return std::nullopt;
      } else {
        modeText = std::string(json);
      }
    }

    std::unordered_map<ColorRole, Color> colors;
    for (const auto& [key, value] : jsonStringPairs(modeText)) {
      std::optional<ColorRole> role;
      if (*version == 1) {
        for (const auto& [v1Key, token] : kV1Keys) {
          if (key == v1Key) {
            role = colorRoleFromToken(token);
            break;
          }
        }
      } else {
        role = colorRoleFromToken(key);
      }
      if (!role.has_value()) {
        continue;
      }
      Color color;
      if (tryParseHexColor(value, color)) {
        colors[*role] = color;
      }
    }
    if (!colors.contains(ColorRole::Primary) || !colors.contains(ColorRole::Surface)) {
      return std::nullopt;
    }

    return expandPaletteColors(colors, light);
  }

  std::optional<Palette> parseTomlPalette(std::string_view toml, std::string_view section, bool light) {
    std::unordered_map<ColorRole, Color> colors;
    for (const auto& [key, value] : tomlSectionValues(toml, section)) {
      const auto role = colorRoleFromToken(key);
      if (!role.has_value()) {
        continue;
      }
      Color color;
      if (tryParseHexColor(value, color)) {
        colors[*role] = color;
      }
    }
    if (!colors.contains(ColorRole::Primary) || !colors.contains(ColorRole::Surface)) {
      return std::nullopt;
    }
    return expandPaletteColors(colors, light);
  }

  void NoctaliaPaletteWatcher::resolve() {
    m_palettePath.clear();
    m_builtinName.clear();
    const auto text = readFile(m_settingsPath);
    if (!text.has_value()) {
      m_light = false;
      m_noctaliaLight.reset();
      return;
    }
    const ThemeSettings settings = parseThemeSettings(*text);
    m_light = settings.mode == "light";
    m_noctaliaLight = settings.mode == "light" ? std::optional<bool>(true)
                        : settings.mode == "dark" ? std::optional<bool>(false)
                                                  : std::nullopt;
    if (settings.source == "custom" && !settings.customPalette.empty()) {
      m_palettePath = configNoctaliaDir() / "palettes" / withJsonSuffix(settings.customPalette);
    } else if (settings.source == "community" && !settings.communityPalette.empty()) {
      const auto dir = stateNoctaliaDir() / "community-palettes";
      const auto encoded = dir / withJsonSuffix(percentEncode(settings.communityPalette));
      std::error_code ec;
      m_palettePath = std::filesystem::is_regular_file(encoded, ec) ? encoded
                                                                    : dir / withJsonSuffix(settings.communityPalette);
    } else if (settings.source == "builtin" && !settings.builtin.empty()) {
      m_builtinName = settings.builtin;
    }
    // wallpaper sources have no palette file: keep the fallback.
  }

  bool NoctaliaPaletteWatcher::applyPalette(Palette candidate,
                                             const std::vector<std::pair<ColorRole, std::string>>& overrides,
                                             const std::string& what) {
    // Per-role overrides (Custom mode): surface first so accent
    // containers derive from it, then each accent family with its
    // on-color (by luminance) and re-derived container pair —
    // mirroring expandPaletteColors so overridden roles stay coherent.
    std::unordered_map<ColorRole, Color> parsed;
    for (const auto& [role, hex] : overrides) {
      Color color;
      if (tryParseHexColor(hex, color)) {
        parsed[role] = color;
      }
    }
    if (const auto it = parsed.find(ColorRole::Surface); it != parsed.end()) {
      candidate.surface = it->second;
      candidate.surfaceContainerLow = lerpColor(candidate.surface, candidate.surfaceContainer, 0.5F);
      candidate.surfaceContainerHigh =
          shiftedLightness(candidate.surfaceContainer, 0.04F, 0.60F, 0.40F, m_light);
      candidate.surfaceContainerHighest =
          shiftedLightness(candidate.surfaceContainer, 0.08F, 0.55F, 0.45F, m_light);
    }
    if (const auto it = parsed.find(ColorRole::OnSurface); it != parsed.end()) {
      candidate.onSurface = it->second;
    }
    const auto applyFamily = [&parsed, &candidate](ColorRole role, Color& target, Color& onTarget, Color& container,
                                                   Color& onContainer) {
      const auto it = parsed.find(role);
      if (it == parsed.end()) {
        return;
      }
      target = it->second;
      const float luminance = 0.2126F * target.r + 0.7152F * target.g + 0.0722F * target.b;
      onTarget = luminance > 0.6F ? rgba(0.0F, 0.0F, 0.0F) : rgba(1.0F, 1.0F, 1.0F);
      container = lerpColor(candidate.surface, target, 0.30F);
      onContainer = ensureContrast(target, container, 4.5F);
    };
    applyFamily(ColorRole::Primary, candidate.primary, candidate.onPrimary, candidate.primaryContainer,
                candidate.onPrimaryContainer);
    applyFamily(ColorRole::Secondary, candidate.secondary, candidate.onSecondary, candidate.secondaryContainer,
                candidate.onSecondaryContainer);
    applyFamily(ColorRole::Tertiary, candidate.tertiary, candidate.onTertiary, candidate.tertiaryContainer,
                candidate.onTertiaryContainer);
    applyFamily(ColorRole::Error, candidate.error, candidate.onError, candidate.errorContainer,
                candidate.onErrorContainer);
    setResolvedThemeLight(m_light);
    if (candidate == palette) {
      return false;
    }
    setPalette(candidate);
    kLog.info("applied {} palette ({})", what, m_light ? "light" : "dark");
    return true;
  }

  bool NoctaliaPaletteWatcher::loadAndApply(const std::vector<std::pair<ColorRole, std::string>>& overrides) {
    if (m_palettePath.empty()) {
      if (const auto builtin = builtinPalette(m_builtinName, m_light)) {
        return applyPalette(*builtin, overrides, "builtin " + m_builtinName);
      }
      return applyPalette(fallbackPalette(m_light), overrides, "fallback");
    }
    const auto text = readFile(m_palettePath);
    if (!text.has_value()) {
      return applyPalette(fallbackPalette(m_light), overrides, "fallback");
    }
    const auto parsed = parseNoctaliaPalette(*text, m_light);
    if (!parsed.has_value()) {
      kLog.warn("ignoring unusable palette {}", m_palettePath.string());
      return applyPalette(fallbackPalette(m_light), overrides, "fallback");
    }
    return applyPalette(*parsed, overrides, "palette " + m_palettePath.string());
  }

  void NoctaliaPaletteWatcher::resolvePollen() {
    m_pollenPalettePath.clear();
    m_pollenBuiltinName.clear();
    m_pollenLight.reset();
    const auto text = readFile(m_pollenSettingsPath);
    if (!text.has_value()) {
      return;
    }
    // Pollen's [theme] keys mirror Noctalia's (source/mode/builtin/
    // community_palette/custom_palette), so the same parser applies.
    // Note: Settings writes this state file, which wins over
    // ~/.config/pollen/*.toml upstream; the generated template
    // palette below already reflects the fully merged config.
    const ThemeSettings settings = parseThemeSettings(*text);
    m_pollenLight = settings.mode == "light" ? std::optional<bool>(true)
                      : settings.mode == "dark" ? std::optional<bool>(false)
                                                 : std::nullopt;
    if (settings.source == "custom" && !settings.customPalette.empty()) {
      m_pollenPalettePath = configPollenDir() / "palettes" / withJsonSuffix(settings.customPalette);
    } else if (settings.source == "community" && !settings.communityPalette.empty()) {
      const auto dir = statePollenDir() / "community-palettes";
      const auto encoded = dir / withJsonSuffix(percentEncode(settings.communityPalette));
      std::error_code ec;
      m_pollenPalettePath = std::filesystem::is_regular_file(encoded, ec) ? encoded
                                                                          : dir / withJsonSuffix(settings.communityPalette);
    } else if (settings.source == "builtin" && !settings.builtin.empty()) {
      m_pollenBuiltinName = settings.builtin;
    }
    // wallpaper sources have no palette file: keep the fallback.
  }

  bool NoctaliaPaletteWatcher::loadPollenAndApply(const std::vector<std::pair<ColorRole, std::string>>& overrides,
                                                  bool lightHint,
                                                  const std::optional<bool>& schemeOverride) {
    // Primary: Pollen's generated template palette. [colors] already
    // follows the desktop (including its time-of-day auto mode and
    // pure-black dark variant) for every source type; an explicit
    // Sirinia scheme override selects the [light]/[dark] table.
    for (const auto& path : {siriniaPollenThemePath(), lucioleColorsPath()}) {
      const auto text = readFile(path);
      if (!text.has_value()) {
        continue;
      }
      const bool light = schemeOverride.value_or(m_pollenLight.value_or(lightHint));
      bool resolvedLight = light;
      const std::string section = schemeOverride.has_value() ? (light ? "light" : "dark") : "colors";
      if (section == "colors" && !m_pollenLight.has_value()) {
        // Auto mode: [colors] duplicates one of the two tables;
        // infer which from the surface role.
        if (const auto surface = tomlSectionValue(*text, "colors", "surface"); surface.has_value()) {
          if (tomlSectionValue(*text, "light", "surface") == surface) {
            resolvedLight = true;
          } else if (tomlSectionValue(*text, "dark", "surface") == surface) {
            resolvedLight = false;
          }
        }
      }
      const auto parsed = parseTomlPalette(*text, section, resolvedLight);
      if (!parsed.has_value()) {
        kLog.warn("ignoring unusable Pollen palette {}", path.string());
        continue;
      }
      m_light = resolvedLight;
      return applyPalette(*parsed, overrides, "Pollen " + path.filename().string());
    }
    // Fallback when no template palette exists (e.g. the Luciole
    // template is disabled and its file removed): resolve from
    // pollen.toml like the Noctalia path.
    m_light = schemeOverride.value_or(m_pollenLight.value_or(lightHint));
    if (!m_pollenPalettePath.empty()) {
      if (const auto text = readFile(m_pollenPalettePath)) {
        if (const auto parsed = parseNoctaliaPalette(*text, m_light)) {
          return applyPalette(*parsed, overrides, "Pollen palette " + m_pollenPalettePath.string());
        }
        kLog.warn("ignoring unusable Pollen palette {}", m_pollenPalettePath.string());
      }
      return applyPalette(fallbackPalette(m_light), overrides, "Pollen fallback");
    }
    if (const auto builtin = builtinPalette(m_pollenBuiltinName, m_light)) {
      return applyPalette(*builtin, overrides, "Pollen builtin " + m_pollenBuiltinName);
    }
    return applyPalette(fallbackPalette(m_light), overrides, "Pollen fallback");
  }

  bool NoctaliaPaletteWatcher::poll() {
    if (m_settingsPath.empty()) {
      m_settingsPath = stateNoctaliaDir() / "settings.toml";
    }
    if (m_pollenSettingsPath.empty()) {
      m_pollenSettingsPath = statePollenDir() / "pollen.toml";
    }
    const AppearanceRequest request = m_provider ? m_provider() : AppearanceRequest{};
    const auto settingsStamp = stampOf(m_settingsPath);
    if (!m_polled || settingsStamp != m_settingsStamp) {
      m_settingsStamp = settingsStamp;
      resolve();
    }
    const auto pollenSettingsStamp = stampOf(m_pollenSettingsPath);
    if (!m_polled || pollenSettingsStamp != m_pollenSettingsStamp) {
      m_pollenSettingsStamp = pollenSettingsStamp;
      resolvePollen();
    }
    const bool pollenShell = request.mode == AppearanceRequest::Mode::Pollen ||
                             (request.mode == AppearanceRequest::Mode::ShellAuto && sessionIsPollen());
    // Explicit shell modes follow their own shell; Builtin/Custom
    // Automatic follows the running session's shell (previously it
    // always read Noctalia's mode, even in a Pollen session).
    const std::optional<bool> shellLight = request.mode == AppearanceRequest::Mode::Noctalia ? m_noctaliaLight
        : pollenShell || sessionIsPollen()                                                ? m_pollenLight
                                                                                            : m_noctaliaLight;
    // Resolution priority: explicit scheme override > portal (System
    // mode) > shell's explicit mode > portal (shell "auto") > dark.
    const std::optional<bool> resolvedLight =
        request.systemLight.has_value() ? request.systemLight
        : request.mode == AppearanceRequest::Mode::System ? request.portalLight
        : shellLight.has_value()                            ? shellLight
                                                           : request.portalLight;
    const bool light = resolvedLight.value_or(false);
    std::filesystem::path effectivePath = m_palettePath;
    std::string effectiveBuiltin = m_builtinName;
    switch (request.mode) {
    case AppearanceRequest::Mode::System:
      // The portal only reports light/dark; resolve through the Ayu
      // builtin pair (the app's default palette family).
      effectivePath.clear();
      effectiveBuiltin = "Ayu";
      break;
    case AppearanceRequest::Mode::Builtin:
      effectivePath.clear();
      effectiveBuiltin = request.builtin;
      break;
    case AppearanceRequest::Mode::Custom:
      effectivePath = request.customPath;
      effectiveBuiltin.clear();
      break;
    case AppearanceRequest::Mode::Noctalia:
    case AppearanceRequest::Mode::Pollen:
    case AppearanceRequest::Mode::ShellAuto:
      break;
    }
    const auto paletteStamp = stampOf(effectivePath);
    const auto lucioleStamp = pollenShell ? stampOf(lucioleColorsPath()) : std::filesystem::file_time_type{};
    const auto siriniaPollenStamp =
        pollenShell ? stampOf(siriniaPollenThemePath()) : std::filesystem::file_time_type{};
    std::string overridesSignature;
    for (const auto& [role, hex] : request.roleOverrides) {
      overridesSignature += std::to_string(static_cast<int>(role)) + "=" + hex + ",";
    }
    const std::string signature = std::to_string(static_cast<int>(request.mode)) + "|" + (light ? "1" : "0") +
        "|" + effectiveBuiltin + "|" + effectivePath.string() +
        "|" + std::to_string(paletteStamp.time_since_epoch().count()) +
        "|" + std::to_string(settingsStamp.time_since_epoch().count()) +
        "|" + std::to_string(pollenSettingsStamp.time_since_epoch().count()) +
        "|" + std::to_string(lucioleStamp.time_since_epoch().count()) +
        "|" + std::to_string(siriniaPollenStamp.time_since_epoch().count()) + "|" + overridesSignature +
        "|" + (pollenShell ? m_pollenBuiltinName + "|" + m_pollenPalettePath.string() : "");
    bool changed = false;
    if (!m_polled || signature != m_signature) {
      m_signature = signature;
      m_light = light;
      if (pollenShell) {
        changed = loadPollenAndApply(request.roleOverrides, light, request.systemLight);
      } else {
        m_palettePath = std::move(effectivePath);
        m_builtinName = std::move(effectiveBuiltin);
        changed = loadAndApply(request.roleOverrides);
      }
    }
    m_polled = true;
    return changed;
  }

} // namespace mpdplayer
