#pragma once

#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mpdplayer {

  // Freedesktop icon-theme resolution, mirroring the core of Luciole's
  // IconResolver (src/system/icon_resolver.cpp there): theme inheritance
  // via index.theme, size-aware candidate scoring (range match, then
  // gentle downscaling, SVG over PNG), hicolor/Adwaita fallbacks, then
  // unthemed base/pixmap dirs. Deliberately simpler than Luciole's: no
  // live theme watching or generation counters — the plan is built once
  // per process. Themes advertising FollowsColorScheme are reported via
  // colorSchemeThemeRoots() so the application can recolor their SVGs
  // with the active palette (codecs::setIconColorScheme).
  class IconResolver {
  public:
    IconResolver();

    // Resolve an icon name (e.g. "folder") for the given on-screen pixel
    // size (0 = any size, first match). Returns an absolute path, or an
    // empty string when no theme provides the icon.
    const std::string& resolve(const std::string& iconName, int targetSize = 0);

    // The active theme name from GSettings / GTK settings files.
    static std::string activeThemeName();

    // Theme roots (no trailing slash) whose index.theme sets
    // FollowsColorScheme=true, across the active theme and its
    // inheritance chain (plus hicolor/Adwaita fallbacks).
    [[nodiscard]] std::vector<std::string> colorSchemeThemeRoots() const { return m_colorSchemeRoots; }

    // Unique icon file paths resolved so far (for cache invalidation
    // when the color scheme changes).
    [[nodiscard]] std::vector<std::string> resolvedIconPaths() const;

  private:
    struct Dir {
      std::string path; // with trailing slash
      int size = 0;
      int minSize = 0;
      int maxSize = 0;
      std::string theme;
      bool exists = false;
    };

    void rebuild();
    static void buildThemeSearchPaths(const std::string& themeName, const std::vector<std::string>& baseDirs,
                                      std::set<std::string>& visited, std::vector<Dir>& searchDirs,
                                      std::unordered_set<std::string>& seenPaths,
                                      std::vector<std::string>& colorSchemeRoots);
    [[nodiscard]] std::string findIcon(const std::string& name, int targetSize) const;

    std::vector<std::string> m_baseDirs;
    std::vector<std::string> m_pixmapDirs;
    std::vector<std::string> m_colorSchemeRoots;
    std::vector<Dir> m_searchDirs;
    std::unordered_map<std::string, std::string> m_cache;
    std::unordered_set<std::string> m_missing;
    std::string m_empty;
  };

} // namespace mpdplayer
