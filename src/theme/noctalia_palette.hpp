#pragma once

#include "ui/palette.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpdplayer {

  // Parses one Noctalia palette JSON document (format v1, v2 or v3,
  // with dark/light mode objects or a single root-level palette) and
  // expands it to a full Palette using the shell's derivation rules
  // for the container roles. Returns nullopt for unsupported versions
  // or when the palette has no primary/surface to derive from.
  [[nodiscard]] std::optional<Palette> parseNoctaliaPalette(std::string_view json, bool light);

  // Parses one [section] of a Pollen-generated TOML palette (the
  // Luciole template's colors.toml: [colors] follows the desktop,
  // [dark]/[light] hold both variants). `light` only drives container
  // derivation for roles the file omits. Returns nullopt when the
  // section has no primary/surface.
  [[nodiscard]] std::optional<Palette> parseTomlPalette(std::string_view toml, std::string_view section, bool light);

  // Watches the shell's settings.toml [theme] section and the palette
  // file it points at, applying the resolved palette with setPalette()
  // whenever either changes. Community/custom sources load their
  // palette file; builtin sources resolve through the ported builtin
  // token tables (upstream src/theme/builtin_palettes.cpp). Wallpaper
  // sources and unreadable/unusable palette files fall back to a
  // built-in palette for the resolved light/dark mode, so the app
  // follows mode switches instead of freezing on a stale palette
  // (or starting from the lib's all-black default). The Pollen side
  // additionally reads Pollen's generated template palette
  // (~/.config/luciole/colors.toml) when following Pollen.
  // Names of the builtin palettes embedded from upstream (for pickers).
  [[nodiscard]] std::vector<std::string> builtinPaletteNames();

  // The key color roles a user can override individually in Custom
  // mode, with the config.toml [appearance] key each persists to.
  // The primary role keeps the historical `appearance.accent` key.
  struct CustomColorRole {
    ColorRole role;
    const char* label;
    const char* settingKey;
  };
  [[nodiscard]] std::vector<CustomColorRole> customColorRoles();

  // Sirinia's own appearance choice, layered over the shell watchers.
  // Mode::Noctalia/Mode::Pollen keep the matching shell-driven
  // behavior; Mode::ShellAuto picks the shell from the session
  // desktop (Pollen vs Noctalia); other modes override palette
  // selection while light/dark still comes from the shell mode (or
  // the portal scheme for Mode::System).
  struct AppearanceRequest {
    enum class Mode { Noctalia, Pollen, ShellAuto, System, Builtin, Custom };
    Mode mode = Mode::Noctalia;
    std::string builtin;
    std::filesystem::path customPath;
    // "#RRGGBB" per-role color overrides (Custom mode only), applied
    // on top of the resolved palette: accent families also re-derive
    // their container/on-color pairs.
    std::vector<std::pair<ColorRole, std::string>> roleOverrides;
    std::optional<bool> systemLight;         // explicit scheme override (any mode)
    std::optional<bool> portalLight;         // raw portal preference (fallback resolution)
  };

  class NoctaliaPaletteWatcher {
  public:
    using AppearanceProvider = std::function<AppearanceRequest()>;

    void setAppearanceProvider(AppearanceProvider provider) { m_provider = std::move(provider); }

    // UI thread only. Returns true when a different palette was applied.
    bool poll();

  private:
    void resolve();
    void resolvePollen();
    bool loadAndApply(const std::vector<std::pair<ColorRole, std::string>>& overrides);
    bool loadPollenAndApply(const std::vector<std::pair<ColorRole, std::string>>& overrides, bool lightHint,
                            const std::optional<bool>& schemeOverride);
    bool applyPalette(Palette candidate, const std::vector<std::pair<ColorRole, std::string>>& overrides,
                      const std::string& what);

    AppearanceProvider m_provider;
    std::filesystem::path m_settingsPath;
    std::filesystem::path m_palettePath;
    std::string m_builtinName;
    std::filesystem::file_time_type m_settingsStamp{};
    std::string m_signature;
    std::optional<bool> m_noctaliaLight;
    // Pollen side: state-dir pollen.toml [theme] (same key names as
    // Noctalia) plus the generated template palettes it renders.
    std::filesystem::path m_pollenSettingsPath;
    std::filesystem::path m_pollenPalettePath;
    std::string m_pollenBuiltinName;
    std::filesystem::file_time_type m_pollenSettingsStamp{};
    std::optional<bool> m_pollenLight;
    bool m_light = false;
    bool m_polled = false;
  };

} // namespace mpdplayer
