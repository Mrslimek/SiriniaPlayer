#include "app/application.hpp"

#include "system/local_stream_player.hpp"

#include "cursor-shape-v1-client-protocol.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "render/animation/motion_service.h"
#include "ui/list_header.hpp"
#include "ui/controls/list_drag.h"
#include "ui/controls/glyph.h"
#include "ui/controls/image.h"
#include "ui/controls/label.h"
#include "ui/controls/separator.h"
#include "ui/controls/slider.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "wayland/toplevel_surface.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <format>
#include <linux/input-event-codes.h>
#include <utility>

namespace mpdplayer {

  namespace {

    std::string joinParts(std::vector<std::string> parts, const char* separator = " — ") {
      std::string out;
      for (auto& part : parts) {
        if (part.empty()) {
          continue;
        }
        if (!out.empty()) {
          out += separator;
        }
        out += part;
      }
      return out;
    }

    std::string escapeMarkup(std::string_view text) {
      std::string out;
      out.reserve(text.size());
      for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out.push_back(c); break;
        }
      }
      return out;
    }

    // Pango markup with the first case-insensitive match in the accent color.
    std::string highlightedMarkup(const std::string& text, const std::string& query) {
      const auto match = findSearchMatch(text, query);
      if (!match.has_value() || match->first == match->second) {
        return escapeMarkup(text);
      }
      const std::string hex = formatRgbHex(colorForRole(ColorRole::Primary));
      return escapeMarkup(std::string_view(text).substr(0, match->first)) + "<span foreground=\"" + hex + "\"><b>" +
          escapeMarkup(std::string_view(text).substr(match->first, match->second - match->first)) + "</b></span>" +
          escapeMarkup(std::string_view(text).substr(match->second));
    }

    struct AudioFormatParts {
      int rate = 0;
      int bits = 0;
      int channels = 0;
    };

    std::optional<AudioFormatParts> parseAudioFormat(const std::string& raw) {
      const std::size_t first = raw.find(':');
      if (first == std::string::npos) {
        return std::nullopt;
      }
      const std::size_t second = raw.find(':', first + 1);
      if (second == std::string::npos) {
        return std::nullopt;
      }
      const auto parsePart = [](std::string_view text, int& value) {
        const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
        return ec == std::errc{} && ptr == text.data() + text.size();
      };
      AudioFormatParts parts;
      if (!parsePart(std::string_view(raw).substr(0, first), parts.rate) ||
          !parsePart(std::string_view(raw).substr(first + 1, second - first - 1), parts.bits) ||
          !parsePart(std::string_view(raw).substr(second + 1), parts.channels)) {
        return std::nullopt;
      }
      return parts;
    }

    std::string fileNameOfUri(const std::string& uri) {
      std::string path = uri;
      if (path.starts_with("mock://")) {
        path = path.substr(7);
      }
      const std::size_t slash = path.find_last_of('/');
      return slash == std::string::npos ? path : path.substr(slash + 1);
    }

    std::string formatFileSize(std::uint64_t bytes) {
      if (bytes < 1024) {
        return std::format("{} B", bytes);
      }
      if (bytes < 1024 * 1024) {
        return std::format("{:.1f} KB", static_cast<double>(bytes) / 1024.0);
      }
      if (bytes < 1024ULL * 1024 * 1024) {
        return std::format("{:.1f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
      }
      return std::format("{:.1f} GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    }

    // Local file size when the track file is reachable from this
    // machine (real URI, or the conventional music directory);
    // remote libraries simply report nothing.
    std::optional<std::uint64_t> fileSizeOfTrack(const Track& track) {
      std::filesystem::path file(track.realUri);
      if (file.empty() && !track.uri.empty() && !track.uri.contains("://")) {
        if (const char* env = std::getenv("MPD_MUSIC_DIR"); env != nullptr && env[0] != '\0') {
          file = std::filesystem::path(env) / track.uri;
        } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
          file = std::filesystem::path(home) / "Music" / track.uri;
        }
      }
      if (file.empty()) {
        return std::nullopt;
      }
      std::error_code ec;
      const auto size = std::filesystem::file_size(file, ec);
      return ec ? std::nullopt : std::optional<std::uint64_t>(size);
    }

    std::vector<std::string> urisOf(const Album& album) {
      std::vector<std::string> uris;
      uris.reserve(album.tracks.size());
      for (const auto& track : album.tracks) {
        uris.push_back(track.uri);
      }
      return uris;
    }

    double totalDuration(const std::vector<Track>& tracks) {
      double total = 0.0;
      for (const auto& track : tracks) {
        total += track.durationSeconds;
      }
      return total;
    }

    constexpr float kTileOverhead = 64.0F;
    constexpr float kRowHeight = 54.0F;

    // One pooled album card: artwork box on top, title and artist below.
    // The grid sizes the tile; the tile frames its image to the cell.
    class AlbumTile final : public InputArea {
    public:
      AlbumTile() {
        setAcceptedButtons(buttonMask(BTN_LEFT));
        setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
        auto layout = ui::column({
            .out = &m_layout,
            .align = FlexAlign::Stretch,
            .gap = 6.0F,
            .padding = 8.0F,
        });
        addChild(std::move(layout));

        auto host = ui::box({
            .out = &m_artHost,
            .styleRadius = Style::radiusLg,
            .configure = [](Box& box) {
              box.setClipChildren(true);
              box.setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
            },
        });
        m_layout->addChild(std::move(host));
        m_artHost->addChild(ui::image({
            .out = &m_image,
            .fit = ImageFit::Cover,
            .styleRadius = Style::radiusLg,
            .visible = false,
            .participatesInLayout = false,
        }));
        m_artHost->addChild(ui::glyph({
            .out = &m_placeholder,
            .glyph = "music",
            .glyphSize = 40.0F,
            .color = colorSpecFromRole(ColorRole::Primary),
            .participatesInLayout = false,
        }));
        // State-only equalizer for the currently playing album: a
        // scrim + animated bars centered on the artwork (manual
        // geometry, no layout participation; see updateEqualizer).
        auto artScrim = ui::box({
            .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
            .styleRadius = Style::radiusLg,
            .visible = false,
            .participatesInLayout = false,
        });
        m_artScrim = static_cast<Box*>(m_artHost->addChild(std::move(artScrim)));
        auto eqHost = ui::box({
            .fill = clearColorSpec(),
            .width = kEqHostW,
            .height = kEqHostH,
            .visible = false,
            .participatesInLayout = false,
        });
        m_eqHost = static_cast<Box*>(m_artHost->addChild(std::move(eqHost)));
        for (std::size_t i = 0; i < m_eqBars.size(); ++i) {
          auto bar = ui::box({
              .fill = colorSpecFromRole(ColorRole::Primary),
              .styleRadius = 2.0F,
              .participatesInLayout = false,
          });
          Box* barRaw = static_cast<Box*>(m_eqHost->addChild(std::move(bar)));
          m_eqBars[i] = barRaw;
          barRaw->setFrameSize(kEqBarWidth, 8.0F);
          barRaw->setPosition(kEqBarX[i], kEqHostH - 8.0F);
        }
        // Hover-only Play affordance at the artwork's bottom-right.
        m_playButton = static_cast<Button*>(m_artHost->addChild(ui::button({
            .glyph = "player-play-filled",
            .glyphSize = 16.0F,
            .variant = ButtonVariant::Primary,
            .tooltip = "Play this album",
            .minWidth = 32.0F,
            .minHeight = 32.0F,
            .padding = 4.0F,
            .styleRadius = Style::radiusLg,
            .width = 32.0F,
            .height = 32.0F,
            .visible = false,
            .participatesInLayout = false,
            .onClick = [this] {
              if (m_onPlayAlbum && !m_albumUris.empty()) {
                m_onPlayAlbum(m_albumUris, m_isCurrentAlbum, m_isPauseState);
              }
            },
            .configure = [](Button& button) {
              button.setTabStop(false);
              button.setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
            },
        })));
        // Centered "open" affordance (bug #5): shown on hover/focus
        // while the equalizer is not animating (see updateOpenGlyph).
        m_artHost->addChild(ui::glyph({
            .out = &m_openGlyph,
            .glyph = "arrow-up-right",
            .glyphSize = 40.0F,
            .color = colorSpecFromRole(ColorRole::OnPrimary),
            .visible = false,
            .participatesInLayout = false,
        }));
        m_layout->addChild(ui::label({
            .out = &m_title,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
        }));
        m_layout->addChild(ui::label({
            .out = &m_artist,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
        }));
      }

      void setCellSize(float width, float height) {
        setSize(width, height);
        m_artWidth = std::max(0.0F, width - 16.0F);
        m_artHeight = std::max(0.0F, height - kTileOverhead);
        if (m_layout != nullptr) {
          m_layout->setFrameSize(width, height);
        }
        if (m_artHost != nullptr) {
          m_artHost->setFrameSize(m_artWidth, m_artHeight);
        }
        if (m_image != nullptr) {
          m_image->setPosition(0.0F, 0.0F);
          m_image->setFrameSize(m_artWidth, m_artHeight);
        }
        if (m_placeholder != nullptr) {
          m_placeholder->setGlyphSize(std::min(m_artWidth, m_artHeight) * 0.34F);
        }
        if (m_openGlyph != nullptr) {
          m_openGlyph->setGlyphSize(std::min(m_artWidth, m_artHeight) * 0.30F);
        }
        layoutPlayButton();
        layoutEqualizer();
        if (m_title != nullptr) {
          m_title->setMaxWidth(m_artWidth);
        }
        if (m_artist != nullptr) {
          m_artist->setMaxWidth(m_artWidth);
        }
      }

      void setOnPlayAlbum(std::function<void(const std::vector<std::string>&, bool, bool)> onPlay) {
        m_onPlayAlbum = std::move(onPlay);
      }

      // The button is always visible; overlay hover just grows it a
      // little (32px -> 38px), anchored to the artwork's bottom-right.
      void setPlayButtonOverlayHovered(bool hovered) {
        if (m_playButton == nullptr || hovered == m_overlayHovered) {
          return;
        }
        m_overlayHovered = hovered;
        const float size = hovered ? 38.0F : 32.0F;
        m_playButton->setSize(size, size);
        layoutPlayButton();
        // No explicit layout() here: setSize marks layout dirty and the
        // next arrange pass sizes the button's click area — calling
        // layout() re-entrantly from overlay-hover (which the grid can
        // invoke mid-arrange) crashed the app.
      }

      void layoutPlayButton() {
        if (m_playButton != nullptr) {
          const float size = m_playButton->width();
          m_playButton->setPosition(std::max(0.0F, m_artWidth - 8.0F - size),
                                    std::max(0.0F, m_artHeight - 8.0F - size));
        }
      }

      void bind(const Album& album, const std::string& artPath, Renderer* renderer, bool selected, bool hovered,
                bool isCurrentAlbum, bool isPauseState, bool focused) {
        m_renderer = renderer;
        m_isCurrentAlbum = isCurrentAlbum;
        m_isPauseState = isPauseState;
        if (m_playButton != nullptr) {
          // Visible only while the tile itself is hovered (and not
          // replaced by the equalizer while this album is playing);
          // grows when the pointer is over the button.
          m_playButton->setVisible(hovered && !isPauseState);
          m_playButton->setGlyph(isPauseState ? "player-pause-filled" : "player-play-filled");
          m_playButton->setTooltip(isPauseState ? "Pause this album"
                                       : isCurrentAlbum ? "Resume this album"
                                                        : "Play this album");
        }
        m_albumUris.clear();
        m_albumUris.reserve(album.tracks.size());
        for (const Track& track : album.tracks) {
          m_albumUris.push_back(track.uri);
        }
        m_title->setText(album.title);
        m_artist->setText(album.year > 0 ? std::format("{} · {}", album.artist, album.year) : album.artist);
        if (!artPath.empty() && renderer != nullptr) {
          if (m_image->sourcePath() != artPath) {
            m_image->setSourceFile(*renderer, artPath, ImageSourceOptions{.targetSize = 320});
          }
          m_image->setVisible(true);
          m_placeholder->setVisible(false);
        } else {
          if (renderer != nullptr && !m_image->sourcePath().empty()) {
            m_image->clear(*renderer);
          }
          m_image->setVisible(false);
          m_placeholder->setVisible(true);
        }
        m_selectedState = selected;
        m_hoveredState = hovered;
        m_focusedState = focused;
        applyStateColors();
        updateEqualizer();
        updateOpenGlyph(hovered, focused);
        layoutPlaceholder(renderer);
        layoutOpenGlyph(renderer);
      }

      void applyStateColors() {
        const ItemStateColors colors = itemStateColors(
            m_selectedState, m_hoveredState, ItemStateColors{.fill = clearColorSpec(), .label = colorSpecFromRole(ColorRole::OnSurface)});
        m_layout->setFill(colors.fill);
        m_title->setColor(colors.label);
        m_artHost->setBorder(itemStateBorder(m_selectedState, m_focusedState, m_hoveredState),
                             m_focusedState ? Style::focusRingWidth : (m_selectedState || m_hoveredState) ? 2.0F : 1.0F);
      }

      void setAnimationManager(AnimationManager* mgr) override {
        Node::setAnimationManager(mgr);
        if (mgr == nullptr) {
          m_eqAnimId = 0;
          return;
        }
        if (m_isPauseState) {
          startEqualizerLoop();
        }
      }

      void layoutEqualizer() {
        if (m_artScrim != nullptr) {
          m_artScrim->setFrameSize(m_artWidth, m_artHeight);
          m_artScrim->setPosition(0.0F, 0.0F);
        }
        if (m_eqHost != nullptr) {
          m_eqHost->setPosition(std::max(0.0F, (m_artWidth - kEqHostW) * 0.5F),
                                std::max(0.0F, m_artHeight - kEqHostH - 12.0F));
        }
      }

      // Current album: animated bars while playing (button hidden),
      // frozen bars while paused (hover button returns).
      void updateEqualizer() {
        const bool animated = m_isPauseState;
        const bool frozen = m_isCurrentAlbum && !m_isPauseState;
        if (m_eqHost != nullptr) {
          m_eqHost->setVisible(animated || frozen);
        }
        if (m_artScrim != nullptr) {
          m_artScrim->setVisible(animated || frozen);
        }
        if (m_placeholder != nullptr && m_image != nullptr) {
          m_placeholder->setVisible(!(animated || frozen) && !m_image->visible());
        }
        if (animated) {
          startEqualizerLoop();
        } else {
          stopEqualizerLoop();
          if (frozen) {
            setEqualizerBars(0.15F);
          }
        }
      }

      void startEqualizerLoop() {
        if (m_eqAnimId != 0 || animationManager() == nullptr) {
          return;
        }
        if (!MotionService::instance().enabled()) {
          setEqualizerBars(0.15F);
          return;
        }
        m_eqAnimId = animationManager()->animate(
            0.0F, 1.0F, kEqCycleMs, Easing::Linear,
            [this](float phase) { setEqualizerBars(phase); },
            [this] {
              m_eqAnimId = 0;
              if (m_isPauseState) {
                startEqualizerLoop();
              }
            },
            this);
      }

      void stopEqualizerLoop() {
        if (m_eqAnimId != 0 && animationManager() != nullptr) {
          animationManager()->cancel(m_eqAnimId);
        }
        m_eqAnimId = 0;
      }

      void setEqualizerBars(float phase) {
        static constexpr std::array<float, 4> kFreq{2.0F, 3.0F, 4.0F, 3.0F};
        static constexpr std::array<float, 4> kPhase{0.0F, 1.3F, 2.1F, 4.0F};
        constexpr float kTwoPi = 6.283185307179586F;
        for (std::size_t i = 0; i < m_eqBars.size(); ++i) {
          Box* bar = m_eqBars[i];
          if (bar == nullptr) {
            continue;
          }
          const float wave = 0.5F + 0.5F * std::sin(phase * kTwoPi * kFreq[i] + kPhase[i]);
          const float shaped = std::pow(wave, 1.5F);
          const float h = 4.0F + (kEqHostH - 8.0F) * shaped;
          bar->setFrameSize(kEqBarWidth, h);
          bar->setPosition(kEqBarX[i], kEqHostH - h);
          bar->markPaintDirty();
        }
      }

      // Right-click selection highlight (immediate, without a rebind).
      void setMenuSelected(bool selected) {
        if (m_selectedState == selected) {
          return;
        }
        m_selectedState = selected;
        applyStateColors();
      }

    private:
      void doLayout(Renderer& renderer) override {
        InputArea::doLayout(renderer);
        if (m_image != nullptr) {
          m_image->setPosition(0.0F, 0.0F);
          m_image->setFrameSize(m_artWidth, m_artHeight);
        }
        layoutPlayButton();
        layoutEqualizer();
        layoutPlaceholder(&renderer);
        layoutOpenGlyph(&renderer);
      }

      void layoutPlaceholder(Renderer* renderer) {
        if (m_placeholder == nullptr || renderer == nullptr || m_artWidth <= 0.0F || m_artHeight <= 0.0F) {
          return;
        }
        m_placeholder->measure(*renderer);
        const float w = m_placeholder->width();
        const float h = m_placeholder->height();
        m_placeholder->setPosition(std::round((m_artWidth - w) * 0.5F), std::round((m_artHeight - h) * 0.5F));
      }

      void layoutOpenGlyph(Renderer* renderer) {
        if (m_openGlyph == nullptr || renderer == nullptr || m_artWidth <= 0.0F || m_artHeight <= 0.0F) {
          return;
        }
        m_openGlyph->measure(*renderer);
        const float w = m_openGlyph->width();
        const float h = m_openGlyph->height();
        m_openGlyph->setPosition(std::round((m_artWidth - w) * 0.5F), std::round((m_artHeight - h) * 0.5F));
      }

      // Hover/focus "open" affordance (bug #5): arrow glyph centered
      // on the artwork; replaces the frozen equalizer on hover,
      // mirroring TrackRow's paused-hover play glyph. Hidden while
      // the animated equalizer owns the artwork.
      void updateOpenGlyph(bool hovered, bool focused) {
        const bool showOpen = (hovered || focused) && !m_isPauseState;
        if (m_openGlyph != nullptr) {
          m_openGlyph->setVisible(showOpen);
        }
        if (showOpen) {
          if (m_eqHost != nullptr) {
            m_eqHost->setVisible(false);
          }
          if (m_artScrim != nullptr) {
            m_artScrim->setVisible(true);
          }
          if (m_placeholder != nullptr) {
            m_placeholder->setVisible(false);
          }
        }
      }

      Flex* m_layout = nullptr;
      Box* m_artHost = nullptr;
      Image* m_image = nullptr;
      Glyph* m_placeholder = nullptr;
      Glyph* m_openGlyph = nullptr;
      Button* m_playButton = nullptr;
      Label* m_title = nullptr;
      Label* m_artist = nullptr;
      float m_artWidth = 0.0F;
      float m_artHeight = 0.0F;
      std::vector<std::string> m_albumUris;
      Renderer* m_renderer = nullptr;
      bool m_isCurrentAlbum = false;
      bool m_isPauseState = false;
      bool m_selectedState = false;
      bool m_hoveredState = false;
      bool m_focusedState = false;
      bool m_overlayHovered = false;
      static constexpr float kEqHostW = 40.0F;
      static constexpr float kEqHostH = 24.0F;
      static constexpr float kEqBarWidth = 6.0F;
      static constexpr std::array<float, 4> kEqBarX{0.0F, 11.0F, 22.0F, 33.0F};
      static constexpr float kEqCycleMs = 1400.0F;
      Box* m_artScrim = nullptr;
      Box* m_eqHost = nullptr;
      std::array<Box*, 4> m_eqBars{};
      std::uint32_t m_eqAnimId = 0;
      std::function<void(const std::vector<std::string>&, bool, bool)> m_onPlayAlbum;
    };

    // One pooled entity card for the Artists/Playlists/Tracks/Folders
    // grids: same geometry as AlbumTile (so the shared overlay
    // hit-test rect applies), but bound generically — artwork or a
    // placeholder glyph, title, subtitle, and a hover Play button
    // whose action the adapter supplies per bind.
    class EntityTile final : public InputArea {
    public:
      EntityTile() {
        setAcceptedButtons(buttonMask(BTN_LEFT));
        setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
        auto layout = ui::column({
            .out = &m_layout,
            .align = FlexAlign::Stretch,
            .gap = 6.0F,
            .padding = 8.0F,
        });
        addChild(std::move(layout));

        auto host = ui::box({
            .out = &m_artHost,
            .styleRadius = Style::radiusLg,
            .configure = [](Box& box) {
              box.setClipChildren(true);
              box.setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
            },
        });
        m_layout->addChild(std::move(host));
        m_artHost->addChild(ui::image({
            .out = &m_image,
            .fit = ImageFit::Cover,
            .styleRadius = Style::radiusLg,
            .visible = false,
            .participatesInLayout = false,
        }));
        m_artHost->addChild(ui::glyph({
            .out = &m_placeholder,
            .glyph = "music",
            .glyphSize = 40.0F,
            .color = colorSpecFromRole(ColorRole::Primary),
            .participatesInLayout = false,
        }));
        // State-only equalizer for the currently playing entity:
        // scrim + animated bars centered on the artwork (same
        // contract as AlbumTile; see updateEqualizer).
        auto artScrim = ui::box({
            .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
            .styleRadius = Style::radiusLg,
            .visible = false,
            .participatesInLayout = false,
        });
        m_artScrim = static_cast<Box*>(m_artHost->addChild(std::move(artScrim)));
        auto eqHost = ui::box({
            .fill = clearColorSpec(),
            .width = kEqHostW,
            .height = kEqHostH,
            .visible = false,
            .participatesInLayout = false,
        });
        m_eqHost = static_cast<Box*>(m_artHost->addChild(std::move(eqHost)));
        for (std::size_t i = 0; i < m_eqBars.size(); ++i) {
          auto bar = ui::box({
              .fill = colorSpecFromRole(ColorRole::Primary),
              .styleRadius = 2.0F,
              .participatesInLayout = false,
          });
          Box* barRaw = static_cast<Box*>(m_eqHost->addChild(std::move(bar)));
          m_eqBars[i] = barRaw;
          barRaw->setFrameSize(kEqBarWidth, 8.0F);
          barRaw->setPosition(kEqBarX[i], kEqHostH - 8.0F);
        }
        // Hover-only Play affordance at the artwork's bottom-right
        // (presses are routed by coordinates via the adapter).
        // The centered "open" glyph is added after the button below.
        m_playButton = static_cast<Button*>(m_artHost->addChild(ui::button({
            .glyph = "player-play-filled",
            .glyphSize = 16.0F,
            .variant = ButtonVariant::Primary,
            .tooltip = "Play",
            .minWidth = 32.0F,
            .minHeight = 32.0F,
            .padding = 4.0F,
            .styleRadius = Style::radiusLg,
            .width = 32.0F,
            .height = 32.0F,
            .visible = false,
            .participatesInLayout = false,
            .onClick = [this] {
              if (m_onPlay) {
                m_onPlay();
              }
            },
            .configure = [](Button& button) {
              button.setTabStop(false);
              button.setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
            },
        })));
        // Centered "open" affordance (bug #5): shown on hover/focus
        // for open-activation tiles while the equalizer is not
        // animating (see updateOpenGlyph; adapter clears the flag
        // for folder track tiles, whose activation is play).
        m_artHost->addChild(ui::glyph({
            .out = &m_openGlyph,
            .glyph = "arrow-up-right",
            .glyphSize = 40.0F,
            .color = colorSpecFromRole(ColorRole::OnPrimary),
            .visible = false,
            .participatesInLayout = false,
        }));
        m_layout->addChild(ui::label({
            .out = &m_title,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
        }));
        m_layout->addChild(ui::label({
            .out = &m_subtitle,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
        }));
      }

      void setCellSize(float width, float height) {
        setSize(width, height);
        m_artWidth = std::max(0.0F, width - 16.0F);
        m_artHeight = std::max(0.0F, height - kTileOverhead);
        if (m_layout != nullptr) {
          m_layout->setFrameSize(width, height);
        }
        if (m_artHost != nullptr) {
          m_artHost->setFrameSize(m_artWidth, m_artHeight);
        }
        if (m_image != nullptr) {
          m_image->setPosition(0.0F, 0.0F);
          m_image->setFrameSize(m_artWidth, m_artHeight);
        }
        if (m_placeholder != nullptr) {
          m_placeholder->setGlyphSize(std::min(m_artWidth, m_artHeight) * 0.34F);
        }
        if (m_openGlyph != nullptr) {
          m_openGlyph->setGlyphSize(std::min(m_artWidth, m_artHeight) * 0.30F);
        }
        layoutPlayButton();
        layoutEqualizer();
        if (m_title != nullptr) {
          m_title->setMaxWidth(m_artWidth);
        }
        if (m_subtitle != nullptr) {
          m_subtitle->setMaxWidth(m_artWidth);
        }
      }

      void setOnPlay(std::function<void()> onPlay) { m_onPlay = std::move(onPlay); }

      // Whether the centered hover glyph is the "open" arrow (true)
      // or suppressed (folder track tiles, whose action is play).
      void setShowOpenGlyph(bool show) { m_showOpenGlyph = show; }

      // See AlbumTile: overlay hover grows the button; never call
      // layout() re-entrantly from here.
      void setPlayButtonOverlayHovered(bool hovered) {
        if (m_playButton == nullptr || hovered == m_overlayHovered) {
          return;
        }
        m_overlayHovered = hovered;
        const float size = hovered ? 38.0F : 32.0F;
        m_playButton->setSize(size, size);
        layoutPlayButton();
      }

      void bind(const std::string& title, const std::string& subtitle, const std::string& artPath,
                const char* placeholderGlyph, Renderer* renderer, bool selected, bool hovered,
                const std::string& highlightQuery, const char* playTooltip, bool focused,
                const std::string& placeholderIconPath = {}, bool isCurrentEntity = false,
                bool isCurrentPlaying = false) {
        m_renderer = renderer;
        m_isCurrentEntity = isCurrentEntity;
        m_isCurrentPlaying = isCurrentPlaying;
        if (m_playButton != nullptr) {
          m_playButton->setVisible(hovered && !(isCurrentEntity && isCurrentPlaying));
          m_playButton->setTooltip(playTooltip);
        }
        if (!highlightQuery.empty()) {
          m_title->setUseMarkup(true);
          m_title->setText(highlightedMarkup(title, highlightQuery));
        } else {
          if (m_title->useMarkup()) {
            m_title->setUseMarkup(false);
          }
          m_title->setText(title);
        }
        m_subtitle->setText(subtitle);
        if (m_placeholder != nullptr && placeholderGlyph != nullptr) {
          m_placeholder->setGlyph(placeholderGlyph);
        }
        // Theme icon (e.g. folder) stands in for artwork when there is none.
        const std::string& effectivePath = !artPath.empty() ? artPath : placeholderIconPath;
        if (!effectivePath.empty() && renderer != nullptr) {
          if (m_image->sourcePath() != effectivePath) {
            m_image->setSourceFile(*renderer, effectivePath,
                                   ImageSourceOptions{.targetSize = artPath.empty() ? 256 : 320});
          }
          m_image->setVisible(true);
          m_placeholder->setVisible(false);
        } else {
          if (renderer != nullptr && !m_image->sourcePath().empty()) {
            m_image->clear(*renderer);
          }
          m_image->setVisible(false);
          m_placeholder->setVisible(true);
        }
        m_selectedState = selected;
        m_hoveredState = hovered;
        m_focusedState = focused;
        applyStateColors();
        updateEqualizer();
        updateOpenGlyph(hovered, focused);
        layoutPlaceholder(renderer);
        layoutOpenGlyph(renderer);
      }

      void applyStateColors() {
        const ItemStateColors colors = itemStateColors(
            m_selectedState, m_hoveredState, ItemStateColors{.fill = clearColorSpec(), .label = colorSpecFromRole(ColorRole::OnSurface)});
        m_layout->setFill(colors.fill);
        m_title->setColor(colors.label);
        m_artHost->setBorder(itemStateBorder(m_selectedState, m_focusedState, m_hoveredState),
                             m_focusedState ? Style::focusRingWidth : (m_selectedState || m_hoveredState) ? 2.0F : 1.0F);
      }

      void setAnimationManager(AnimationManager* mgr) override {
        Node::setAnimationManager(mgr);
        if (mgr == nullptr) {
          m_eqAnimId = 0;
          return;
        }
        if (m_isCurrentEntity && m_isCurrentPlaying) {
          startEqualizerLoop();
        }
      }

      void layoutEqualizer() {
        if (m_artScrim != nullptr) {
          m_artScrim->setFrameSize(m_artWidth, m_artHeight);
          m_artScrim->setPosition(0.0F, 0.0F);
        }
        if (m_eqHost != nullptr) {
          m_eqHost->setPosition(std::max(0.0F, (m_artWidth - kEqHostW) * 0.5F),
                                std::max(0.0F, m_artHeight - kEqHostH - 12.0F));
        }
      }

      // Current entity: animated bars while playing (button hidden),
      // frozen bars while paused (hover button returns).
      void updateEqualizer() {
        const bool animated = m_isCurrentEntity && m_isCurrentPlaying;
        const bool frozen = m_isCurrentEntity && !m_isCurrentPlaying;
        if (m_eqHost != nullptr) {
          m_eqHost->setVisible(animated || frozen);
        }
        if (m_artScrim != nullptr) {
          m_artScrim->setVisible(animated || frozen);
        }
        if (m_placeholder != nullptr && m_image != nullptr) {
          m_placeholder->setVisible(!(animated || frozen) && !m_image->visible());
        }
        if (animated) {
          startEqualizerLoop();
        } else {
          stopEqualizerLoop();
          if (frozen) {
            setEqualizerBars(0.15F);
          }
        }
      }

      void startEqualizerLoop() {
        if (m_eqAnimId != 0 || animationManager() == nullptr) {
          return;
        }
        if (!MotionService::instance().enabled()) {
          setEqualizerBars(0.15F);
          return;
        }
        m_eqAnimId = animationManager()->animate(
            0.0F, 1.0F, kEqCycleMs, Easing::Linear,
            [this](float phase) { setEqualizerBars(phase); },
            [this] {
              m_eqAnimId = 0;
              if (m_isCurrentEntity && m_isCurrentPlaying) {
                startEqualizerLoop();
              }
            },
            this);
      }

      void stopEqualizerLoop() {
        if (m_eqAnimId != 0 && animationManager() != nullptr) {
          animationManager()->cancel(m_eqAnimId);
        }
        m_eqAnimId = 0;
      }

      void setEqualizerBars(float phase) {
        static constexpr std::array<float, 4> kFreq{2.0F, 3.0F, 4.0F, 3.0F};
        static constexpr std::array<float, 4> kPhase{0.0F, 1.3F, 2.1F, 4.0F};
        constexpr float kTwoPi = 6.283185307179586F;
        for (std::size_t i = 0; i < m_eqBars.size(); ++i) {
          Box* bar = m_eqBars[i];
          if (bar == nullptr) {
            continue;
          }
          const float wave = 0.5F + 0.5F * std::sin(phase * kTwoPi * kFreq[i] + kPhase[i]);
          const float shaped = std::pow(wave, 1.5F);
          const float h = 4.0F + (kEqHostH - 8.0F) * shaped;
          bar->setFrameSize(kEqBarWidth, h);
          bar->setPosition(kEqBarX[i], kEqHostH - h);
          bar->markPaintDirty();
        }
      }

      // Right-click selection highlight (immediate, without a rebind).
      void setMenuSelected(bool selected) {
        if (m_selectedState == selected) {
          return;
        }
        m_selectedState = selected;
        applyStateColors();
      }

    private:
      void doLayout(Renderer& renderer) override {
        InputArea::doLayout(renderer);
        if (m_image != nullptr) {
          m_image->setPosition(0.0F, 0.0F);
          m_image->setFrameSize(m_artWidth, m_artHeight);
        }
        layoutPlayButton();
        layoutEqualizer();
        layoutPlaceholder(&renderer);
        layoutOpenGlyph(&renderer);
      }

      void layoutPlayButton() {
        if (m_playButton != nullptr) {
          const float size = m_playButton->width();
          m_playButton->setPosition(std::max(0.0F, m_artWidth - 8.0F - size),
                                    std::max(0.0F, m_artHeight - 8.0F - size));
        }
      }

      void layoutPlaceholder(Renderer* renderer) {
        if (m_placeholder == nullptr || renderer == nullptr || m_artWidth <= 0.0F || m_artHeight <= 0.0F) {
          return;
        }
        m_placeholder->measure(*renderer);
        const float w = m_placeholder->width();
        const float h = m_placeholder->height();
        m_placeholder->setPosition(std::round((m_artWidth - w) * 0.5F), std::round((m_artHeight - h) * 0.5F));
      }

      void layoutOpenGlyph(Renderer* renderer) {
        if (m_openGlyph == nullptr || renderer == nullptr || m_artWidth <= 0.0F || m_artHeight <= 0.0F) {
          return;
        }
        m_openGlyph->measure(*renderer);
        const float w = m_openGlyph->width();
        const float h = m_openGlyph->height();
        m_openGlyph->setPosition(std::round((m_artWidth - w) * 0.5F), std::round((m_artHeight - h) * 0.5F));
      }

      // Hover/focus "open" affordance (bug #5): see AlbumTile.
      // Suppressed for folder track tiles (activation is play; the
      // hover Play button covers it) via m_showOpenGlyph.
      void updateOpenGlyph(bool hovered, bool focused) {
        const bool animated = m_isCurrentEntity && m_isCurrentPlaying;
        const bool showOpen = m_showOpenGlyph && (hovered || focused) && !animated;
        if (m_openGlyph != nullptr) {
          m_openGlyph->setVisible(showOpen);
        }
        if (showOpen) {
          if (m_eqHost != nullptr) {
            m_eqHost->setVisible(false);
          }
          if (m_artScrim != nullptr) {
            m_artScrim->setVisible(true);
          }
          if (m_placeholder != nullptr) {
            m_placeholder->setVisible(false);
          }
        }
      }

      Flex* m_layout = nullptr;
      Box* m_artHost = nullptr;
      Image* m_image = nullptr;
      Glyph* m_placeholder = nullptr;
      Glyph* m_openGlyph = nullptr;
      Button* m_playButton = nullptr;
      Label* m_title = nullptr;
      Label* m_subtitle = nullptr;
      float m_artWidth = 0.0F;
      float m_artHeight = 0.0F;
      Renderer* m_renderer = nullptr;
      bool m_selectedState = false;
      bool m_hoveredState = false;
      bool m_focusedState = false;
      bool m_overlayHovered = false;
      bool m_isCurrentEntity = false;
      bool m_showOpenGlyph = true;
      bool m_isCurrentPlaying = false;
      static constexpr float kEqHostW = 40.0F;
      static constexpr float kEqHostH = 24.0F;
      static constexpr float kEqBarWidth = 6.0F;
      static constexpr std::array<float, 4> kEqBarX{0.0F, 11.0F, 22.0F, 33.0F};
      static constexpr float kEqCycleMs = 1400.0F;
      Box* m_artScrim = nullptr;
      Box* m_eqHost = nullptr;
      std::array<Box*, 4> m_eqBars{};
      std::uint32_t m_eqAnimId = 0;
      std::function<void()> m_onPlay;
    };

    // One pooled list row with the buttons a page needs. The adapter rebinds
    // the text and callbacks; the buttons read the bound track.
    class TrackRow final : public Flex {
    public:
      TrackRow() {
        setDirection(FlexDirection::Horizontal);
        setAlign(FlexAlign::Center);
        setGap(12.0F);
        setPadding(6.0F, 12.0F);
        setRadius(Style::radiusMd);

        // Queue drag-reorder grip (canonical Noctalia pattern): only
        // queue rows show it (setShowDragHandle). Callbacks forward
        // scene coordinates; the adapter owns the drag state machine.
        m_dragHandle = static_cast<Button*>(addChild(ui::button({
            .glyph = "menu-2",
            .glyphSize = 15.0F,
            .variant = ButtonVariant::Ghost,
            .tooltip = "Drag to reorder in the queue",
            .minWidth = 28.0F,
            .minHeight = 32.0F,
            .padding = 4.0F,
            .styleRadius = Style::radiusSm,
            .visible = false,
            .participatesInLayout = false,
            .onPress = [this](float localX, float localY, bool pressed) {
              float sceneX = 0.0F;
              float sceneY = 0.0F;
              Node::absolutePosition(m_dragHandle, sceneX, sceneY);
              if (m_onDragPress) {
                m_onDragPress(sceneX + localX, sceneY + localY, pressed);
              }
            },
            .onPointerMotion = [this](float localX, float localY) {
              float sceneX = 0.0F;
              float sceneY = 0.0F;
              Node::absolutePosition(m_dragHandle, sceneX, sceneY);
              if (m_onDragMotion) {
                m_onDragMotion(sceneX + localX, sceneY + localY);
              }
            },
            .configure = [](Button& button) {
              button.setTabStop(false);
              button.setCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE);
            },
        })));

        auto artHost = ui::box({
            .styleRadius = Style::radiusSm,
            .width = 36.0F,
            .height = 36.0F,
            .configure = [](Box& box) {
              box.setClipChildren(true);
              box.setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
            },
        });
        m_artHost = static_cast<Box*>(addChild(std::move(artHost)));
        auto artImage = ui::image({
            .out = &m_artImage,
            .fit = ImageFit::Cover,
            .styleRadius = Style::radiusSm,
            .visible = false,
            .participatesInLayout = false,
        });
        Image* artImageRaw = static_cast<Image*>(m_artHost->addChild(std::move(artImage)));
        artImageRaw->setFrameSize(36.0F, 36.0F);
        auto artGlyph = ui::glyph({
            .out = &m_artGlyph,
            .glyph = "music",
            .glyphSize = 18.0F,
            .color = colorSpecFromRole(ColorRole::Primary),
            .participatesInLayout = false,
        });
        Glyph* artGlyphRaw = static_cast<Glyph*>(m_artHost->addChild(std::move(artGlyph)));
        artGlyphRaw->setPosition(9.0F, 9.0F);
        // Artwork overlays (visual only, never buttons): a scrim
        // under the hover/focus Play affordance and under the
        // equalizer of the currently playing track (see
        // updateArtworkOverlay for the state rules).
        auto artScrim = ui::box({
            .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
            .styleRadius = Style::radiusSm,
            .visible = false,
            .participatesInLayout = false,
        });
        m_artScrim = static_cast<Box*>(m_artHost->addChild(std::move(artScrim)));
        m_artScrim->setFrameSize(36.0F, 36.0F);
        auto playGlyph = ui::glyph({
            .out = &m_playGlyph,
            .glyph = "player-play-filled",
            .glyphSize = 16.0F,
            .color = colorSpecFromRole(ColorRole::OnPrimary),
            .visible = false,
            .participatesInLayout = false,
        });
        Glyph* playGlyphRaw = static_cast<Glyph*>(m_artHost->addChild(std::move(playGlyph)));
        playGlyphRaw->setPosition(10.0F, 10.0F);
        auto eqHost = ui::box({
            .fill = clearColorSpec(),
            .width = kEqHostW,
            .height = kEqHostH,
            .visible = false,
            .participatesInLayout = false,
        });
        m_eqHost = static_cast<Box*>(m_artHost->addChild(std::move(eqHost)));
        m_eqHost->setPosition((36.0F - kEqHostW) * 0.5F, (36.0F - kEqHostH) * 0.5F);
        for (std::size_t i = 0; i < m_eqBars.size(); ++i) {
          auto bar = ui::box({
              .fill = colorSpecFromRole(ColorRole::Primary),
              .styleRadius = 1.0F,
              .participatesInLayout = false,
          });
          Box* barRaw = static_cast<Box*>(m_eqHost->addChild(std::move(bar)));
          m_eqBars[i] = barRaw;
          barRaw->setFrameSize(kEqBarWidth, 6.0F);
          barRaw->setPosition(kEqBarX[i], kEqHostH - 6.0F);
        }

        auto leadGlyph = ui::glyph({
            .out = &m_leadGlyph,
            .glyph = "folder",
            .glyphSize = 20.0F,
            .color = colorSpecFromRole(ColorRole::Primary),
            .visible = false,
            .participatesInLayout = false,
        });
        addChild(std::move(leadGlyph));
        // System-theme lead icon (folder rows), mutually exclusive with
        // the glyph above; falls back to the glyph when no theme icon.
        addChild(ui::image({
            .out = &m_leadImage,
            .fit = ImageFit::Contain,
            .visible = false,
            .participatesInLayout = false,
            .configure = [](Image& image) { image.setSize(20.0F, 20.0F); },
        }));

        m_index = static_cast<Label*>(addChild(ui::label({
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .minWidth = 32.0F,
            .maxLines = 1,
        })));

        auto textColumn = ui::column({
            .align = FlexAlign::Start,
            .gap = 2.0F,
            .flexGrow = 1.0F,
        });
        m_textColumn = static_cast<Flex*>(addChild(std::move(textColumn)));
        m_title = static_cast<Label*>(m_textColumn->addChild(ui::label({
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
        })));
        m_subtitle = static_cast<Label*>(m_textColumn->addChild(ui::label({
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
        })));
        // Dead-playlist-entry marker (Track::missing): shown right of
        // the title block in playlist detail rows. Hidden by default;
        // bindText resets it for pooled rows.
        m_missingGlyph = static_cast<Glyph*>(addChild(ui::glyph({
            .glyph = "alert-triangle",
            .glyphSize = 18.0F,
            .color = colorSpecFromRole(ColorRole::Error),
            .visible = false,
            .participatesInLayout = false,
        })));

        // Details-columns row (Tracks page): positional cells whose
        // content/widths follow the current column order at bind time.
        // Hidden unless setColumnsMode(true) is called by the adapter.
        auto columnsFlex = ui::row({
            .out = &m_columnsFlex,
            .align = FlexAlign::Center,
            .gap = 12.0F,
            .flexGrow = 1.0F,
            .configure = [](Flex& flex) {
              flex.setVisible(false);
              flex.setParticipatesInLayout(false);
            },
        });
        addChild(std::move(columnsFlex));
        for (Label*& cell : m_columnLabels) {
          cell = static_cast<Label*>(m_columnsFlex->addChild(ui::label({
              .fontSize = Style::fontSizeBody,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .maxLines = 1,
          })));
        }

        m_duration = static_cast<Label*>(addChild(ui::label({
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .minWidth = 44.0F,
            .maxLines = 1,
            .textAlign = TextAlign::End,
        })));

        const auto smallButton = [](const char* glyph, const char* tooltip, std::function<void()> onClick) {
          return ui::button({
              .glyph = glyph,
              .variant = ButtonVariant::Ghost,
              .tooltip = tooltip,
              .minWidth = 32.0F,
              .minHeight = 32.0F,
              .padding = 4.0F,
              .onClick = std::move(onClick),
              .configure = [](Button& button) { button.setTabStop(false); },
          });
        };
        m_playButton = static_cast<Button*>(addChild(smallButton("player-play-filled", "Play — replace the queue with this context and start playing", [this] {
          if (!m_albumHeaderUris.empty() && m_onPlayAlbum) {
            m_onPlayAlbum(m_albumHeaderUris);
            return;
          }
          if (m_isFolder) {
            if (m_onPlayFolder) {
              m_onPlayFolder(m_folderPath);
            }
            return;
          }
          if (m_isQueueRow) {
            if (m_onPlayQueuePos) {
              m_onPlayQueuePos(m_position);
            }
          } else if (!m_artistName.empty() && m_onPlayArtist) {
            m_onPlayArtist(m_artistName);
          } else if (!m_playlistName.empty() && m_onPlayPlaylist) {
            m_onPlayPlaylist(m_playlistName);
          } else if (m_onPlay) {
            m_onPlay(m_track, m_position);
          }
        })));
        // Three-dot entity menu (secondary actions); shown per bind by
        // the adapter/manual rows via setShowMenu.
        m_menuButton = static_cast<Button*>(addChild(smallButton("dots-vertical", "More actions", [this] {
          if (m_onShowMenu) {
            m_onShowMenu(this, width(), height());
          }
        })));
        // Album-header expand/collapse toggle (grouped artist page only;
        // hidden for ordinary track rows).
        m_extraButton = static_cast<Button*>(addChild(smallButton("chevron-up", "Collapse album", [this] {
          if (m_onToggleAlbum && !m_headerAlbumKey.empty()) {
            m_onToggleAlbum(m_headerAlbumKey);
          }
        })));
        m_deleteButton = static_cast<Button*>(addChild(smallButton("trash", "Remove this track from the queue", [this] {
          if (m_onDelete) {
            m_onDelete(m_position);
          }
        })));
      }

      void bindText(const std::string& indexText, const std::string& title, const std::string& subtitle,
                    const std::string& duration, const std::string& highlightQuery = {}) {
        m_title->setFontWeight(FontWeight::Normal);
        // Pooled-row reset: undo any previous binding's missing style.
        m_title->setColor(colorSpecFromRole(ColorRole::OnSurface));
        m_subtitle->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
        if (m_missingGlyph != nullptr) {
          m_missingGlyph->setVisible(false);
          m_missingGlyph->setParticipatesInLayout(false);
        }
        m_index->setText(indexText);
        if (!highlightQuery.empty()) {
          m_title->setUseMarkup(true);
          m_title->setText(highlightedMarkup(title, highlightQuery));
        } else {
          if (m_title->useMarkup()) {
            m_title->setUseMarkup(false);
          }
          m_title->setText(title);
        }
        m_subtitle->setText(subtitle);
        m_subtitle->setVisible(!subtitle.empty());
        m_duration->setText(duration);
      }

      // Dead playlist entry styling (call after bindText): error
      // colors, the dead path as subtitle, and the alert glyph.
      // bindText resets all of this for pooled rows.
      void setMissing(bool missing, const std::string& uri) {
        if (!missing) {
          return;
        }
        m_title->setColor(colorSpecFromRole(ColorRole::Error));
        m_subtitle->setColor(colorSpecFromRole(ColorRole::Error));
        if (!uri.empty()) {
          m_subtitle->setText(uri);
          m_subtitle->setVisible(true);
        }
        if (m_missingGlyph != nullptr) {
          m_missingGlyph->setVisible(true);
          m_missingGlyph->setParticipatesInLayout(true);
        }
      }

      // Details-columns mode (Tracks page): swaps the title/subtitle
      // text column for the column cells.
      void setColumnsMode(bool on) {
        m_columnsFlex->setVisible(on);
        m_columnsFlex->setParticipatesInLayout(on);
        m_textColumn->setVisible(!on);
        m_textColumn->setParticipatesInLayout(!on);
        m_duration->setVisible(!on);
        m_duration->setParticipatesInLayout(!on);
        m_index->setVisible(!on);
        m_index->setParticipatesInLayout(!on);
      }

      // Generic columns-mode binding shared by the Tracks details view
      // (bindColumns) and the Albums/Artists list views: positional
      // cells, fixed width where > 0 else flexGrow, title cell styled
      // medium/on-surface and search-highlighted.
      void bindCells(const std::vector<std::string>& texts, const std::vector<float>& widths,
                     const std::vector<bool>& rightAlign, std::optional<std::size_t> titleIndex,
                     const std::string& highlightQuery) {
        for (std::size_t i = 0; i < m_columnLabels.size(); ++i) {
          Label* label = m_columnLabels[i];
          if (label == nullptr) {
            continue;
          }
          if (i >= texts.size()) {
            // Fully leave layout: a zero-width but participating label
            // still consumes flex gaps, shrinking the flex cells and
            // shifting every later fixed column left of its header cell
            // (Albums/Artists bind fewer than the six pooled labels).
            label->setText("");
            label->setFlexGrow(0.0F);
            label->setMinWidth(0.0F);
            label->setMaxWidth(0.0F);
            label->setVisible(false);
            label->setParticipatesInLayout(false);
            continue;
          }
          label->setVisible(true);
          label->setParticipatesInLayout(true);
          const std::string& text = texts[i];
          const bool isTitle = titleIndex.has_value() && i == *titleIndex;
          if (isTitle && !highlightQuery.empty()) {
            label->setUseMarkup(true);
            label->setText(highlightedMarkup(text, highlightQuery));
          } else {
            if (label->useMarkup()) {
              label->setUseMarkup(false);
            }
            label->setText(text);
          }
          label->setFontWeight(isTitle ? FontWeight::Medium : FontWeight::Normal);
          label->setColor(colorSpecFromRole(isTitle ? ColorRole::OnSurface : ColorRole::OnSurfaceVariant));
          label->setTextAlign(i < rightAlign.size() && rightAlign[i] ? TextAlign::End : TextAlign::Start);
          const float width = i < widths.size() ? widths[i] : 0.0F;
          if (width > 0.0F) {
            label->setFlexGrow(0.0F);
            label->setMinWidth(width);
            label->setMaxWidth(width);
          } else {
            label->setFlexGrow(1.0F);
            label->setMinWidth(80.0F);
            label->setMaxWidth(std::numeric_limits<float>::max());
          }
        }
      }

      void bindColumns(const Track& track, const std::vector<TrackColumnDef>& defs, const std::string& highlightQuery) {
        std::vector<std::string> texts;
        std::vector<float> widths;
        std::vector<bool> rightAlign;
        std::optional<std::size_t> titleIndex;
        texts.reserve(defs.size());
        widths.reserve(defs.size());
        rightAlign.reserve(defs.size());
        for (std::size_t i = 0; i < defs.size(); ++i) {
          const TrackColumnDef& def = defs[i];
          std::string text;
          if (def.id == "artist") {
            text = track.displayArtist();
          } else if (def.id == "album") {
            text = track.album;
          } else if (def.id == "year") {
            const int year = parseYear(track.date);
            text = year > 0 ? std::to_string(year) : "";
          } else if (def.id == "genre") {
            text = track.genre;
          } else if (def.id == "duration") {
            text = formatTime(track.durationSeconds);
          } else {
            text = track.displayTitle();
            if (def.id == "title") {
              titleIndex = i;
            }
          }
          texts.push_back(std::move(text));
          widths.push_back(def.width);
          rightAlign.push_back(false);
        }
        bindCells(texts, widths, rightAlign, titleIndex, highlightQuery);
      }

      void bindTrack(const Track& track, int position) {
        m_track = track;
        m_position = position;
        m_artistName.clear();
        m_playlistName.clear();
        m_albumHeaderUris.clear();
        m_headerAlbumKey.clear();
        m_isFolder = false;
        m_folderPath.clear();
        m_isQueueRow = false;
        m_onDragPress = nullptr;
        m_onDragMotion = nullptr;
      }

      void bindFolder(const std::string& path) {
        m_isFolder = true;
        m_folderPath = path;
      }

      void bindArtwork(Renderer& renderer, const std::string& path) {
        if (!path.empty()) {
          if (m_artImage->sourcePath() != path) {
            m_artImage->setSourceFile(renderer, path, ImageSourceOptions{.targetSize = 96});
          }
          m_artImage->setVisible(true);
          m_artGlyph->setVisible(false);
        } else {
          if (!m_artImage->sourcePath().empty()) {
            m_artImage->clear(renderer);
          }
          m_artImage->setVisible(false);
          m_artGlyph->setVisible(true);
          m_artGlyph->measure(renderer);
          m_artGlyph->setPosition(std::round((36.0F - m_artGlyph->width()) * 0.5F),
                                  std::round((36.0F - m_artGlyph->height()) * 0.5F));
        }
      }

      void showArtwork(bool show) {
        if (m_artHost != nullptr) {
          m_artHost->setVisible(show);
          m_artHost->setParticipatesInLayout(show);
        }
      }

      void showLeadGlyph(const char* glyphName) {
        const bool show = glyphName != nullptr;
        m_leadSwapped = false;
        m_leadMode = show ? LeadMode::Glyph : LeadMode::None;
        m_leadGlyphName = show ? glyphName : "";
        if (show) {
          m_leadGlyph->setGlyph(glyphName);
        }
        m_leadGlyph->setVisible(show);
        m_leadGlyph->setParticipatesInLayout(show);
        m_leadImage->setVisible(false);
        m_leadImage->setParticipatesInLayout(false);
      }

      void showLeadIcon(Renderer& renderer, const std::string& path, const char* fallbackGlyph) {
        if (path.empty()) {
          showLeadGlyph(fallbackGlyph);
          return;
        }
        m_leadSwapped = false;
        m_leadMode = LeadMode::Icon;
        m_leadIconPath = path;
        m_leadGlyph->setVisible(false);
        m_leadGlyph->setParticipatesInLayout(false);
        if (m_leadImage->sourcePath() != path) {
          m_leadImage->setSourceFile(renderer, path, ImageSourceOptions{.targetSize = 48});
        }
        m_leadImage->setVisible(true);
        m_leadImage->setParticipatesInLayout(true);
      }

      // Artwork hover/focus glyph: play triangle (track rows) or
      // open arrow (open-activation rows), set per bind (bug #5).
      // The equalizer still outranks it (see updateArtworkOverlay).
      void setOverlayGlyph(const char* glyphName) {
        if (m_playGlyph != nullptr && glyphName != nullptr) {
          m_playGlyph->setGlyph(glyphName);
        }
      }

      // Rows without artwork (playlists, folder subfolders) swap
      // their lead glyph/icon for the open arrow on hover/focus
      // (bug #5), same 20px footprint so there is no layout shift.
      void setHoverOpenGlyph(bool on) {
        m_hoverOpenGlyph = on;
        if (!on && m_leadSwapped) {
          restoreLead();
        }
      }

      void setShowPlay(bool show) { setButtonVisible(m_playButton, show); }
      void setShowExtra(bool show) { setButtonVisible(m_extraButton, show); }
      void setShowMenu(bool show) { setButtonVisible(m_menuButton, show); }
      void setExtraCollapsed(bool collapsed) {
        if (m_extraButton != nullptr) {
          m_extraButton->setGlyph(collapsed ? "chevron-down" : "chevron-up");
          m_extraButton->setTooltip(collapsed ? "Expand album" : "Collapse album");
        }
      }
      void setQueueRow(bool queue) { m_isQueueRow = queue; }
      void setShowQueueButtons(bool show, int, int) { setButtonVisible(m_deleteButton, show); }
      void setShowDragHandle(bool show) { setButtonVisible(m_dragHandle, show); }
      void setHovered(bool hovered) { setStateColors(m_currentState, hovered, m_selectedState); }
      void setSelected(bool selected) { setStateColors(m_currentState, m_hoveredState, selected); }
      void setFocused(bool focused) {
        m_focusedState = focused;
        setStateColors(m_currentState, m_hoveredState, m_selectedState);
      }

      // Precedence: single-click selection > hover. The currently
      // playing track is deliberately NOT filled/highlighted and
      // keeps the row's own lead glyph; its artwork overlay (see
      // updateArtworkOverlay) carries the playback state instead.
      void setStateColors(bool current, bool hovered, bool selected = false) {
        m_currentState = current;
        m_hoveredState = hovered;
        m_selectedState = selected;
        if (selected) {
          setFill(colorSpecFromRole(ColorRole::PrimaryContainer));
          m_title->setColor(colorSpecFromRole(ColorRole::OnPrimaryContainer));
        } else if (hovered) {
          setFill(colorSpecFromRole(ColorRole::Hover));
          m_title->setColor(colorSpecFromRole(ColorRole::OnHover));
        } else {
          clearFill();
          m_title->setColor(colorSpecFromRole(ColorRole::OnSurface));
        }
        // Keyboard focus ring, drawn over every fill (Luciole model).
        if (m_focusedState) {
          setBorder(colorSpecFromRole(ColorRole::Secondary), Style::focusRingWidth);
        } else {
          setBorder(clearColorSpec(), 0.0F);
        }
        updateArtworkOverlay();
        updateLeadHover(hovered);
      }

      void setCurrentPlaying(bool playing) {
        m_currentPlaying = playing;
        updateArtworkOverlay();
      }

      void setAnimationManager(AnimationManager* mgr) override {
        Node::setAnimationManager(mgr);
        if (mgr == nullptr) {
          m_eqAnimId = 0; // old manager no longer drives us (Spinner pattern)
          return;
        }
        if (m_currentState && m_currentPlaying) {
          startEqualizerLoop();
        }
      }

    private:
      // Artwork overlay rules: the animated equalizer wins while
      // the current track is playing (hover/focus irrelevant); the
      // paused current track shows the same bars frozen (unless
      // hovered/focused, where the Play glyph takes over); any
      // other hovered/focused row shows the Play glyph. Everything
      // sits on a scrim over the artwork. Equalizer bars use manual
      // geometry inside a fixed-size host that does not participate
      // in layout, so animation updates only repaint (no Flex
      // re-arrange per frame).
      void updateArtworkOverlay() {
        if (m_eqHost == nullptr) {
          return;
        }
        const bool showEq = m_currentState && m_currentPlaying;
        const bool showStaticEq =
            m_currentState && !m_currentPlaying && !m_hoveredState && !m_focusedState;
        const bool showPlay = !showEq && !showStaticEq && (m_hoveredState || m_focusedState);
        m_eqHost->setVisible(showEq || showStaticEq);
        if (m_artScrim != nullptr) {
          m_artScrim->setVisible(showEq || showStaticEq || showPlay);
        }
        if (m_playGlyph != nullptr) {
          m_playGlyph->setVisible(showPlay);
        }
        if (showEq) {
          startEqualizerLoop();
        } else {
          stopEqualizerLoop();
          if (showStaticEq) {
            setEqualizerBars(0.15F); // paused: frozen bars stay
          }
        }
      }

      void updateLeadHover(bool hovered) {
        const bool wantOpen = m_hoverOpenGlyph && (hovered || m_focusedState);
        if (wantOpen && !m_leadSwapped) {
          m_leadSwapped = true;
          if (m_leadImage != nullptr) {
            m_leadImage->setVisible(false);
            m_leadImage->setParticipatesInLayout(false);
          }
          if (m_leadGlyph != nullptr) {
            m_leadGlyph->setGlyph("arrow-up-right");
            m_leadGlyph->setVisible(true);
            m_leadGlyph->setParticipatesInLayout(true);
          }
        } else if (!wantOpen && m_leadSwapped) {
          restoreLead();
        }
      }

      void restoreLead() {
        m_leadSwapped = false;
        if (m_leadMode == LeadMode::Icon) {
          if (m_leadGlyph != nullptr) {
            m_leadGlyph->setVisible(false);
            m_leadGlyph->setParticipatesInLayout(false);
          }
          if (m_leadImage != nullptr) {
            m_leadImage->setVisible(true);
            m_leadImage->setParticipatesInLayout(true);
          }
        } else if (m_leadMode == LeadMode::Glyph) {
          if (m_leadGlyph != nullptr) {
            m_leadGlyph->setGlyph(m_leadGlyphName.c_str());
            m_leadGlyph->setVisible(true);
            m_leadGlyph->setParticipatesInLayout(true);
          }
        } else if (m_leadGlyph != nullptr) {
          m_leadGlyph->setVisible(false);
          m_leadGlyph->setParticipatesInLayout(false);
        }
      }

      void startEqualizerLoop() {
        if (m_eqAnimId != 0 || animationManager() == nullptr) {
          return;
        }
        if (!MotionService::instance().enabled()) {
          setEqualizerBars(0.15F);
          return;
        }
        m_eqAnimId = animationManager()->animate(
            0.0F, 1.0F, kEqCycleMs, Easing::Linear,
            [this](float phase) { setEqualizerBars(phase); },
            [this] {
              m_eqAnimId = 0;
              if (m_currentState && m_currentPlaying) {
                startEqualizerLoop();
              }
            },
            this);
      }

      void stopEqualizerLoop() {
        if (m_eqAnimId != 0 && animationManager() != nullptr) {
          animationManager()->cancel(m_eqAnimId);
        }
        m_eqAnimId = 0;
      }

      void setEqualizerBars(float phase) {
        static constexpr std::array<float, 4> kFreq{2.0F, 3.0F, 4.0F, 3.0F};
        static constexpr std::array<float, 4> kPhase{0.0F, 1.3F, 2.1F, 4.0F};
        constexpr float kTwoPi = 6.283185307179586F;
        for (std::size_t i = 0; i < m_eqBars.size(); ++i) {
          Box* bar = m_eqBars[i];
          if (bar == nullptr) {
            continue;
          }
          const float wave = 0.5F + 0.5F * std::sin(phase * kTwoPi * kFreq[i] + kPhase[i]);
          const float shaped = std::pow(wave, 1.5F);
          const float h = 3.0F + (kEqHostH - 5.0F) * shaped;
          bar->setFrameSize(kEqBarWidth, h);
          bar->setPosition(kEqBarX[i], kEqHostH - h);
          bar->markPaintDirty();
        }
      }

      static constexpr float kEqHostW = 20.0F;
      static constexpr float kEqHostH = 16.0F;
      static constexpr float kEqBarWidth = 3.0F;
      static constexpr std::array<float, 4> kEqBarX{0.0F, 5.0F, 10.0F, 15.0F};
      static constexpr float kEqCycleMs = 1400.0F;
      Box* m_artScrim = nullptr;
      Glyph* m_playGlyph = nullptr;
      Box* m_eqHost = nullptr;
      std::array<Box*, 4> m_eqBars{};
      bool m_currentPlaying = false;
      std::uint32_t m_eqAnimId = 0;

    public:

      void setTitleBold(bool bold) { m_title->setFontWeight(bold ? FontWeight::Bold : FontWeight::Normal); }

      std::function<void(const Track&, int)> m_onPlay;
      std::function<void(const std::string&)> m_onPlayArtist;
      std::function<void(const std::string&)> m_onPlayPlaylist;
      std::function<void(Node*, float, float)> m_onShowMenu;
      std::string m_playlistName;
      std::function<void(const std::vector<std::string>&)> m_onPlayAlbum;
      std::function<void(const std::string&)> m_onToggleAlbum;
      std::vector<std::string> m_albumHeaderUris;
      std::string m_headerAlbumKey;
      std::string m_artistName;
      std::function<void(int)> m_onPlayQueuePos;
      std::function<void(float, float, bool)> m_onDragPress;
      std::function<void(float, float)> m_onDragMotion;
      std::function<void(const std::string&)> m_onPlayFolder;
      std::function<void(int)> m_onDelete;
      std::function<void(int, int)> m_onMove;

    private:
      static void setButtonVisible(Button* button, bool visible) {
        if (button != nullptr) {
          button->setVisible(visible);
          button->setParticipatesInLayout(visible);
        }
      }

      Box* m_artHost = nullptr;
      Image* m_artImage = nullptr;
      Glyph* m_artGlyph = nullptr;
      Glyph* m_leadGlyph = nullptr;
      Image* m_leadImage = nullptr;
      enum class LeadMode : std::uint8_t { None, Glyph, Icon };
      LeadMode m_leadMode = LeadMode::None;
      std::string m_leadGlyphName;
      std::string m_leadIconPath;
      bool m_hoverOpenGlyph = false;
      bool m_leadSwapped = false;
      Label* m_index = nullptr;
      Flex* m_textColumn = nullptr;
      Flex* m_columnsFlex = nullptr;
      std::array<Label*, 6> m_columnLabels{};
      Label* m_title = nullptr;
      Label* m_subtitle = nullptr;
      Glyph* m_missingGlyph = nullptr;
      Label* m_duration = nullptr;
      Button* m_playButton = nullptr;
      Button* m_dragHandle = nullptr;
      Button* m_menuButton = nullptr;
      Button* m_extraButton = nullptr;
      Button* m_deleteButton = nullptr;
      Track m_track;
      int m_position = -1;
      bool m_isFolder = false;
      bool m_currentState = false;
      bool m_hoveredState = false;
      bool m_selectedState = false;
      bool m_focusedState = false;
      bool m_isQueueRow = false;
      std::string m_folderPath;
    };

  } // namespace

  namespace {

    // Hover tooltip on the virtual slot hosting `item` (bug #5
    // discoverability): slots are pooled, so adapters set this on
    // every bind. Buttons inside the item keep their own tooltips
    // (they become the hovered area instead).
    void setSlotTooltip(Node& item, const std::string& text) {
      Node* parent = item.parent();
      if (parent == nullptr) {
        return;
      }
      if (auto* slot = dynamic_cast<InputArea*>(parent); slot != nullptr) {
        slot->setTooltip(text);
      }
    }

  } // namespace

  // -- AlbumGridAdapter -------------------------------------------------------

  std::size_t AlbumGridAdapter::itemCount() const {
    return visibleAlbums != nullptr ? visibleAlbums->size() : 0;
  }

  std::unique_ptr<Node> AlbumGridAdapter::createTile() { return std::make_unique<AlbumTile>(); }

  void AlbumGridAdapter::bindTile(Node& tile, std::size_t index, bool selected, bool hovered) {
    if (visibleAlbums == nullptr || index >= visibleAlbums->size()) {
      return;
    }
    auto& albumTile = static_cast<AlbumTile&>(tile);
    albumTile.setCellSize(albumTile.width(), albumTile.height());
    const Album& album = *(*visibleAlbums)[index];
    std::string artPath;
    if (artPathFor) {
      artPath = artPathFor(album);
    }
    if (artPath.empty() && onNeedsArtwork) {
      onNeedsArtwork(album);
    }
    albumTile.setOnPlayAlbum(onPlayAlbum);
    bool isCurrentAlbum = false;
    if (!currentTrackUri.empty()) {
      for (const Track& track : album.tracks) {
        if (track.uri == currentTrackUri) {
          isCurrentAlbum = true;
          break;
        }
      }
    }
    boundTiles[index] = &tile;
    setSlotTooltip(tile, "Double-click to open the album");
    const bool tileSelected = selected || (contextSelectedIndex && *contextSelectedIndex == index);
    albumTile.bind(album, artPath, renderer, tileSelected, hovered, isCurrentAlbum, isCurrentAlbum && currentIsPlaying,
                   focusRingVisible && focusIndex && *focusIndex == index);
  }

  void AlbumGridAdapter::onActivate(std::size_t index) { activateIndex(index, true); }

  void AlbumGridAdapter::activateIndex(std::size_t index, bool gated) {
    if (visibleAlbums == nullptr || index >= visibleAlbums->size()) {
      return;
    }
    if (gated && activationGate && !activationGate("album:" + (*visibleAlbums)[index]->key)) {
      return;
    }
    if (onActivateAlbum) {
      onActivateAlbum(index);
    }
  }

  namespace {

    // Rect (cell-local) of the tile's hover Play button: 32px button inset
    // 8px from the artwork's bottom-right (artwork inset 8px in the cell,
    // kTileOverhead below it).
    bool inTilePlayButton(float x, float y, float cellW, float cellH) {
      return x >= cellW - 48.0F && x < cellW - 16.0F && y >= cellH - kTileOverhead - 32.0F &&
          y < cellH - kTileOverhead;
    }

  } // namespace

  bool AlbumGridAdapter::isCurrentAlbumPlayingAt(std::size_t index) const {
    if (!currentIsPlaying || currentTrackUri.empty() || visibleAlbums == nullptr ||
        index >= visibleAlbums->size()) {
      return false;
    }
    for (const Track& track : (*visibleAlbums)[index]->tracks) {
      if (track.uri == currentTrackUri) {
        return true;
      }
    }
    return false;
  }

  bool AlbumGridAdapter::overlayHitTest(std::size_t index, float cellLocalX, float cellLocalY, float cellWidth,
                                        float cellHeight) const {
    // While the album is playing, its tile shows the state-only
    // equalizer instead of the Play/Pause button: no overlay press.
    return index < (visibleAlbums != nullptr ? visibleAlbums->size() : 0) && !isCurrentAlbumPlayingAt(index) &&
        inTilePlayButton(cellLocalX, cellLocalY, cellWidth, cellHeight);
  }

  void AlbumGridAdapter::applyOverlayHover(Node& tile, bool hovered) {
    static_cast<AlbumTile&>(tile).setPlayButtonOverlayHovered(hovered);
  }

  bool AlbumGridAdapter::onPointerPress(std::size_t index, float cellLocalX, float cellLocalY, float cellWidth,
                                        float cellHeight) {
    if (visibleAlbums == nullptr || index >= visibleAlbums->size()) {
      return false;
    }
    if (!inTilePlayButton(cellLocalX, cellLocalY, cellWidth, cellHeight) || !onPlayAlbum ||
        isCurrentAlbumPlayingAt(index)) {
      // Body press: capture it; activation is decided on release.
      pressedIndex = index;
      return true;
    }
    const Album& album = *(*visibleAlbums)[index];
    std::vector<std::string> uris;
    uris.reserve(album.tracks.size());
    bool isCurrentAlbum = false;
    for (const Track& track : album.tracks) {
      uris.push_back(track.uri);
      if (!currentTrackUri.empty() && track.uri == currentTrackUri) {
        isCurrentAlbum = true;
      }
    }
    onPlayAlbum(uris, isCurrentAlbum, isCurrentAlbum && currentIsPlaying);
    return true;
  }

  VirtualGridAdapter::PointerReleaseResult AlbumGridAdapter::onPointerRelease(std::optional<std::size_t> index) {
    const auto pressed = pressedIndex;
    pressedIndex.reset();
    if (pressed && index && *index == *pressed) {
      return {.rebind = false, .activateIndex = index};
    }
    return {};
  }

  bool AlbumGridAdapter::onPointerDrag(std::optional<std::size_t>, float, float, float, float) {
    // Only reported past the drag threshold: this press is a drag, not a click.
    pressedIndex.reset();
    return false;
  }

  void AlbumGridAdapter::onPointerCancel() { pressedIndex.reset(); }

  void AlbumGridAdapter::onSecondaryActivate(std::size_t index, float anchorX, float anchorY) {
    if (visibleAlbums == nullptr || index >= visibleAlbums->size() || !onShowAlbumMenu) {
      return;
    }
    const auto it = boundTiles.find(index);
    if (it == boundTiles.end()) {
      return;
    }
    Node* tileNode = it->second;
    if (contextSelectedTile != nullptr && contextSelectedTile != tileNode) {
      static_cast<AlbumTile*>(contextSelectedTile)->setMenuSelected(false);
    }
    contextSelectedIndex = index;
    contextSelectedTile = tileNode;
    static_cast<AlbumTile*>(tileNode)->setMenuSelected(true);
    float tileX = 0.0F;
    float tileY = 0.0F;
    Node::absolutePosition(tileNode, tileX, tileY);
    onShowAlbumMenu((*visibleAlbums)[index], tileNode, anchorX - tileX, anchorY - tileY);
  }

  void AlbumGridAdapter::releaseTile(Node& tile, Renderer&) {
    for (auto it = boundTiles.begin(); it != boundTiles.end();) {
      if (it->second == &tile) {
        it = boundTiles.erase(it);
      } else {
        ++it;
      }
    }
    if (contextSelectedTile == &tile) {
      contextSelectedTile = nullptr;
    }
  }

  void AlbumGridAdapter::destroyTile(Node& tile) {
    for (auto it = boundTiles.begin(); it != boundTiles.end();) {
      if (it->second == &tile) {
        it = boundTiles.erase(it);
      } else {
        ++it;
      }
    }
    if (contextSelectedTile == &tile) {
      contextSelectedTile = nullptr;
    }
  }

  // -- EntityGridAdapter ------------------------------------------------------

  std::size_t EntityGridAdapter::itemCount() const {
    switch (mode) {
    case EntityGridMode::Artists:
      return artists != nullptr ? artists->size() : 0;
    case EntityGridMode::Playlists:
      return playlists != nullptr ? playlists->size() : 0;
    case EntityGridMode::Folders:
      return folder != nullptr ? folder->subfolders.size() + folder->tracks.size() : 0;
    }
    return 0;
  }

  std::unique_ptr<Node> EntityGridAdapter::createTile() { return std::make_unique<EntityTile>(); }

  void EntityGridAdapter::bindTile(Node& tileNode, std::size_t index, bool selected, bool hovered) {
    auto& tile = static_cast<EntityTile&>(tileNode);
    tile.setCellSize(tile.width(), tile.height());
    boundTiles[index] = &tileNode;
    const bool tileSelected = selected || (contextSelectedIndex && *contextSelectedIndex == index);
    const bool isCurrent = isCurrentEntityAt(index);
    tile.setShowOpenGlyph(!(mode == EntityGridMode::Folders && folder != nullptr &&
                            index >= folder->subfolders.size()));

    const auto bindTrackArtwork = [&](const Track& track) {
      std::string artPath;
      if (artPathForTrack) {
        artPath = artPathForTrack(track);
      }
      if (artPath.empty() && onNeedsArtworkForTrack) {
        onNeedsArtworkForTrack(track);
      }
      return artPath;
    };

    setSlotTooltip(tileNode, mode == EntityGridMode::Artists        ? "Double-click to open the artist page"
                               : mode == EntityGridMode::Playlists ? "Double-click to open the playlist"
                               : (folder != nullptr && index < folder->subfolders.size())
                                   ? "Double-click to open the folder"
                                   : "Double-click to play from this folder (replaces the queue)");

    switch (mode) {
    case EntityGridMode::Artists: {
      if (artists == nullptr || index >= artists->size()) {
        return;
      }
      const auto& artist = (*artists)[index];
      std::string artPath;
      if (artPathForArtist) {
        artPath = artPathForArtist(artist.name);
      }
      if (artPath.empty() && onNeedsArtistArtwork) {
        onNeedsArtistArtwork(artist.name);
      }
      tile.setOnPlay([this, name = artist.name] {
        if (onPlayArtist) {
          onPlayArtist(name);
        }
      });
      tile.bind(artist.name, std::format("{} albums · {} tracks", artist.albumCount, artist.trackCount), artPath,
                "microphone", renderer, tileSelected, hovered, highlightQuery, "Play this artist", focusRingVisible && focusIndex && *focusIndex == index,
                {}, isCurrent, isCurrent && currentIsPlaying);
      break;
    }
    case EntityGridMode::Playlists: {
      if (playlists == nullptr || index >= playlists->size()) {
        return;
      }
      const std::string& name = (*playlists)[index].name;
      tile.setOnPlay([this, name] {
        if (onPlayPlaylist) {
          onPlayPlaylist(name);
        }
      });
      tile.bind(name, "", "", "playlist", renderer, tileSelected, hovered, highlightQuery, "Play this playlist", focusRingVisible && focusIndex && *focusIndex == index,
                {}, isCurrent, isCurrent && currentIsPlaying);
      break;
    }
    case EntityGridMode::Folders: {
      if (folder == nullptr) {
        return;
      }
      if (index < folder->subfolders.size()) {
        const std::string& path = folder->subfolders[index];
        const std::size_t count =
            folderTrackCounts != nullptr && index < folderTrackCounts->size() ? (*folderTrackCounts)[index] : 0;
        tile.setOnPlay([this, path] {
          if (onPlayFolder) {
            onPlayFolder(path);
          }
        });
        tile.bind(folderDisplayName(path), count > 0 ? std::format("{} tracks", count) : "", "", "folder", renderer,
                  tileSelected, hovered, highlightQuery, "Play this folder", focusRingVisible && focusIndex && *focusIndex == index,
                  iconPathFor ? iconPathFor("folder", 256) : std::string{}, isCurrent, isCurrent && currentIsPlaying);
      } else {
        const std::size_t trackIndex = index - folder->subfolders.size();
        if (trackIndex >= folder->tracks.size()) {
          return;
        }
        const Track& track = folder->tracks[trackIndex];
        tile.setOnPlay([this, track, trackIndex] {
          if (onPlayTrack) {
            onPlayTrack(track, static_cast<int>(trackIndex));
          }
        });
        tile.bind(track.displayTitle(), joinParts({track.displayArtist(), track.album}), bindTrackArtwork(track),
                  "music", renderer, tileSelected, hovered, highlightQuery, "Play this track", focusRingVisible && focusIndex && *focusIndex == index,
                  {}, isCurrent, isCurrent && currentIsPlaying);
      }
      break;
    }
    }
  }

  void EntityGridAdapter::onActivate(std::size_t index) { activateIndex(index, true); }

  void EntityGridAdapter::activateIndex(std::size_t index, bool gated) {
    const auto allowed = [&](const std::string& key) {
      return !gated || !activationGate || activationGate(key);
    };
    switch (mode) {
    case EntityGridMode::Artists:
      if (artists != nullptr && index < artists->size() && onOpenArtist &&
          allowed("artist:" + (*artists)[index].name)) {
        onOpenArtist((*artists)[index].name);
      }
      break;
    case EntityGridMode::Playlists:
      if (playlists != nullptr && index < playlists->size() && onOpenPlaylist &&
          allowed("playlist:" + (*playlists)[index].name)) {
        onOpenPlaylist((*playlists)[index].name);
      }
      break;
    case EntityGridMode::Folders:
      // Folder tiles open their folder on double click; track tiles
      // play their track (in folder context) on double click.
      if (folder != nullptr && index < folder->subfolders.size() && onOpenFolder &&
          allowed("folder:" + folder->subfolders[index])) {
        onOpenFolder(folder->subfolders[index]);
      } else if (folder != nullptr && index >= folder->subfolders.size()) {
        const std::size_t trackIndex = index - folder->subfolders.size();
        if (trackIndex < folder->tracks.size() && onPlayTrack &&
            allowed("track:" + folder->tracks[trackIndex].uri)) {
          onPlayTrack(folder->tracks[trackIndex], static_cast<int>(trackIndex));
        }
      }
      break;
    }
  }

  bool EntityGridAdapter::isCurrentEntityAt(std::size_t index) const {
    if (!hasCurrentTrack) {
      return false;
    }
    switch (mode) {
    case EntityGridMode::Artists:
      return artists != nullptr && index < artists->size() &&
          trackCreditsArtist(currentTrack, (*artists)[index].name);
    case EntityGridMode::Playlists:
      return false; // contents not loaded per tile
    case EntityGridMode::Folders: {
      if (folder == nullptr) {
        return false;
      }
      if (index < folder->subfolders.size()) {
        const std::string& path = folder->subfolders[index];
        const std::string dir = folderPathOfUri(currentTrack.uri);
        return dir == path || dir.starts_with(path + "/");
      }
      const std::size_t trackIndex = index - folder->subfolders.size();
      return trackIndex < folder->tracks.size() && folder->tracks[trackIndex].uri == currentTrack.uri;
    }
    }
    return false;
  }

  bool EntityGridAdapter::overlayHitTest(std::size_t index, float cellLocalX, float cellLocalY, float cellWidth,
                                         float cellHeight) const {
    // While the entity is playing, its tile shows the state-only
    // equalizer instead of the hover Play button: no overlay press.
    return index < itemCount() && !(isCurrentEntityAt(index) && currentIsPlaying) &&
        inTilePlayButton(cellLocalX, cellLocalY, cellWidth, cellHeight);
  }

  void EntityGridAdapter::applyOverlayHover(Node& tile, bool hovered) {
    static_cast<EntityTile&>(tile).setPlayButtonOverlayHovered(hovered);
  }

  bool EntityGridAdapter::onPointerPress(std::size_t index, float cellLocalX, float cellLocalY, float cellWidth,
                                         float cellHeight) {
    if (!inTilePlayButton(cellLocalX, cellLocalY, cellWidth, cellHeight) ||
        (isCurrentEntityAt(index) && currentIsPlaying)) {
      // Body press: capture it; activation is decided on release.
      pressedIndex = index;
      return true;
    }
    switch (mode) {
    case EntityGridMode::Artists:
      if (artists != nullptr && index < artists->size() && onPlayArtist) {
        onPlayArtist((*artists)[index].name);
        return true;
      }
      break;
    case EntityGridMode::Playlists:
      if (playlists != nullptr && index < playlists->size() && onPlayPlaylist) {
        onPlayPlaylist((*playlists)[index].name);
        return true;
      }
      break;
    case EntityGridMode::Folders:
      if (folder != nullptr) {
        if (index < folder->subfolders.size()) {
          if (onPlayFolder) {
            onPlayFolder(folder->subfolders[index]);
            return true;
          }
        } else {
          const std::size_t trackIndex = index - folder->subfolders.size();
          if (trackIndex < folder->tracks.size() && onPlayTrack) {
            onPlayTrack(folder->tracks[trackIndex], static_cast<int>(trackIndex));
            return true;
          }
        }
      }
      break;
    }
    return false;
  }

  VirtualGridAdapter::PointerReleaseResult EntityGridAdapter::onPointerRelease(std::optional<std::size_t> index) {
    const auto pressed = pressedIndex;
    pressedIndex.reset();
    if (pressed && index && *index == *pressed) {
      return {.rebind = false, .activateIndex = index};
    }
    return {};
  }

  bool EntityGridAdapter::onPointerDrag(std::optional<std::size_t>, float, float, float, float) {
    pressedIndex.reset();
    return false;
  }

  void EntityGridAdapter::onPointerCancel() { pressedIndex.reset(); }

  void EntityGridAdapter::onSecondaryActivate(std::size_t index, float anchorX, float anchorY) {
    const auto it = boundTiles.find(index);
    if (it == boundTiles.end()) {
      return;
    }
    Node* tileNode = it->second;
    float tileX = 0.0F;
    float tileY = 0.0F;
    Node::absolutePosition(tileNode, tileX, tileY);
    const float offX = anchorX - tileX;
    const float offY = anchorY - tileY;
    const auto selectTile = [this, tileNode, index] {
      if (contextSelectedTile != nullptr && contextSelectedTile != tileNode) {
        static_cast<EntityTile*>(contextSelectedTile)->setMenuSelected(false);
      }
      contextSelectedIndex = index;
      contextSelectedTile = tileNode;
      static_cast<EntityTile*>(tileNode)->setMenuSelected(true);
    };
    switch (mode) {
    case EntityGridMode::Artists:
      if (artists != nullptr && index < artists->size() && onShowArtistMenu) {
        selectTile();
        onShowArtistMenu((*artists)[index].name, tileNode, offX, offY);
      }
      break;
    case EntityGridMode::Playlists:
      if (playlists != nullptr && index < playlists->size() && onShowPlaylistMenu) {
        selectTile();
        onShowPlaylistMenu((*playlists)[index].name, tileNode, offX, offY);
      }
      break;
    case EntityGridMode::Folders:
      if (folder != nullptr && index < folder->subfolders.size() && onShowFolderMenu) {
        selectTile();
        onShowFolderMenu(folder->subfolders[index], tileNode, offX, offY);
      } else if (folder != nullptr && onShowTrackMenu) {
        const std::size_t trackIndex = index - folder->subfolders.size();
        if (trackIndex < folder->tracks.size()) {
          selectTile();
          onShowTrackMenu(folder->tracks[trackIndex], -1, tileNode, offX, offY);
        }
      }
      break;
    }
  }

  void EntityGridAdapter::releaseTile(Node& tile, Renderer&) {
    for (auto it = boundTiles.begin(); it != boundTiles.end();) {
      if (it->second == &tile) {
        it = boundTiles.erase(it);
      } else {
        ++it;
      }
    }
    if (contextSelectedTile == &tile) {
      contextSelectedTile = nullptr;
    }
  }

  void EntityGridAdapter::destroyTile(Node& tile) {
    for (auto it = boundTiles.begin(); it != boundTiles.end();) {
      if (it->second == &tile) {
        it = boundTiles.erase(it);
      } else {
        ++it;
      }
    }
    if (contextSelectedTile == &tile) {
      contextSelectedTile = nullptr;
    }
  }

  // -- TrackListAdapter -------------------------------------------------------

  std::string TrackListAdapter::keyForIndex(std::size_t index) const {
    switch (mode) {
    case TrackListMode::Artists:
      if (artists != nullptr && index < artists->size()) {
        return "artist:" + (*artists)[index].name;
      }
      break;
    case TrackListMode::Playlists:
      if (playlists != nullptr && index < playlists->size()) {
        return "playlist:" + (*playlists)[index].name;
      }
      break;
    case TrackListMode::Queue:
      if (tracks != nullptr && index < tracks->size()) {
        const Track& track = (*tracks)[index];
        return "queuepos:" + std::to_string(track.pos >= 0 ? track.pos : static_cast<int>(index));
      }
      break;
    case TrackListMode::AlbumsList:
      if (albums != nullptr && index < albums->size()) {
        return "album:" + (*albums)[index]->key;
      }
      break;
    case TrackListMode::ArtistGrouped:
      if (artistItems != nullptr && index < artistItems->size()) {
        const auto& item = (*artistItems)[index];
        if (item.isHeader && item.album != nullptr) {
          return "album:" + item.album->key;
        }
        return "track:" + item.track.uri;
      }
      break;
    case TrackListMode::Folders:
      if (folder != nullptr) {
        if (index < folder->subfolders.size()) {
          return "folder:" + folder->subfolders[index];
        }
        const std::size_t trackIndex = index - folder->subfolders.size();
        if (trackIndex < folder->tracks.size()) {
          return "track:" + folder->tracks[trackIndex].uri;
        }
      }
      break;
    default:
      if (tracks != nullptr && index < tracks->size()) {
        return "track:" + (*tracks)[index].uri;
      }
      break;
    }
    return {};
  }

  std::size_t TrackListAdapter::itemCount() const {
    switch (mode) {
    case TrackListMode::Artists:
      return artists != nullptr ? artists->size() : 0;
    case TrackListMode::Playlists:
      return playlists != nullptr ? playlists->size() : 0;
    case TrackListMode::Folders:
      return folder != nullptr ? folder->subfolders.size() + folder->tracks.size() : 0;
    case TrackListMode::ArtistGrouped:
      return artistItems != nullptr ? artistItems->size() : 0;
    case TrackListMode::AlbumsList:
      return albums != nullptr ? albums->size() : 0;
    default:
      return tracks != nullptr ? tracks->size() : 0;
    }
  }

  std::uint64_t TrackListAdapter::itemKey(std::size_t index) const {
    return static_cast<std::uint64_t>(index + 1);
  }

  // Every mode activates on row click (play / open artist, playlist or
  // folder). Without this the VirtualListView disables its slots and the
  // dispatcher never delivers clicks to onActivate.
  bool TrackListAdapter::itemInteractive(std::size_t) const { return true; }

  float TrackListAdapter::measureItem(Renderer&, std::size_t index, float) {
    if (mode == TrackListMode::ArtistGrouped && artistItems != nullptr && index < artistItems->size() &&
        (*artistItems)[index].isHeader) {
      return 80.0F;
    }
    return kRowHeight;
  }

  std::unique_ptr<Node> TrackListAdapter::createItem() { return std::make_unique<TrackRow>(); }

  void TrackListAdapter::bindItem(Renderer& renderer, Node& item, std::size_t index, float, bool hovered) {
    auto& row = static_cast<TrackRow&>(item);
    for (auto it = boundRows.begin(); it != boundRows.end();) {
      if (it->second == &item) {
        it = boundRows.erase(it);
      } else {
        ++it;
      }
    }
    boundRows[index] = &item;
    if (contextSelectedRow == &item) {
      contextSelectedRow = nullptr;
    }
    row.m_onPlay = onPlayTrack;
    row.m_onPlayArtist = onPlayArtist;
    row.m_onPlayPlaylist = onPlayPlaylist;
    row.m_onPlayAlbum = onPlayAlbumUris;
    row.m_onToggleAlbum = onToggleAlbum;
    row.m_onPlayQueuePos = onPlayQueuePos;
    row.m_onPlayFolder = onPlayFolder;
    row.m_onDelete = onDeleteQueuePos;
    row.m_onMove = onMoveQueuePos;
    row.setShowQueueButtons(false, -1, 0);
    row.setShowPlay(false);
    row.setShowExtra(false);
    row.setShowMenu(false);
    row.m_onShowMenu = nullptr;
    row.bindTrack(Track{}, -1);
    row.setColumnsMode(false);
    row.setFocused(false);
    row.setShowDragHandle(false);
    row.setOpacity(1.0F);
    // Pooled-row reset: ArtistGrouped track rows re-indent below.
    row.setPadding(6.0F, 12.0F);
    row.setOverlayGlyph("player-play-filled");
    row.setHoverOpenGlyph(false);
    // Slot tooltip reset (bug #5): set per-mode below.
    setSlotTooltip(item, "");
    if (mode != selectedMode) {
      selectedMode = mode;
      selectedKey.clear();
    }

    const auto bindTrackArtwork = [&](const Track& track) {
      std::string artPath;
      if (artPathForTrack) {
        artPath = artPathForTrack(track);
      }
      if (artPath.empty() && onNeedsArtworkForTrack) {
        onNeedsArtworkForTrack(track);
      }
      row.bindArtwork(renderer, artPath);
    };

    bool current = false;
    // Hover tooltip naming the double-click action (bug #5).
    std::string rowTooltip;
    switch (mode) {
    case TrackListMode::Artists: {
      if (artists == nullptr || index >= artists->size()) {
        return;
      }
      const auto& artist = (*artists)[index];
      row.m_artistName = artist.name;
      rowTooltip = "Double-click to open the artist page";
      row.setOverlayGlyph("arrow-up-right");
      current = hasCurrentTrack && trackCreditsArtist(currentTrack, artist.name);
      row.setShowPlay(!(current && currentIsPlaying));
      row.setShowMenu(true);
      row.m_onShowMenu = [this, name = artist.name](Node* anchor, float offX, float offY) {
        if (onShowArtistMenu) {
          onShowArtistMenu(name, anchor, offX, offY);
        }
      };
      row.setColumnsMode(true);
      row.bindCells({artist.name, std::to_string(artist.albumCount), std::to_string(artist.trackCount)},
                    {kArtistListColumns[0].width, kArtistListColumns[1].width, kArtistListColumns[2].width},
                    {kArtistListColumns[0].rightAlign, kArtistListColumns[1].rightAlign,
                     kArtistListColumns[2].rightAlign},
                    0, highlightQuery);
      std::string artPath;
      if (artPathForArtist) {
        artPath = artPathForArtist(artist.name);
      }
      if (artPath.empty() && onNeedsArtistArtwork) {
        onNeedsArtistArtwork(artist.name);
      }
      row.bindArtwork(renderer, artPath);
      row.showArtwork(true);
      row.showLeadGlyph(nullptr);
      break;
    }
    case TrackListMode::Playlists: {
      if (playlists == nullptr || index >= playlists->size()) {
        return;
      }
      row.m_playlistName = (*playlists)[index].name;
      rowTooltip = "Double-click to open the playlist";
      row.setHoverOpenGlyph(true);
      row.setShowPlay(true);
      row.setShowMenu(true);
      row.m_onShowMenu = [this, name = (*playlists)[index].name](Node* anchor, float offX, float offY) {
        if (onShowPlaylistMenu) {
          onShowPlaylistMenu(name, anchor, offX, offY);
        }
      };
      const std::string countText =
          (*playlists)[index].trackCount >= 0 ? std::to_string((*playlists)[index].trackCount) : std::string{};
      std::string modifiedText;
      if (!(*playlists)[index].lastModified.empty()) {
        modifiedText = (*playlists)[index].lastModified;
        for (char& c : modifiedText) {
          if (c == 'T') {
            c = ' ';
          }
        }
        if (!modifiedText.empty() && modifiedText.back() == 'Z') {
          modifiedText.pop_back();
        }
      }
      row.setColumnsMode(true);
      row.bindCells({(*playlists)[index].name, countText, modifiedText},
                    {kPlaylistListColumns[0].width, kPlaylistListColumns[1].width, kPlaylistListColumns[2].width},
                    {kPlaylistListColumns[0].rightAlign, kPlaylistListColumns[1].rightAlign,
                     kPlaylistListColumns[2].rightAlign},
                    0, highlightQuery);
      row.showArtwork(false);
      row.showLeadGlyph("playlist");
      break;
    }
    case TrackListMode::Queue: {
      if (tracks == nullptr || index >= tracks->size()) {
        return;
      }
      const auto& track = (*tracks)[index];
      // Real queue position (filtered copies keep it in Track::pos);
      // play/delete/menu actions must use it, not the list index.
      const int queuePos = track.pos >= 0 ? track.pos : static_cast<int>(index);
      row.bindTrack(track, queuePos);
      row.setQueueRow(true);
      row.bindText(std::to_string(queuePos + 1), track.displayTitle(),
                   joinParts({track.displayArtist(), track.album}), formatTime(track.durationSeconds), highlightQuery);
      row.showLeadGlyph(nullptr);
      row.showArtwork(true);
      bindTrackArtwork(track);
      // Queue rows carry no Play or trash buttons: activation is
      // double-click/Enter (artwork Play glyph is hover/focus-only
      // affordance), removal lives in the three-dot menu.
      row.setShowPlay(false);
      row.setShowMenu(true);
      row.m_onShowMenu = [this, track, queuePos](Node* anchor, float offX, float offY) {
        if (onShowTrackMenu) {
          onShowTrackMenu(track, queuePos, anchor, offX, offY);
        }
      };
      rowTooltip = "Double-click to play";
      row.setShowQueueButtons(false, queuePos, static_cast<int>(tracks->size()));
      row.setShowDragHandle(!queueFiltered);
      if (!queueFiltered) {
        Node* rowNode = &item;
        row.m_onDragPress = [this, index, rowNode](float sceneX, float sceneY, bool pressed) {
          onQueueDragPress(index, rowNode, sceneX, sceneY, pressed);
        };
        row.m_onDragMotion = [this, index](float sceneX, float sceneY) { onQueueDragMotion(index, sceneX, sceneY); };
      }
      current = queuePos == currentQueuePos;
      break;
    }
    case TrackListMode::AlbumsList: {
      if (albums == nullptr || index >= albums->size()) {
        return;
      }
      const Album* album = (*albums)[index];
      rowTooltip = "Double-click to open the album";
      row.setOverlayGlyph("arrow-up-right");
      row.m_albumHeaderUris.reserve(album->tracks.size());
      for (const Track& track : album->tracks) {
        row.m_albumHeaderUris.push_back(track.uri);
      }
      if (hasCurrentTrack) {
        for (const Track& track : album->tracks) {
          if (track.uri == currentTrack.uri) {
            current = true;
            break;
          }
        }
      }
      row.setShowPlay(!(current && currentIsPlaying));
      row.setShowMenu(true);
      row.m_onShowMenu = [this, album](Node* anchor, float offX, float offY) {
        if (onShowAlbumMenu) {
          onShowAlbumMenu(album, anchor, offX, offY);
        }
      };
      row.setColumnsMode(true);
      row.bindCells(
          {album->title, album->artist, album->year > 0 ? std::to_string(album->year) : std::string{},
           std::to_string(album->tracks.size())},
          {kAlbumListColumns[0].width, kAlbumListColumns[1].width, kAlbumListColumns[2].width,
           kAlbumListColumns[3].width},
          {kAlbumListColumns[0].rightAlign, kAlbumListColumns[1].rightAlign, kAlbumListColumns[2].rightAlign,
           kAlbumListColumns[3].rightAlign},
          0, highlightQuery);
      row.showLeadGlyph(nullptr);
      row.showArtwork(true);
      if (!album->tracks.empty()) {
        bindTrackArtwork(album->tracks.front());
      }
      break;
    }
    case TrackListMode::ArtistGrouped: {
      if (artistItems == nullptr || index >= artistItems->size()) {
        return;
      }
      const auto& item = (*artistItems)[index];
      if (item.isHeader && item.album != nullptr) {
        if (hasCurrentTrack) {
          for (const Track& track : item.album->tracks) {
            if (track.uri == currentTrack.uri) {
              current = true;
              break;
            }
          }
        }
        rowTooltip = "Double-click to open the album";
      row.setOverlayGlyph("arrow-up-right");
        row.m_albumHeaderUris = item.albumUris;
        row.m_headerAlbumKey = item.album->key;
        row.setExtraCollapsed(item.collapsed);
        row.setShowExtra(true);
        row.bindText("",
                     item.album->title,
                     joinParts({item.album->year > 0 ? std::to_string(item.album->year) : std::string{},
                                std::format("{} Song{}", item.albumUris.size(),
                                            item.albumUris.size() == 1 ? "" : "s")}),
                     "",
                     highlightQuery);
        row.setTitleBold(true);
        row.setShowMenu(true);
        row.m_onShowMenu = [this, album = item.album](Node* anchor, float offX, float offY) {
          if (onShowAlbumMenu) {
            onShowAlbumMenu(album, anchor, offX, offY);
          }
        };
        row.showLeadGlyph(nullptr);
        row.showArtwork(true);
        bindTrackArtwork(item.track);
        row.setShowPlay(!(current && currentIsPlaying));
      } else {
        current = hasCurrentTrack && item.track.uri == currentTrack.uri;
        row.bindTrack(item.track, static_cast<int>(index));
        // Indented under the album header row (grouped artist page).
        row.setPadding(6.0F, 12.0F, 6.0F, 48.0F);
        rowTooltip = "Double-click to play from here (replaces the queue)";
        row.setShowMenu(true);
        row.m_onShowMenu = [this, track = item.track](Node* anchor, float offX, float offY) {
          if (onShowTrackMenu) {
            onShowTrackMenu(track, -1, anchor, offX, offY);
          }
        };
        const std::string indexText = item.track.trackNumber > 0 ? std::to_string(item.track.trackNumber) : "";
        row.bindText(indexText,
                     item.track.displayTitle(),
                     joinParts({item.track.displayArtist(), item.track.album}),
                     formatTime(item.track.durationSeconds),
                     highlightQuery);
        row.showLeadGlyph(nullptr);
        row.showArtwork(true);
        bindTrackArtwork(item.track);
        row.setShowPlay(false);
      }
      break;
    }
    default: {
      if (tracks == nullptr || index >= tracks->size()) {
        return;
      }
      const auto& track = (*tracks)[index];
      current = hasCurrentTrack && track.uri == currentTrack.uri;
      row.bindTrack(track, static_cast<int>(index));
      rowTooltip = mode == TrackListMode::PlaylistTracks
                       ? "Double-click to play the playlist from here (replaces the queue)"
                       : "Double-click to play from here (replaces the queue)";
      if (mode == TrackListMode::Tracks && trackColumns != nullptr) {
        row.setColumnsMode(true);
        row.bindColumns(track, *trackColumns, highlightQuery);
      } else {
        const std::string indexText =
            mode == TrackListMode::AlbumTracks && track.trackNumber > 0 ? std::to_string(track.trackNumber) : "";
        row.bindText(indexText, track.displayTitle(), joinParts({track.displayArtist(), track.album}),
                     formatTime(track.durationSeconds), highlightQuery);
      }
      if (mode == TrackListMode::PlaylistTracks) {
        row.setMissing(track.missing, track.uri);
      }
      row.showLeadGlyph(nullptr);
      row.showArtwork(true);
      bindTrackArtwork(track);
      row.setShowPlay(false);
      row.setShowMenu(true);
      if (mode == TrackListMode::PlaylistTracks && !queueFiltered) {
        Node* rowNode = &item;
        row.setShowDragHandle(true);
        row.m_onDragPress = [this, index, rowNode](float sceneX, float sceneY, bool pressed) {
          onQueueDragPress(index, rowNode, sceneX, sceneY, pressed);
        };
        row.m_onDragMotion = [this, index](float sceneX, float sceneY) { onQueueDragMotion(index, sceneX, sceneY); };
      }
      // Playlist detail passes the index within the playlist (for
      // "Remove from playlist"); other modes pass -1 here. The
      // right-click path computes the same in onSecondaryActivate.
      const int menuPos = mode == TrackListMode::PlaylistTracks
                              ? (track.pos >= 0 ? track.pos : static_cast<int>(index))
                              : -1;
      row.m_onShowMenu = [this, track, menuPos](Node* anchor, float offX, float offY) {
        if (onShowTrackMenu) {
          onShowTrackMenu(track, menuPos, anchor, offX, offY);
        }
      };
      break;
    }
    case TrackListMode::Folders: {
      if (folder == nullptr) {
        return;
      }
      if (index < folder->subfolders.size()) {
        const std::string& path = folder->subfolders[index];
        if (hasCurrentTrack) {
          const std::string dir = folderPathOfUri(currentTrack.uri);
          current = dir == path || dir.starts_with(path + "/");
        }
        rowTooltip = "Double-click to open the folder";
        row.setHoverOpenGlyph(true);
        row.bindFolder(path);
        const std::size_t count =
            folderTrackCounts != nullptr && index < folderTrackCounts->size() ? (*folderTrackCounts)[index] : 0;
        row.bindText("", folderDisplayName(path), count > 0 ? std::format("{} tracks", count) : "", "", highlightQuery);
        row.showArtwork(false);
        if (iconPathFor) {
          row.showLeadIcon(renderer, iconPathFor("folder", 48), "folder");
        } else {
          row.showLeadGlyph("folder");
        }
        row.setShowMenu(true);
        row.m_onShowMenu = [this, path](Node* anchor, float offX, float offY) {
          if (onShowFolderMenu) {
            onShowFolderMenu(path, anchor, offX, offY);
          }
        };
        row.setShowPlay(true);
      } else {
        const std::size_t trackIndex = index - folder->subfolders.size();
        if (trackIndex >= folder->tracks.size()) {
          return;
        }
        const auto& track = folder->tracks[trackIndex];
        current = hasCurrentTrack && track.uri == currentTrack.uri;
        rowTooltip = "Double-click to play from this folder (replaces the queue)";
        row.bindTrack(track, static_cast<int>(trackIndex));
        row.bindText("", track.displayTitle(), joinParts({track.displayArtist(), track.album}),
                     formatTime(track.durationSeconds), highlightQuery);
        row.showLeadGlyph(nullptr);
        row.showArtwork(true);
        bindTrackArtwork(track);
        row.setShowPlay(false);
        row.setShowMenu(true);
        row.m_onShowMenu = [this, track](Node* anchor, float offX, float offY) {
          if (onShowTrackMenu) {
            onShowTrackMenu(track, -1, anchor, offX, offY);
          }
        };
      }
      break;
    }
    }
    if (!rowTooltip.empty()) {
      setSlotTooltip(item, rowTooltip);
    }
    const std::string rowKey = keyForIndex(index);
    row.setFocused(focusRingVisible && focusIndex && *focusIndex == index);
    row.setCurrentPlaying(currentIsPlaying);
    row.setStateColors(current, hovered, !selectedKey.empty() && selectedKey == rowKey);
    if (queueDrag.active && queueDrag.insertionIndex && index == *queueDrag.insertionIndex) {
      updateQueueDropIndicator(&item, false);
    }
  }

  void TrackListAdapter::onActivate(std::size_t index) { activateIndex(index, true); }

  void TrackListAdapter::activateIndex(std::size_t index, bool gated) {
    // Luciole file-view model: a single click only selects the row
    // (highlight follows selectedKey in bindItem); a double click on
    // the same entity activates it — opens albums/artists/playlists/
    // folders, plays tracks in the current page's context. Explicit
    // Play buttons inside rows are not gated.
    const std::string key = keyForIndex(index);
    if (!key.empty()) {
      selectedKey = key;
    }
    const auto allowed = [this, &key, gated] { return key.empty() || !gated || !activationGate || activationGate(key); };
    switch (mode) {
    case TrackListMode::Artists:
      if (artists != nullptr && index < artists->size() && onOpenArtist && allowed()) {
        onOpenArtist((*artists)[index].name);
      }
      break;
    case TrackListMode::Playlists:
      if (playlists != nullptr && index < playlists->size() && onOpenPlaylist && allowed()) {
        onOpenPlaylist((*playlists)[index].name);
      }
      break;
    case TrackListMode::Queue:
      if (tracks != nullptr && index < tracks->size() && onPlayQueuePos && allowed()) {
        const Track& track = (*tracks)[index];
        onPlayQueuePos(track.pos >= 0 ? track.pos : static_cast<int>(index));
      }
      break;
    case TrackListMode::AlbumsList:
      if (albums != nullptr && index < albums->size() && onOpenAlbum && allowed()) {
        onOpenAlbum((*albums)[index]->key, false);
      }
      break;
    case TrackListMode::ArtistGrouped:
      if (artistItems != nullptr && index < artistItems->size()) {
        const auto& item = (*artistItems)[index];
        if (item.isHeader && item.album != nullptr) {
          if (onOpenAlbum && allowed()) {
            onOpenAlbum(item.album->key, true);
          }
        } else if (onPlayTrack && allowed()) {
          onPlayTrack(item.track, static_cast<int>(index));
        }
      }
      break;
    case TrackListMode::Folders:
      if (folder != nullptr) {
        if (index < folder->subfolders.size()) {
          if (onOpenFolder && allowed()) {
            onOpenFolder(folder->subfolders[index]);
          }
        } else {
          const std::size_t trackIndex = index - folder->subfolders.size();
          if (trackIndex < folder->tracks.size() && onPlayTrack && allowed()) {
            onPlayTrack(folder->tracks[trackIndex], static_cast<int>(trackIndex));
          }
        }
      }
      break;
    default:
      // Tracks / AlbumTracks / PlaylistTracks: double-click plays the
      // track in this page's context (see playTrackInContext).
      if (tracks != nullptr && index < tracks->size() && onPlayTrack && allowed()) {
        // Filtered playlist copies carry the real index in pos.
        const Track& track = (*tracks)[index];
        onPlayTrack(track, track.pos >= 0 ? track.pos : static_cast<int>(index));
      }
      break;
    }
  }

  void TrackListAdapter::onSecondaryActivate(std::size_t index, float anchorX, float anchorY) {
    // Right-click: select the row (Luciole model), then open its menu
    // anchored at the click point.
    const std::string key = keyForIndex(index);
    if (key.empty()) {
      return;
    }
    selectedKey = key;
    const auto it = boundRows.find(index);
    if (it == boundRows.end()) {
      return;
    }
    Node* rowNode = it->second;
    auto& row = static_cast<TrackRow&>(*rowNode);
    if (contextSelectedRow != nullptr && contextSelectedRow != rowNode) {
      static_cast<TrackRow*>(contextSelectedRow)->setSelected(false);
    }
    contextSelectedRow = rowNode;
    row.setSelected(true);
    float rowX = 0.0F;
    float rowY = 0.0F;
    Node::absolutePosition(rowNode, rowX, rowY);
    const float offX = anchorX - rowX;
    const float offY = anchorY - rowY;
    switch (mode) {
    case TrackListMode::Artists:
      if (artists != nullptr && index < artists->size() && onShowArtistMenu) {
        onShowArtistMenu((*artists)[index].name, rowNode, offX, offY);
      }
      break;
    case TrackListMode::Playlists:
      if (playlists != nullptr && index < playlists->size() && onShowPlaylistMenu) {
        onShowPlaylistMenu((*playlists)[index].name, rowNode, offX, offY);
      }
      break;
    case TrackListMode::AlbumsList:
      if (albums != nullptr && index < albums->size() && onShowAlbumMenu) {
        onShowAlbumMenu((*albums)[index], rowNode, offX, offY);
      }
      break;
    case TrackListMode::ArtistGrouped:
      if (artistItems != nullptr && index < artistItems->size()) {
        const auto& item = (*artistItems)[index];
        if (item.isHeader && item.album != nullptr && onShowAlbumMenu) {
          onShowAlbumMenu(item.album, rowNode, offX, offY);
        } else if (!item.isHeader && onShowTrackMenu) {
          onShowTrackMenu(item.track, -1, rowNode, offX, offY);
        }
      }
      break;
    case TrackListMode::Folders:
      if (folder != nullptr) {
        if (index < folder->subfolders.size()) {
          if (onShowFolderMenu) {
            onShowFolderMenu(folder->subfolders[index], rowNode, offX, offY);
          }
        } else {
          const std::size_t trackIndex = index - folder->subfolders.size();
          if (trackIndex < folder->tracks.size() && onShowTrackMenu) {
            onShowTrackMenu(folder->tracks[trackIndex], -1, rowNode, offX, offY);
          }
        }
      }
      break;
    default:
      if (tracks != nullptr && index < tracks->size() && onShowTrackMenu) {
        const Track& track = (*tracks)[index];
        // Queue mode passes the real queue position; playlist-detail
        // mode passes the index within the playlist (listplaylistinfo
        // songs carry no Pos) so the track menu can offer
        // "Remove from playlist" at the right position.
        const int queuePos = mode == TrackListMode::Queue
                                 ? (track.pos >= 0 ? track.pos : static_cast<int>(index))
                                 : mode == TrackListMode::PlaylistTracks
                                     ? (track.pos >= 0 ? track.pos : static_cast<int>(index))
                                     : -1;
        onShowTrackMenu(track, queuePos, rowNode, offX, offY);
      }
      break;
    }
  }

  void TrackListAdapter::onQueueDragPress(std::size_t index, Node* rowNode, float sceneX, float sceneY, bool pressed) {
    if (queueFiltered) {
      return; // filtered indices are not queue positions; no dragging
    }
    if (pressed) {
      queueDrag = QueueDragState{};
      queueDrag.active = true;
      queueDrag.fromIndex = index;
      queueDrag.startSceneX = sceneX;
      queueDrag.startSceneY = sceneY;
      queueDrag.dragRowNode = rowNode;
      return;
    }
    if (!queueDrag.active) {
      return;
    }
    const QueueDragState drag = queueDrag;
    queueDrag = QueueDragState{};
    if (drag.dragRowNode != nullptr) {
      drag.dragRowNode->setOpacity(1.0F);
    }
    hideQueueDropIndicator();
    if (!drag.moved || !drag.insertionIndex) {
      return;
    }
    std::size_t insertion = *drag.insertionIndex;
    if (insertion > drag.fromIndex) {
      --insertion; // moveListItem semantics -> MPD move target index
    }
    if (insertion == drag.fromIndex) {
      return;
    }
    if (mode == TrackListMode::PlaylistTracks) {
      // Unfiltered only (grip hidden while filtered), so adapter
      // indexes are real playlist indexes.
      if (onMovePlaylistTrack) {
        onMovePlaylistTrack(static_cast<int>(drag.fromIndex), static_cast<int>(insertion));
      }
      return;
    }
    if (onMoveQueuePos) {
      onMoveQueuePos(static_cast<int>(drag.fromIndex), static_cast<int>(insertion));
    }
  }

  void TrackListAdapter::onQueueDragMotion(std::size_t index, float sceneX, float sceneY) {
    QueueDragState& drag = queueDrag;
    if (!drag.active || drag.fromIndex != index) {
      return;
    }
    if (!drag.moved) {
      if (std::hypot(sceneX - drag.startSceneX, sceneY - drag.startSceneY) < 8.0F) {
        return;
      }
      drag.moved = true;
      if (drag.dragRowNode != nullptr) {
        drag.dragRowNode->setOpacity(0.72F);
      }
    }
    // Insertion index from the midpoints of currently bound rows.
    std::vector<std::size_t> keys;
    keys.reserve(boundRows.size());
    for (const auto& [idx, node] : boundRows) {
      (void)node;
      keys.push_back(idx);
    }
    std::sort(keys.begin(), keys.end());
    std::optional<std::size_t> insertion;
    std::size_t lastBound = drag.fromIndex;
    for (const std::size_t idx : keys) {
      Node* node = boundRows[idx];
      lastBound = idx;
      float ignoredX = 0.0F;
      float itemY = 0.0F;
      Node::absolutePosition(node, ignoredX, itemY);
      if (sceneY < itemY + node->height() * 0.5F) {
        insertion = idx;
        break;
      }
    }
    if (!insertion) {
      insertion = lastBound + 1;
    }
    // Auto-scroll while holding near the viewport edges.
    if (listView != nullptr) {
      float viewX = 0.0F;
      float viewY = 0.0F;
      Node::absolutePosition(listView, viewX, viewY);
      constexpr float kEdge = 48.0F;
      if (sceneY < viewY + kEdge) {
        listView->scrollView().scrollBy(-6.0F);
      } else if (sceneY > viewY + listView->height() - kEdge) {
        listView->scrollView().scrollBy(6.0F);
      }
    }
    const bool valid = *insertion != drag.fromIndex && *insertion != drag.fromIndex + 1;
    drag.insertionIndex = valid ? insertion : std::nullopt;
    if (drag.insertionIndex) {
      Node* targetNode = nullptr;
      bool pastEnd = false;
      if (boundRows.contains(*drag.insertionIndex)) {
        targetNode = boundRows[*drag.insertionIndex];
      } else {
        targetNode = boundRows[lastBound];
        pastEnd = true;
      }
      updateQueueDropIndicator(targetNode, pastEnd);
    } else {
      hideQueueDropIndicator();
    }
  }

  void TrackListAdapter::updateQueueDropIndicator(Node* targetNode, bool pastEnd) {
    if (queueDropIndicator == nullptr || queueDropContainer == nullptr || targetNode == nullptr) {
      return;
    }
    float containerX = 0.0F;
    float containerY = 0.0F;
    float targetX = 0.0F;
    float targetY = 0.0F;
    Node::absolutePosition(queueDropContainer, containerX, containerY);
    Node::absolutePosition(targetNode, targetX, targetY);
    constexpr float kGapHalf = 2.0F; // list itemGap (4) / 2, as in lib list_drag at scale 1
    const float y =
        pastEnd ? (targetY + targetNode->height() + kGapHalf - containerY) : (targetY - kGapHalf - containerY);
    queueDropIndicator->setPosition(Style::spaceXs, y);
    queueDropIndicator->setFrameSize(std::max(1.0F, queueDropContainer->width() - 2.0F * Style::spaceXs), 3.0F);
    queueDropIndicator->setVisible(true);
  }

  void TrackListAdapter::hideQueueDropIndicator() {
    if (queueDropIndicator != nullptr) {
      queueDropIndicator->setVisible(false);
    }
  }

  // -- Scene construction -----------------------------------------------------

  namespace {

    std::unique_ptr<Flex> pageHeader(const std::string& title, const std::string& subtitle) {
      auto header = ui::row({
          .align = FlexAlign::Center,
          .gap = 12.0F,
      });
      auto texts = ui::column({
          .align = FlexAlign::Start,
          .gap = 2.0F,
          .flexGrow = 1.0F,
      });
      texts->addChild(ui::label({
          .text = title,
          .fontSize = Style::fontSizeHeader,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
      }));
      if (!subtitle.empty()) {
        texts->addChild(ui::label({
            .text = subtitle,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 1,
        }));
      }
      header->addChild(std::move(texts));
      return header;
    }

    std::unique_ptr<Button> ghostButton(const char* glyph, std::string text, const char* tooltip,
                                        std::function<void()> onClick) {
      return ui::button({
          .text = std::move(text),
          .glyph = glyph,
          .variant = ButtonVariant::Ghost,
          .tooltip = tooltip,
          .minHeight = Style::controlHeightSm,
          .styleRadius = Style::radiusMd,
          .onClick = std::move(onClick),
          .configure = [](Button& button) { button.setTabStop(false); },
      });
    }

  } // namespace

  void Application::registerSettingsRow(Node* node, int card, int page, const std::string& text) {
    std::string lowered = text;
    for (char& c : lowered) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    m_settingsSearchRows.push_back({node, card, page, std::move(lowered)});
  }

  void Application::applySettingsSearch() {
    const auto show = [](Node* node, bool shown) {
      if (node != nullptr) {
        node->setVisible(shown);
        node->setParticipatesInLayout(shown);
      }
    };
    updateSettingsTitle();
    std::string query = m_settingsQuery;
    for (char& c : query) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (query.empty()) {
      for (std::size_t i = 0; i < m_settingsPages.size(); ++i) {
        show(m_settingsPages[i], static_cast<int>(i) == m_settingsSection);
      }
      for (Flex* heading : m_settingsHeadings) {
        show(heading, false);
      }
      for (const auto& card : m_settingsCards) {
        show(card.node, true);
      }
      for (const auto& row : m_settingsSearchRows) {
        show(row.node, true);
      }
      show(m_settingsNoResults, false);
      for (std::size_t i = 0; i < m_settingsNavButtons.size(); ++i) {
        if (m_settingsNavButtons[i] != nullptr) {
          m_settingsNavButtons[i]->setSelected(static_cast<int>(i) == m_settingsSection);
        }
      }
      return;
    }
    std::vector<char> cardShown(m_settingsCards.size(), 0);
    std::vector<char> pageShown(m_settingsPages.size(), 0);
    for (const auto& row : m_settingsSearchRows) {
      const bool hit = row.text.find(query) != std::string::npos;
      show(row.node, hit);
      if (hit) {
        if (row.card >= 0 && row.card < static_cast<int>(cardShown.size())) {
          cardShown[static_cast<std::size_t>(row.card)] = 1;
        }
        if (row.page >= 0 && row.page < static_cast<int>(pageShown.size())) {
          pageShown[static_cast<std::size_t>(row.page)] = 1;
        }
      }
    }
    bool anyShown = false;
    for (std::size_t i = 0; i < m_settingsCards.size(); ++i) {
      show(m_settingsCards[i].node, cardShown[i] != 0);
      anyShown = anyShown || cardShown[i] != 0;
    }
    for (std::size_t i = 0; i < m_settingsPages.size(); ++i) {
      show(m_settingsPages[i], pageShown[i] != 0);
    }
    for (std::size_t i = 0; i < m_settingsHeadings.size(); ++i) {
      show(m_settingsHeadings[i], i < pageShown.size() && pageShown[i] != 0);
    }
    if (m_settingsNoResults != nullptr) {
      if (!anyShown) {
        m_settingsNoResults->setText(std::format("No results for \"{}\".", m_settingsQuery));
      }
      show(m_settingsNoResults, !anyShown);
    }
    for (Button* button : m_settingsNavButtons) {
      if (button != nullptr) {
        button->setSelected(false);
      }
    }
  }

  void Application::clearSettingsSearch() {
    m_settingsQuery.clear();
    if (m_settingsSearchInput != nullptr) {
      m_settingsSearchInput->setValue("");
    }
  }

  void Application::updateSettingsTitle() {
    if (m_settingsTitle == nullptr) {
      return;
    }
    if (!m_settingsQuery.empty()) {
      m_settingsTitle->setText("Settings - Search results");
      return;
    }
    static constexpr const char* kSectionNames[] = {"Source", "Appearance", "Keybindings",
                                                    "Network", "Sidebar", "About"};
    const int index = std::clamp(m_settingsSection, 0, static_cast<int>(std::size(kSectionNames)) - 1);
    const std::string title = std::format("Settings - {}", kSectionNames[index]);
    static constexpr Logger kTitleLog("settings");
    kTitleLog.debug("settings title -> {}", title);
    m_settingsTitle->setText(title);
  }

  void Application::onSettingsResetClicked() {
    if (m_settingsResetButton == nullptr) {
      return;
    }
    if (!m_settingsResetArmed) {
      m_settingsResetArmed = true;
      m_settingsResetButton->setText("Click again to confirm");
      m_settingsResetButton->setVariant(ButtonVariant::Destructive);
      return;
    }
    disarmSettingsReset();
    resetAppearanceSettings();
  }

  void Application::disarmSettingsReset() {
    if (!m_settingsResetArmed) {
      return;
    }
    m_settingsResetArmed = false;
    if (m_settingsResetButton != nullptr) {
      m_settingsResetButton->setText("Reset All Settings");
      m_settingsResetButton->setVariant(ButtonVariant::Default);
    }
  }

  void Application::selectSettingsSection(int index) {
    if (index < 0 || index >= static_cast<int>(m_settingsPages.size())) {
      return;
    }
    m_settingsSection = index;
    disarmSettingsReset();
    clearSettingsSearch();
    applySettingsSearch();
    if (m_settingsBodyScroll != nullptr) {
      m_settingsBodyScroll->requestScrollToOffset(0.0F);
    }
    if (m_surface != nullptr) {
      m_surface->requestLayout();
    }
  }

  void Application::buildScene(std::uint32_t width, std::uint32_t height) {
    // The tooltip popup lives in the outgoing scene; drop it (hover
    // state is reset by setSceneRoot below and re-arms on next motion).
    dismissTooltipPopup();
    hideOutputsPopup();
    hideEntityMenu();
    // Detach the persistent playback bar from the outgoing scene so
    // it survives this rebuild untouched (no re-measure, no shift).
    if (m_playbackBarNode != nullptr && m_playbackBarNode->parent() != nullptr) {
      m_playbackBarWidget = m_playbackBarNode->parent()->removeChild(m_playbackBarNode);
      m_playbackBarNode = nullptr;
    }
    const bool reuseBar = m_playbackBarWidget != nullptr;
    m_statusLabel = nullptr;
    m_errorLabel = nullptr;
    m_statsLabel = nullptr;
    m_sourceButton = nullptr;
    if (!reuseBar) {
      m_nowTitle = nullptr;
      m_barArtistButton = nullptr;
      m_barAlbumButton = nullptr;
      m_barSeparatorLabel = nullptr;
      m_timeLabel = nullptr;
      m_durationLabel = nullptr;
      m_playPauseButton = nullptr;
      m_shuffleButton = nullptr;
      m_repeatButton = nullptr;
      m_consumeButton = nullptr;
      m_queueButton = nullptr;
      m_lyricsButton = nullptr;
      m_outputsButton = nullptr;
      m_progressBar = nullptr;
      m_nowArtwork = nullptr;
      m_artButton = nullptr;
      m_barArtKey.clear();
      m_barArtPath.clear();
    }
    m_albumGrid = nullptr;
    m_entityGrid = nullptr;
    m_listView = nullptr;
    m_millerListViews.fill(nullptr);
    m_searchCountLabel = nullptr;
    m_searchInput = nullptr;
    m_searchIconButton = nullptr;
    m_searchSpacer = nullptr;
    m_activeSearchQuery = nullptr;
    m_globalSearchInput = nullptr;
    m_searchResultsBox = nullptr;
    m_setupHostInput = nullptr;
    m_setupPortInput = nullptr;
    m_setupPasswordInput = nullptr;
    m_obLocalInput = nullptr;
    m_obMpdHostInput = nullptr;
    m_obMpdPortInput = nullptr;
    m_obMpdPasswordInput = nullptr;
    m_promptInput = nullptr;
    m_npArtwork = nullptr;
    // Lyric line buttons belong to the outgoing scene: drop the raw
    // pointers before anything can rebuild without recreating them
    // (e.g. track changed to one without lyrics while on the Lyrics
    // page — syncPlaybackBar would dereference freed buttons).
    m_lyricButtons.clear();
    m_lyricTimes.clear();
    m_lyricsScrollView = nullptr;
    m_npArtPlaceholder = nullptr;
    m_npArtKey.clear();
    m_npArtPath.clear();
    m_npUri.clear();
    m_background = nullptr;
    m_mainColumn = nullptr;
    m_sidebarNode = nullptr;
    m_sidebarHandle = nullptr;
    m_sidebarDragging = false;
    m_searchFieldFocused = false;

    if (m_albumAdapter != nullptr) {
      m_albumAdapter->visibleAlbums = &m_visibleAlbums;
      m_albumAdapter->renderer = m_renderer;
      m_albumAdapter->contextSelectedIndex.reset();
      m_albumAdapter->contextSelectedTile = nullptr;
      m_albumAdapter->pressedIndex.reset();
    }
    if (m_entityGridAdapter != nullptr) {
      m_entityGridAdapter->renderer = m_renderer;
      m_entityGridAdapter->contextSelectedIndex.reset();
      m_entityGridAdapter->contextSelectedTile = nullptr;
      m_entityGridAdapter->pressedIndex.reset();
    }
    if (m_listAdapter != nullptr) {
      m_listAdapter->contextSelectedRow = nullptr;
      m_listAdapter->boundRows.clear();
      m_listAdapter->queueDropIndicator = nullptr;
      m_listAdapter->queueDropContainer = nullptr;
    }

    const auto w = static_cast<float>(width);
    const auto h = static_cast<float>(height);

    m_inputDispatcher.setSceneRoot(nullptr);
    auto root = ui::node({});
    root->setSize(w, h);
    root->setAnimationManager(&m_animations);
    m_sceneRoot = std::move(root);
    m_sceneRoot->setPopupContext(&m_selectDropdown);

    auto background = ui::box({
        .width = w,
        .height = h,
        .configure = [](Box& box) {
          box.setRadius(0.0F);
          box.setFill(colorSpecFromRole(ColorRole::Surface));
          box.setBorder(clearColor(), 0.0F);
          box.setPosition(0.0F, 0.0F);
        },
    });
    m_background = m_sceneRoot->addChild(std::move(background));

    auto main = ui::column({
        .out = &m_mainColumn,
        .align = FlexAlign::Stretch,
        .width = w,
        .height = h,
    });

    // In-app titlebar with window controls, shown only when the
    // compositor is not providing server-side decorations (e.g.
    // GNOME/mutter refuses SSD): mirrors Luciole — the Appearance
    // toggle forces client-side mode, otherwise SSD wins when offered.
    if (m_surface != nullptr && !m_surface->serverDecorated() && !m_surface->fullscreen()) {
      auto titlebar = ui::row({
          .align = FlexAlign::Center,
          .gap = Style::spaceSm,
          .paddingV = Style::spaceXs,
          .paddingH = 12.0F,
          .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
      });
      Flex* titlebarRaw = titlebar.get();
      titlebarRaw->addChild(ui::glyph({
          .glyph = "music",
          .glyphSize = 18.0F,
          .color = colorSpecFromRole(ColorRole::Primary),
      }));
      titlebarRaw->addChild(ui::label({
          .text = "Sirinia",
          .fontSize = Style::fontSizeBody,
          .fontWeight = FontWeight::Medium,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .flexGrow = 1.0F,
      }));
      const auto windowButton = [this](const char* glyph, const char* tooltip,
                                       void (ToplevelSurface::*action)()) {
        return ui::button({
            .glyph = glyph,
            .glyphSize = Style::baseGlyphSize,
            .controlHeight = Style::controlHeightSm,
            .variant = ButtonVariant::Ghost,
            .tooltip = tooltip,
            .onClick = [this, action] {
              if (m_surface != nullptr) {
                (m_surface.get()->*action)();
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        });
      };
      titlebarRaw->addChild(windowButton("minus", "Minimize window", &ToplevelSurface::minimize));
      titlebarRaw->addChild(windowButton("square", "Maximize/restore window", &ToplevelSurface::toggleMaximized));
      titlebarRaw->addChild(windowButton("x", "Close window", &ToplevelSurface::close));
      main->addChild(std::move(titlebar));
      main->addChild(ui::separator({.orientation = SeparatorOrientation::HorizontalRule}));
    }

    // Body: sidebar + content.
    auto body = ui::row({
        .align = FlexAlign::Stretch,
        .flexGrow = 1.0F,
    });

    // Sidebar: a single icon-only rail (see build below). NavDefs and
    // helpers are shared by the rail; width persists, handle on right.
    struct NavDef {
      const char* glyph;
      const char* label;
      const char* hint;
      Page page;
    };
    const NavDef navDefs[] = {
        {"album", "Albums", "Browse your music library by album", Page::Albums},
        {"microphone", "Artists", "Browse your music library by artist", Page::Artists},
        {"music", "Tracks", "Browse all tracks in your library", Page::Tracks},
        {"folder", "Folders", "Browse the music folders on the server", Page::Folders},
        {"playlist", "Playlists", "Browse playlists stored on the server", Page::Playlists},
        // Settings is not a tab: its single button lives at the rail
        // bottom below Refresh (see below).
    };
    const auto navSelected = [this](Page defPage) {
      // Queue and Now Playing are toggle views over the current
      // section: highlight the section underneath while open.
      const Page effectivePage = (m_page == Page::Queue || m_page == Page::NowPlaying || m_page == Page::Lyrics)
          ? m_pageBeforeOverlay
          : m_page;
      return (defPage == Page::Settings && m_settingsDialogOpen) || (defPage == effectivePage) ||
          (defPage == Page::Albums && effectivePage == Page::AlbumDetail && !m_albumOpenedFromArtist) ||
          (defPage == Page::Artists &&
           (effectivePage == Page::ArtistDetail ||
            (effectivePage == Page::AlbumDetail && m_albumOpenedFromArtist))) ||
          (defPage == Page::Playlists && effectivePage == Page::PlaylistDetail);
    };
    const auto addSidebarHandle = [this](Flex* parent, float sidebarWidth) {
      auto handle = ui::inputArea({
          .cursorShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE,
          // Rect hit shape is essential: the default circle would make a
          // tall thin handle hittable only near its vertical center.
          .hitShape = InputArea::HitShape::Rect,
          .tooltip = "Drag to resize sidebar",
          .x = sidebarWidth - 5.0F,
          .y = 0.0F,
          .width = 10.0F,
          .height = 10.0F,
          .zIndex = 10,
          .participatesInLayout = false,
          .onMotion = [this](const InputArea::PointerData& data) {
            // Motion events carry only local coords (sceneX/pressed are
            // unset there), so gate on the area's own pressed state —
            // like Slider does — and reconstruct the scene X.
            if (m_sidebarHandle != nullptr && m_sidebarHandle->pressed()) {
              float sceneX = 0.0F;
              float sceneY = 0.0F;
              Node::mapToScene(m_sidebarHandle, data.localX, data.localY, sceneX, sceneY);
              sidebarHandleMoved(sceneX);
            }
          },
          .onPress = [this](const InputArea::PointerData& data) { sidebarHandlePressed(data.sceneX); },
          .onClick = [this](const InputArea::PointerData&) { m_sidebarDragging = false; },
          .configure = [](InputArea& area) { area.setTabStop(false); },
      });
      m_sidebarHandle = static_cast<InputArea*>(parent->addChild(std::move(handle)));
    };

    // The sidebar is a single icon-only rail (drag its right edge to
    // resize between 48px and 160px; width persists).
    {
      auto rail = ui::column({
          .out = &m_sidebarNode,
          .align = FlexAlign::Center,
          .gap = 10.0F,
          .padding = 8.0F,
          .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
          .minWidth = 48.0F,
          .maxWidth = 160.0F,
          .width = m_sidebarWidth,
      });
      const auto configured = configuredSources();
      if (configured.size() > 1) {
        const std::string sourceTooltip =
            m_playbackKind == m_browseKind
                ? std::format("Browsing source: {}. Click to switch source.", sourceName(m_browseKind))
                : std::format("Browsing source: {} · Playing: {}. Click to switch the browsing source.",
                              sourceName(m_browseKind), sourceName(m_playbackKind));
        const std::string mpdIconPath =
            m_browseKind == BackendKind::Mpd ? std::string(themeIconPath("mpd", 48)) : std::string{};
        auto sourceButton = ui::button({
            .out = &m_sourceButton,
            .glyphSize = 19.0F,
            .variant = ButtonVariant::Ghost,
            .tooltip = sourceTooltip,
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .styleRadius = Style::radiusMd,
            .onClick = [this] {
              if (m_sourceButton != nullptr) {
                showSourceMenu(m_sourceButton, m_sourceButton->width(), 0.0F);
              }
            },
            .configure = [](Button& button) {
              button.setTabStop(false);
              button.setClipChildren(true);
            },
        });
        if (mpdIconPath.empty()) {
          sourceButton->setGlyph(sourceGlyph(m_browseKind));
        }
        Button* sourceButtonRaw = static_cast<Button*>(rail->addChild(std::move(sourceButton)));
        if (!mpdIconPath.empty() && m_renderer != nullptr) {
          // Plain image child (untinted, keeps the icon's colors);
          // setGlyphImageSource would render it as a solid tinted mask.
          auto img = ui::image({.fit = ImageFit::Cover, .participatesInLayout = false});
          Image* imgRaw = static_cast<Image*>(sourceButtonRaw->addChild(std::move(img)));
          imgRaw->setSourceFile(*m_renderer, mpdIconPath, ImageSourceOptions{.targetSize = 96});
          imgRaw->setFrameSize(24.0F, 24.0F);
          imgRaw->setPosition(6.0F, 6.0F);
        }
      } else {
        // Single configured source: passive indicator of that source
        // (no button, selector cannot be opened).
        const BackendKind shownKind = configured.size() == 1 ? configured.front() : m_browseKind;
        const std::string mpdIconPath =
            shownKind == BackendKind::Mpd ? std::string(themeIconPath("mpd", 48)) : std::string{};
        if (!mpdIconPath.empty() && m_renderer != nullptr) {
          auto img = ui::image({.fit = ImageFit::Cover});
          Image* imgRaw = static_cast<Image*>(rail->addChild(std::move(img)));
          imgRaw->setSourceFile(*m_renderer, mpdIconPath, ImageSourceOptions{.targetSize = 96});
          imgRaw->setFrameSize(24.0F, 24.0F);
        } else {
          rail->addChild(ui::glyph({
              .glyph = sourceGlyph(shownKind),
              .glyphSize = 22.0F,
              .color = colorSpecFromRole(ColorRole::Primary),
          }));
        }
      }
      rail->addChild(ui::box({.height = 10.0F}));
      for (const auto& def : navDefs) {
        if (m_hiddenNavPages.contains(def.page)) {
          continue;
        }
        // Sources that cannot provide a section do not render it at
        // all (capabilities gating, e.g. no stored playlists/folders).
        if (def.page == Page::Albums && !m_backendCapabilities.albums) {
          continue;
        }
        if (def.page == Page::Artists && !m_backendCapabilities.artists) {
          continue;
        }
        if (def.page == Page::Tracks && !m_backendCapabilities.tracks) {
          continue;
        }
        if (def.page == Page::Playlists && !m_backendCapabilities.playlists) {
          continue;
        }
        if (def.page == Page::Folders && !m_backendCapabilities.folders) {
          continue;
        }
        const Page target = def.page;
        rail->addChild(ui::button({
            .glyph = def.glyph,
            .glyphSize = 17.0F,
            .selected = navSelected(def.page),
            .variant = ButtonVariant::Tab,
            .tooltip = def.hint,
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .styleRadius = Style::radiusMd,
            .onClick = [this, target] { goToPage(target); },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
      }
      rail->addChild(ui::flex(FlexDirection::Vertical, {.flexGrow = 1.0F}));
      rail->addChild(ui::button({
          .glyph = "refresh",
          .variant = ButtonVariant::Ghost,
          .tooltip = m_browseKind == BackendKind::Local ? "Rescan the local music folder"
                                                         : "Reconnect to the MPD server and reload the library",
          .minWidth = 36.0F,
          .minHeight = 36.0F,
          .onClick = [this] {
            if (m_worker == nullptr) {
              return;
            }
            if (m_browseKind == BackendKind::Local) {
              m_worker->startRescan();
            } else {
              m_worker->requestLoad();
            }
          },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      rail->addChild(ui::button({
          .glyph = "settings",
          .glyphSize = 17.0F,
          .selected = m_settingsDialogOpen,
          .variant = ButtonVariant::Ghost,
          .tooltip = "Settings",
          .minWidth = 36.0F,
          .minHeight = 36.0F,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { goToPage(Page::Settings); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      addSidebarHandle(rail.get(), m_sidebarWidth);
      body->addChild(std::move(rail));
    }
    body->addChild(ui::separator({.orientation = SeparatorOrientation::VerticalRule}));

    // Content.
    auto content = ui::column({
        .align = FlexAlign::Stretch,
        .gap = 16.0F,
        .padding = 20.0F,
        .flexGrow = 1.0F,
    });

    const auto makeList = [&](ScrollViewState& state) {
      auto view = ui::virtualListView({
          .out = &m_listView,
          .state = &state,
          .itemGap = 4.0F,
          .adapter = m_listAdapter.get(),
          .flexGrow = 1.0F,
      });
      m_listAdapter->listView = m_listView;
      return view;
    };
    const auto makeEntityGrid = [&](ScrollViewState& state) {
      return ui::virtualGridView({
          .out = &m_entityGrid,
          .state = &state,
          .minCellWidth = gridCellWidth(),
          .cellHeight = gridCellWidth() + 64.0F, // + tile text overhead (kTileOverhead)
          .squareCells = false,
          .columnGap = 14.0F,
          .rowGap = 14.0F,
          .adapter = m_entityGridAdapter.get(),
          .flexGrow = 1.0F,
      });
    };
    // Header view switch (Luciole-style segmented control): glyph-only
    // segments on a SurfaceContainerHigh track. Grid is index 0 and
    // List index 1 everywhere; Folders adds Columns (Miller) at 2.
    const auto makeViewSwitch = [](bool miller, std::size_t selected,
                                   const std::function<void(std::size_t)>& onChange) {
      std::vector<ui::SegmentedOption> options{
          {.label = "", .glyph = "layout-grid", .tooltip = "Grid view (Ctrl+1)"},
          {.label = "", .glyph = "list", .tooltip = "List view (Ctrl+2)"},
      };
      if (miller) {
        options.push_back({.label = "", .glyph = "columns-3", .tooltip = "Columns view (Ctrl+3)"});
      }
      return ui::segmented({
          .options = std::move(options),
          .selectedIndex = selected,
          .fontSize = Style::baseGlyphSize,
          .compact = true,
          .surfaceRole = ColorRole::SurfaceContainerHigh,
          .onChange = onChange,
      });
    };
    // Header sort button (Luciole-style): opens the per-page sort menu
    // anchored to the header's right edge; tooltip names the choice.
    const auto sortButton = [this](Page page, Node* anchor) {
      return ui::button({
          .glyph = "arrows-sort",
          .variant = ButtonVariant::Ghost,
          .tooltip = sortSummary(page),
          .minWidth = 36.0F,
          .minHeight = 36.0F,
          .onClick = [this, page, anchor] { showSortMenu(page, anchor, anchor->width(), anchor->height()); },
          .configure = [](Button& button) { button.setTabStop(false); },
      });
    };
    // Tracks details header (Luciole-style columns): click a cell to
    // sort, drag a cell to reorder, drag its right-edge handle to
    // resize. Widths/order persist in columns.tracks.
    const auto activeSortFor = [this](Page page) -> std::optional<std::pair<std::string, bool>> {
      const SortSpec* spec = sortSpecFor(page);
      if (spec == nullptr || spec->field.empty()) {
        return std::nullopt;
      }
      return std::pair{spec->field, spec->descending};
    };
    // Tracks details header: the shared list header driven by the
    // persisted column definitions (order and fixed widths honored).
    // The old bespoke drag-reorder/resize header (with its post-layout
    // cell mutation) is gone; columns are no longer user-resizable,
    // matching Albums/Artists.
    const auto makeTracksHeader = [&]() {
      std::vector<ListColumnDef> cols;
      cols.reserve(m_trackColumns.size());
      for (const auto& def : m_trackColumns) {
        cols.push_back({trackColumnTitle(def.id), def.width, false, def.id.c_str()});
      }
      return std::make_unique<ListHeader>(cols, 32.0F, w - m_sidebarWidth - 41.0F, activeSortFor(Page::Tracks),
                                          [this](const std::string& field) { toggleSortCycle(Page::Tracks, field); });
    };
    // Miller (columns) view for Folders: one list column per folder
    // level; double-clicking a folder pushes/truncates the path,
    // double-clicking a track plays it in that column's folder.
    const auto makeMillerView = [this]() {
      refreshMillerLevels();
      m_millerListViews.fill(nullptr);
      auto row = ui::row({.align = FlexAlign::Stretch, .flexGrow = 1.0F});
      Flex* rowRaw = static_cast<Flex*>(row.get());
      const std::size_t levelCount = std::min(m_millerLevels.size(), m_millerListAdapters.size());
      for (std::size_t i = 0; i < levelCount; ++i) {
        MillerLevel& level = m_millerLevels[i];
        auto* adapter = m_millerListAdapters[i].get();
        adapter->mode = TrackListMode::Folders;
        adapter->folder = &level.filtered;
        adapter->folderTrackCounts = &level.filteredCounts;
        adapter->highlightQuery = m_foldersQuery;
        adapter->currentQueuePos = -1;
        if (i > 0) {
          rowRaw->addChild(ui::separator({.orientation = SeparatorOrientation::VerticalRule}));
        }
        auto column = ui::column({.align = FlexAlign::Stretch, .gap = 6.0F, .paddingH = 8.0F, .flexGrow = 1.0F});
        Flex* columnRaw = static_cast<Flex*>(column.get());
        columnRaw->addChild(ui::label({
            .text = folderDisplayName(level.path),
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
            .textAlign = TextAlign::Start,
        }));
        if (!level.loaded) {
          auto notice = ui::column({.align = FlexAlign::Center, .gap = 6.0F, .paddingV = 24.0F});
          notice->addChild(ui::glyph({
              .glyph = "hourglass-empty",
              .glyphSize = 32.0F,
              .color = colorSpecFromRole(ColorRole::Primary),
          }));
          notice->addChild(ui::label({
              .text = "Loading…",
              .fontSize = Style::fontSizeCaption,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          }));
          columnRaw->addChild(std::move(notice));
        } else if (level.filtered.subfolders.empty() && level.filtered.tracks.empty()) {
          auto notice = ui::column({.align = FlexAlign::Center, .gap = 6.0F, .paddingV = 24.0F});
          notice->addChild(ui::glyph({
              .glyph = "folder-open",
              .glyphSize = 32.0F,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          }));
          notice->addChild(ui::label({
              .text = "Empty",
              .fontSize = Style::fontSizeCaption,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          }));
          columnRaw->addChild(std::move(notice));
        } else {
          columnRaw->addChild(ui::virtualListView({
              .out = &m_millerListViews[i],
              .state = &m_millerScrollStates[i],
              .itemGap = 4.0F,
              .adapter = adapter,
              .flexGrow = 1.0F,
          }));
        }
        rowRaw->addChild(std::move(column));
      }
      return row;
    };
    // Centered empty/loading notice (Luciole-style): large glyph,
    // title, optional detail. Replaces the list area entirely.
    const auto emptyLabel = [&](const char* glyph, const char* title, const char* detail = "") {
      auto notice = ui::column({.align = FlexAlign::Center, .gap = 8.0F, .paddingV = 56.0F, .paddingH = 16.0F});
      if (glyph != nullptr) {
        notice->addChild(ui::glyph({
            .glyph = glyph,
            .glyphSize = 48.0F,
            .color = colorSpecFromRole(ColorRole::Primary),
        }));
      }
      notice->addChild(ui::label({
          .text = title,
          .fontSize = Style::fontSizeBody,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 2,
      }));
      if (detail != nullptr && detail[0] != '\0') {
        notice->addChild(ui::label({
            .text = detail,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 2,
        }));
      }
      return notice;
    };
    // Contextual search: a magnifier icon until expanded (by clicking
    // it or by starting to type — see type-to-focus), then the input +
    // live result count. Visibility toggles in place (no rebuild), so
    // focus and the first keystroke survive; blur with an empty query
    // or Esc collapses back to the icon (setSearchExpanded).
    const auto searchRow = [this](const std::string& query, const char* placeholder,
                                  std::function<void(const std::string&)> onChange) {
      if (!m_backendCapabilities.search) {
        // Unsupported feature: no search field at all (the page and
        // its empty state still render).
        return ui::row({.align = FlexAlign::Center, .gap = 10.0F, .width = 0.0F});
      }
      m_activeSearchQuery = &query;
      const bool expanded = m_searchExpanded || !query.empty();
      m_searchExpanded = expanded;
      auto row = ui::row({.align = FlexAlign::Center, .gap = 10.0F, .width = 300.0F});
      // Spacer keeps the collapsed icon at the row's right edge.
      m_searchSpacer = static_cast<Flex*>(row->addChild(ui::flex(FlexDirection::Horizontal, {
          .flexGrow = 1.0F,
          .visible = !expanded,
      })));
      row->addChild(ui::button({
          .out = &m_searchIconButton,
          .glyph = "search",
          .variant = ButtonVariant::Ghost,
          .tooltip = placeholder,
          .minWidth = 36.0F,
          .minHeight = 36.0F,
          .visible = !expanded,
          .onClick = [this] { setSearchExpanded(true); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      row->addChild(ui::input({
          .out = &m_searchInput,
          .value = query,
          .placeholder = placeholder,
          .clearButtonEnabled = true,
          .flexGrow = 1.0F,
          .visible = expanded,
          .onChange = [this, onChange = std::move(onChange)](const std::string& text) {
            onChange(text);
            queueSearchApply();
          },
          .onFocusLoss = [this] {
            m_searchFieldFocused = false;
            if (m_activeSearchQuery != nullptr && m_activeSearchQuery->empty()) {
              setSearchExpanded(false);
            }
          },
          .configure = [this](Input& input) {
            input.setOnFocusGain([this] { m_searchFieldFocused = true; });
          },
      }));
      row->addChild(ui::label({
          .out = &m_searchCountLabel,
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .minWidth = 90.0F,
          .maxLines = 1,
          .visible = expanded,
      }));
      return row;
    };

    switch (m_page) {
    case Page::Albums: {
      const std::string title = m_artistFilter.empty() ? "Albums" : m_artistFilter;
      const std::string subtitle = m_artistFilter.empty()
          ? std::format("{} albums · {} tracks", m_library.albums.size(), m_library.allTracks.size())
          : "Artist library";
      auto header = pageHeader(title, subtitle);
      if (!m_artistFilter.empty()) {
        header->addChild(ghostButton("x", "Clear filter", "Clear the artist filter and show all albums", [this] { goToPage(Page::Albums); }));
      }
      header->addChild(searchRow(m_albumsQuery, "Search albums…",
                                 [this](const std::string& text) { m_albumsQuery = text; }));
      header->addChild(makeViewSwitch(false, m_albumsListView ? 1 : 0, [this](std::size_t index) {
        setAlbumsListView(index == 1);
      }));
      content->addChild(std::move(header));
      if (m_visibleAlbums.empty()) {
        if (m_library.albums.empty()) {
          content->addChild(emptyLabel("hourglass-empty", "Loading library…"));
        } else if (!m_albumsQuery.empty()) {
          content->addChild(emptyLabel("search", "No results",
                                       std::format("No albums matching \"{}\".", m_albumsQuery).c_str()));
        } else {
          content->addChild(emptyLabel("album", "No albums for this artist"));
        }
      } else if (m_albumsListView) {
        m_listAdapter->mode = TrackListMode::AlbumsList;
        m_listAdapter->highlightQuery = m_albumsQuery;
        m_listAdapter->albums = &m_visibleAlbums;
        m_listAdapter->currentQueuePos = -1;
        content->addChild(std::make_unique<ListHeader>(
            kAlbumListColumns, 76.0F, w - m_sidebarWidth - 41.0F, activeSortFor(Page::Albums),
            [this](const std::string& field) { toggleSortCycle(Page::Albums, field); }));
        content->addChild(makeList(m_albumScrollState));
      } else {
        content->addChild(ui::virtualGridView({
            .out = &m_albumGrid,
            .state = &m_albumScrollState,
            .minCellWidth = gridCellWidth(),
            .cellHeight = gridCellWidth() + 64.0F, // + tile text overhead (kTileOverhead)
            .squareCells = false,
            .columnGap = 14.0F,
            .rowGap = 14.0F,
            .adapter = m_albumAdapter.get(),
            .flexGrow = 1.0F,
        }));
      }
      break;
    }
    case Page::AlbumDetail: {
      const Album* album = findAlbum(m_selectedAlbumKey);
      auto header = ui::row({.align = FlexAlign::Start, .gap = 12.0F});
      header->addChild(ghostButton("chevron-left", "", m_albumOpenedFromArtist ? "Back to the artist page" : "Back to the albums list",
                                   [this] {
                                     m_page = m_albumOpenedFromArtist ? Page::ArtistDetail : Page::Albums;
                                     m_albumOpenedFromArtist = false;
                                     requestRebuild();
                                   }));
      content->addChild(std::move(header));
      if (album == nullptr) {
        content->addChild(emptyLabel("disc", "Album not found"));
        break;
      }
      auto hero = ui::row({.align = FlexAlign::Start, .gap = 20.0F});
      auto artBox = ui::box({
          .styleRadius = Style::radiusLg,
          .width = 148.0F,
          .height = 148.0F,
          .configure = [](Box& box) {
            box.setClipChildren(true);
            box.setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
          },
      });
      Box* artBoxRaw = static_cast<Box*>(hero->addChild(std::move(artBox)));
      (void)artBoxRaw;
      // The artwork image is framed directly; the placeholder glyph is kept
      // centered by the fixed 148px box.
      requestArtworkFor(*album);
      const std::string artPath = artPathFor(*album);
      auto artImage = ui::image({
          .fit = ImageFit::Cover,
          .styleRadius = Style::radiusLg,
          .width = 148.0F,
          .height = 148.0F,
          .visible = !artPath.empty(),
          .participatesInLayout = false,
      });
      Image* artImageRaw = static_cast<Image*>(artBoxRaw->addChild(std::move(artImage)));
      if (!artPath.empty() && m_renderer != nullptr) {
        artImageRaw->setSourceFile(*m_renderer, artPath, ImageSourceOptions{.targetSize = 320});
      }
      auto placeholder = ui::glyph({
          .glyph = "music",
          .glyphSize = 44.0F,
          .color = colorSpecFromRole(ColorRole::Primary),
          .visible = artPath.empty(),
          .participatesInLayout = false,
      });
      Glyph* placeholderRaw = static_cast<Glyph*>(artBoxRaw->addChild(std::move(placeholder)));
      placeholderRaw->setPosition(52.0F, 52.0F);

      auto info = ui::column({.align = FlexAlign::Start, .gap = 6.0F, .flexGrow = 1.0F});
      info->addChild(ui::label({
          .text = album->title,
          .fontSize = 22.0F,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 2,
      }));
      info->addChild(ui::label({
          .text = album->artist,
          .fontSize = Style::fontSizeBody,
          .color = colorSpecFromRole(ColorRole::Primary),
          .maxLines = 1,
      }));
      const std::string meta = joinParts(
          {album->year > 0 ? std::to_string(album->year) : std::string{},
           std::format("{} tracks", album->tracks.size()), formatTime(totalDuration(album->tracks))});
      info->addChild(ui::label({
          .text = meta,
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
      }));
      auto actions = ui::row({.gap = 10.0F});
      const std::vector<std::string> uris = urisOf(*album);
      actions->addChild(ui::button({
          .text = "Play",
          .glyph = "player-play-filled",
          .variant = ButtonVariant::Primary,
          .tooltip = "Play this album now, starting from the first track",
          .minHeight = Style::controlHeight,
          .styleRadius = Style::radiusMd,
          .onClick = [this, uris] { clearQueueUndo(); playBrowseContext(uris, 0); },
      }));
      info->addChild(std::move(actions));
      hero->addChild(std::move(info));
      content->addChild(std::move(hero));

      m_listAdapter->mode = TrackListMode::AlbumTracks;
      m_listAdapter->highlightQuery.clear();
      m_listAdapter->tracks = &album->tracks;
      m_listAdapter->currentQueuePos = -1;
      content->addChild(makeList(m_albumDetailScrollState));
      break;
    }
    case Page::Artists: {
      m_listAdapter->mode = TrackListMode::Artists;
      m_listAdapter->highlightQuery = m_artistsQuery;
      m_listAdapter->artists = &m_visibleArtists;
      auto header = pageHeader("Artists", std::format("{} artists", m_artists.size()));
      header->addChild(searchRow(m_artistsQuery, "Search artists…",
                                 [this](const std::string& text) { m_artistsQuery = text; }));
      header->addChild(makeViewSwitch(false, m_artistsGridView ? 0 : 1, [this](std::size_t index) {
        setPageGridView(Page::Artists, index == 0);
      }));
      content->addChild(std::move(header));
      if (m_artists.empty()) {
        content->addChild(emptyLabel("hourglass-empty", "Loading library…"));
      } else if (m_visibleArtists.empty()) {
        content->addChild(emptyLabel("search", "No results", std::format("No artists matching \"{}\".", m_artistsQuery).c_str()));
      } else if (m_artistsGridView) {
        m_entityGridAdapter->mode = EntityGridMode::Artists;
        m_entityGridAdapter->highlightQuery = m_artistsQuery;
        m_entityGridAdapter->artists = &m_visibleArtists;
        content->addChild(makeEntityGrid(m_artistsGridScrollState));
      } else {
        content->addChild(std::make_unique<ListHeader>(
            kArtistListColumns, 76.0F, w - m_sidebarWidth - 41.0F, activeSortFor(Page::Artists),
            [this](const std::string& field) { toggleSortCycle(Page::Artists, field); }));
        content->addChild(makeList(m_listScrollState));
      }
      break;
    }
    case Page::Tracks: {
      m_listAdapter->mode = TrackListMode::Tracks;
      m_listAdapter->highlightQuery = m_tracksQuery;
      m_listAdapter->tracks = &m_visibleTracks;
      m_listAdapter->currentQueuePos = -1;
      auto header = pageHeader("Tracks", std::format("{} tracks", m_library.allTracks.size()));
      header->addChild(searchRow(m_tracksQuery, "Search tracks…",
                                 [this](const std::string& text) { m_tracksQuery = text; }));
      {
        const std::vector<Track>& playTracks = m_visibleTracks;
        std::vector<std::string> playUris;
        playUris.reserve(playTracks.size());
        for (const Track& track : playTracks) {
          playUris.push_back(track.uri);
        }
        header->addChild(ui::button({
            .text = "Play",
            .glyph = "player-play-filled",
            .enabled = !playUris.empty(),
            .variant = ButtonVariant::Primary,
            .tooltip = m_tracksQuery.empty() ? "Play the entire library"
                                             : "Play the filtered tracks",
            .minHeight = Style::controlHeightSm,
            .styleRadius = Style::radiusMd,
            .onClick = [this, uris = std::move(playUris)] {
              if (!uris.empty()) {
                clearQueueUndo();
                playBrowseContext(uris, 0);
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
      }
      content->addChild(std::move(header));
      if (m_library.allTracks.empty()) {
        content->addChild(emptyLabel("hourglass-empty", "Loading library…"));
      } else if (m_visibleTracks.empty()) {
        content->addChild(emptyLabel("search", "No results", std::format("No tracks matching \"{}\".", m_tracksQuery).c_str()));
      } else {
        content->addChild(makeTracksHeader());
        content->addChild(makeList(m_listScrollState));
      }
      break;
    }
    case Page::Folders: {
      m_listAdapter->mode = TrackListMode::Folders;
      m_listAdapter->highlightQuery = m_foldersQuery;
      m_listAdapter->folder = &m_filteredFolderListing;
      m_listAdapter->folderTrackCounts = &m_filteredFolderCounts;
      m_listAdapter->currentQueuePos = -1;
      auto header = ui::row({.align = FlexAlign::Center, .gap = 12.0F});
      auto upButton = ghostButton("arrow-up", "Up", "Go to the parent folder", [this] { navigateUpFolder(); });
      upButton->setEnabled(!m_folderPath.empty());
      header->addChild(std::move(upButton));
      auto texts = ui::column({.align = FlexAlign::Start, .gap = 2.0F, .flexGrow = 1.0F});
      texts->addChild(ui::label({
          .text = m_folderPath.empty() ? "Folders" : folderDisplayName(m_folderPath),
          .fontSize = Style::fontSizeHeader,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
      }));
      texts->addChild(ui::label({
          .text = m_folderLoaded ? std::format("{} folders · {} tracks here", m_folderListing.subfolders.size(),
                                               m_folderListing.tracks.size())
                                 : (!m_folderError.empty() ? m_folderError
                                                            : (!m_folderPath.empty() ? m_folderPath : "Loading…")),
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
      }));
      header->addChild(std::move(texts));
      header->addChild(searchRow(m_foldersQuery, "Search in folder…",
                                 [this](const std::string& text) { m_foldersQuery = text; }));
      header->addChild(makeViewSwitch(true, static_cast<std::size_t>(m_foldersViewMode), [this](std::size_t index) {
        setFoldersViewMode(static_cast<int>(index));
      }));
      header->addChild(sortButton(Page::Folders, header.get()));
      header->addChild(ui::button({
          .text = "Play",
          .glyph = "player-play-filled",
          .enabled = m_folderLoaded,
          .variant = ButtonVariant::Primary,
          .tooltip = "Play all tracks in this folder now",
          .minHeight = Style::controlHeightSm,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { clearQueueUndo(); playBrowseFolder(m_folderPath); },
      }));
      content->addChild(std::move(header));
      if (m_foldersViewMode == 2) {
        content->addChild(makeMillerView());
      } else if (!m_folderLoaded) {
        content->addChild(m_folderError.empty()
                              ? emptyLabel("hourglass-empty", "Loading folder…")
                              : emptyLabel("alert-triangle", "Could not load folder", m_folderError.c_str()));
      } else if (m_filteredFolderListing.subfolders.empty() && m_filteredFolderListing.tracks.empty()) {
        content->addChild(!m_foldersQuery.empty()
                              ? emptyLabel("search", "No results",
                                           std::format("Nothing in this folder matching \"{}\".", m_foldersQuery).c_str())
                              : emptyLabel("folder-open", "This folder is empty"));
      } else if (m_foldersViewMode == 0) {
        m_entityGridAdapter->mode = EntityGridMode::Folders;
        m_entityGridAdapter->highlightQuery = m_foldersQuery;
        m_entityGridAdapter->folder = &m_filteredFolderListing;
        m_entityGridAdapter->folderTrackCounts = &m_filteredFolderCounts;
        content->addChild(makeEntityGrid(m_foldersGridScrollState));
      } else {
        content->addChild(makeList(m_detailScrollState));
      }
      break;
    }
    case Page::ArtistDetail: {
      auto header = ui::row({.align = FlexAlign::Center, .gap = 12.0F});
      header->addChild(ghostButton("chevron-left", "", "Back to the artists list", [this] {
        m_page = Page::Artists;
        requestRebuild();
      }));
      auto avatar = ui::box({
          .styleRadius = Style::radiusLg,
          .width = 56.0F,
          .height = 56.0F,
          .configure = [](Box& box) {
            box.setClipChildren(true);
            box.setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
          },
      });
      Box* avatarRaw = static_cast<Box*>(header->addChild(std::move(avatar)));
      auto avatarGlyph = ui::glyph({
          .glyph = "microphone",
          .glyphSize = 26.0F,
          .color = colorSpecFromRole(ColorRole::Primary),
          .participatesInLayout = false,
      });
      Glyph* avatarGlyphRaw = static_cast<Glyph*>(avatarRaw->addChild(std::move(avatarGlyph)));
      avatarGlyphRaw->setPosition(15.0F, 15.0F);
      requestArtistArtwork(m_selectedArtist);
      const std::string artistArtPath = artPathForArtist(m_selectedArtist);
      auto avatarImage = ui::image({
          .fit = ImageFit::Cover,
          .styleRadius = Style::radiusLg,
          .width = 56.0F,
          .height = 56.0F,
          .visible = !artistArtPath.empty(),
          .participatesInLayout = false,
      });
      Image* avatarImageRaw = static_cast<Image*>(avatarRaw->addChild(std::move(avatarImage)));
      if (!artistArtPath.empty() && m_renderer != nullptr) {
        avatarImageRaw->setSourceFile(*m_renderer, artistArtPath, ImageSourceOptions{.targetSize = 160});
      }
      avatarGlyphRaw->setVisible(artistArtPath.empty());

      auto texts = ui::column({.align = FlexAlign::Start, .gap = 2.0F, .flexGrow = 1.0F});
      texts->addChild(ui::label({
          .text = m_selectedArtist.empty() ? "Artist" : m_selectedArtist,
          .fontSize = Style::fontSizeHeader,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
      }));
      texts->addChild(ui::label({
          .text = std::format("{} albums · {} tracks", m_artistAlbums.size(), m_artistTracks.size()),
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
      }));
      header->addChild(std::move(texts));

      std::vector<std::string> artistUris;
      artistUris.reserve(m_artistTracks.size());
      for (const auto& track : m_artistTracks) {
        artistUris.push_back(track.uri);
      }
      header->addChild(ui::button({
          .text = "Play",
          .glyph = "player-play-filled",
          .enabled = !m_artistTracks.empty(),
          .variant = ButtonVariant::Primary,
          .tooltip = "Play all tracks by this artist now",
          .minHeight = Style::controlHeightSm,
          .styleRadius = Style::radiusMd,
          .onClick = [this, uris = artistUris] { clearQueueUndo(); playBrowseContext(uris, 0); },
      }));
      content->addChild(std::move(header));

      if (m_artistAlbums.empty() && m_artistTracks.empty()) {
        content->addChild(emptyLabel("hourglass-empty", "Loading library…"));
        break;
      }

      // Grouped album/track list on the same virtualized
      // VirtualListView + TrackListAdapter the Tracks page uses
      // (bug #2): album headers are taller adapter rows (bold title,
      // Play button, collapse chevron; double-click opens the
      // album), tracks are indented rows below them. Pooling means
      // only the visible window is built/laid out/painted, and
      // artwork arrivals rebind single rows via notifyItemChanged
      // instead of rebuilding the scene. The bordered-card visuals
      // of the manual build were dropped for this proven path.
      m_listAdapter->mode = TrackListMode::ArtistGrouped;
      m_listAdapter->highlightQuery.clear();
      m_listAdapter->artistItems = &m_artistGroupedItems;
      m_listAdapter->currentQueuePos = -1;
      content->addChild(makeList(m_artistScrollState));
      break;
    }
    case Page::Playlists: {
      m_listAdapter->mode = TrackListMode::Playlists;
      m_listAdapter->highlightQuery = m_playlistsQuery;
      m_listAdapter->playlists = &m_visiblePlaylists;
      auto header = pageHeader("Playlists", std::format("{} playlists", m_library.playlists.size()));
      header->addChild(searchRow(m_playlistsQuery, "Search playlists…",
                                 [this](const std::string& text) { m_playlistsQuery = text; }));
      header->addChild(makeViewSwitch(false, m_playlistsGridView ? 0 : 1, [this](std::size_t index) {
        setPageGridView(Page::Playlists, index == 0);
      }));
      Flex* playlistsHeaderRaw = header.get();
      header->addChild(ui::button({
          .glyph = "dots-vertical",
          .variant = ButtonVariant::Ghost,
          .tooltip = "Playlist actions",
          .minWidth = 36.0F,
          .minHeight = 36.0F,
          .styleRadius = Style::radiusMd,
          .onClick = [this, playlistsHeaderRaw] {
            std::vector<EntityMenuItem> items;
            items.push_back({"New playlist…", "plus", false, true, [this] { promptNewPlaylist(); }});
            showEntityMenu(playlistsHeaderRaw, playlistsHeaderRaw->width(), playlistsHeaderRaw->height(),
                           std::move(items));
          },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      content->addChild(std::move(header));
      if (m_library.playlists.empty()) {
        content->addChild(emptyLabel("playlist", "No playlists on the server"));
      } else if (m_visiblePlaylists.empty()) {
        content->addChild(emptyLabel("search", "No results", std::format("No playlists matching \"{}\".", m_playlistsQuery).c_str()));
      } else if (m_playlistsGridView) {
        m_entityGridAdapter->mode = EntityGridMode::Playlists;
        m_entityGridAdapter->highlightQuery = m_playlistsQuery;
        m_entityGridAdapter->playlists = &m_visiblePlaylists;
        content->addChild(makeEntityGrid(m_playlistsGridScrollState));
      } else {
        content->addChild(std::make_unique<ListHeader>(
            kPlaylistListColumns, 76.0F, w - m_sidebarWidth - 41.0F, activeSortFor(Page::Playlists),
            [this](const std::string& field) { toggleSortCycle(Page::Playlists, field); }));
        content->addChild(makeList(m_listScrollState));
      }
      break;
    }
    case Page::PlaylistDetail: {
      auto header = ui::row({.align = FlexAlign::Center, .gap = 12.0F});
      header->addChild(ghostButton("chevron-left", "", "Back to the playlists list", [this] {
        m_page = Page::Playlists;
        requestRebuild();
      }));
      auto texts = ui::column({.align = FlexAlign::Start, .gap = 2.0F, .flexGrow = 1.0F});
      texts->addChild(ui::label({
          .text = m_selectedPlaylist,
          .fontSize = Style::fontSizeHeader,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
      }));
      std::size_t missingCount = 0;
      for (const Track& track : m_playlistTracks) {
        if (track.missing) {
          ++missingCount;
        }
      }
      texts->addChild(ui::label({
          .text = m_playlistTracksLoaded
              ? (missingCount > 0
                     ? std::format("{} tracks · {} missing", m_playlistTracks.size(), missingCount)
                     : std::format("{} tracks", m_playlistTracks.size()))
              : "Loading…",
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(missingCount > 0 ? ColorRole::Error : ColorRole::OnSurfaceVariant),
          .maxLines = 1,
      }));
      header->addChild(std::move(texts));
      header->addChild(searchRow(m_playlistQuery, "Find in playlist…",
                                 [this](const std::string& text) { m_playlistQuery = text; }));
      header->addChild(ui::button({
          .text = "Play",
          .glyph = "player-play-filled",
          .variant = ButtonVariant::Primary,
          .tooltip = "Play this playlist now",
          .minHeight = Style::controlHeightSm,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { clearQueueUndo(); playBrowsePlaylist(m_selectedPlaylist); },
      }));
      Flex* detailHeaderRaw = header.get();
      header->addChild(ui::button({
          .glyph = "dots-vertical",
          .variant = ButtonVariant::Ghost,
          .tooltip = "Playlist actions",
          .minWidth = 36.0F,
          .minHeight = 36.0F,
          .styleRadius = Style::radiusMd,
          .onClick = [this, detailHeaderRaw] {
            std::vector<EntityMenuItem> items;
            items.push_back({"Clear playlist", "eraser", true,
                             m_playlistTracksLoaded && !m_playlistTracks.empty(),
                             [this] { promptConfirmClearPlaylist(m_selectedPlaylist); }});
            items.push_back({"Rename…", "edit", false, true,
                             [this] { promptRenamePlaylist(m_selectedPlaylist); }});
            items.push_back({"Delete playlist", "trash", true, true,
                             [this] { promptConfirmDeletePlaylist(m_selectedPlaylist); }});
            showEntityMenu(detailHeaderRaw, detailHeaderRaw->width(), detailHeaderRaw->height(),
                           std::move(items));
          },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      content->addChild(std::move(header));
      if (!m_playlistTracksLoaded) {
        content->addChild(emptyLabel("hourglass-empty", "Loading playlist…"));
      } else if (m_playlistTracks.empty()) {
        content->addChild(emptyLabel("playlist", "This playlist is empty", "Add tracks from any track menu."));
      } else if (!m_playlistQuery.empty() && m_visiblePlaylistTracks.empty()) {
        content->addChild(emptyLabel("search", "No results",
                                     std::format("No tracks matching \"{}\".", m_playlistQuery).c_str()));
      } else {
        m_listAdapter->mode = TrackListMode::PlaylistTracks;
        m_listAdapter->highlightQuery = m_playlistQuery;
        // Always the visible copy (full copy when unfiltered), like
        // the Queue: a stable pointer whose contents swap under
        // notifyDataChanged when the find query changes.
        rebuildVisiblePlaylistTracks();
        m_listAdapter->tracks = &m_visiblePlaylistTracks;
        // Same filtered-copy contract as the queue: indexes are not
        // real positions while filtered (grip drag disabled then).
        m_listAdapter->queueFiltered = !m_playlistQuery.empty();
        m_listAdapter->currentQueuePos = -1;
        // Drop-line overlay for grip drag-reorder, as in the Queue.
        auto detailWrap = ui::flex(FlexDirection::Vertical, {.flexGrow = 1.0F});
        Flex* wrapRaw = detailWrap.get();
        wrapRaw->addChild(makeList(m_detailScrollState));
        Box* indicatorPtr = nullptr;
        wrapRaw->addChild(makeListDropIndicator(1.0F, &indicatorPtr));
        m_listAdapter->queueDropIndicator = indicatorPtr;
        m_listAdapter->queueDropContainer = wrapRaw;
        content->addChild(std::move(detailWrap));
      }
      break;
    }
    case Page::Queue: {
      rebuildVisibleQueue();
      m_listAdapter->mode = TrackListMode::Queue;
      m_listAdapter->highlightQuery = m_queueQuery;
      // The adapter always reads the visible copy (full queue when
      // unfiltered); filtered rows map back via Track::pos.
      m_listAdapter->tracks = &m_visibleQueue;
      m_listAdapter->queueFiltered = !m_queueQuery.empty();
      m_listAdapter->currentQueuePos = m_playback.songPos;
      m_listAdapter->currentIsPlaying = m_playback.state == PlayState::Play;
      double totalSeconds = 0.0;
      for (const auto& track : m_playback.queue) {
        if (track.durationSeconds > 0.0) {
          totalSeconds += track.durationSeconds;
        }
      }
      std::string subtitle = std::format("{} tracks", m_playback.queue.size());
      if (totalSeconds > 0.0) {
        const long long total = static_cast<long long>(totalSeconds);
        const long long hours = total / 3600;
        const long long minutes = (total % 3600) / 60;
        const std::string duration =
            hours > 0 ? std::format("{}h {:02}m", hours, minutes) : formatTime(totalSeconds);
        subtitle = std::format("{} tracks · {}", m_playback.queue.size(), duration);
      }
      auto header = pageHeader("Queue", subtitle);
      header->addChild(searchRow(m_queueQuery, "Find in queue…",
                                 [this](const std::string& text) { m_queueQuery = text; }));
      header->addChild(ui::button({
          .glyph = "crosshair",
          .enabled = m_playback.songPos >= 0,
          .variant = ButtonVariant::Ghost,
          .tooltip = "Jump to the currently playing track",
          .minWidth = 36.0F,
          .minHeight = 36.0F,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { jumpToCurrentQueueTrack(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      Flex* queueHeaderRaw = header.get();
      header->addChild(ui::button({
          .text = "Save as playlist…",
          .glyph = "playlist-add",
          .enabled = !m_playback.queue.empty(),
          .variant = ButtonVariant::Ghost,
          .tooltip = "Save the current queue as a playlist on the MPD server",
          .minHeight = Style::controlHeightSm,
          .styleRadius = Style::radiusMd,
          .onClick = [this, queueHeaderRaw] {
            std::vector<EntityMenuItem> items;
            items.push_back({"Save as new playlist…", "plus", false, true,
                             [this] { promptSaveQueueAsNew(); }});
            items.push_back({"Append queue to playlist…", "playlist-add", false, true,
                             [this, queueHeaderRaw] {
                               showSaveQueuePicker(queueHeaderRaw, queueHeaderRaw->width(),
                                                   queueHeaderRaw->height(), 1);
                             }});
            items.push_back({"Replace playlist with queue…", "trash", true, true,
                             [this, queueHeaderRaw] {
                               showSaveQueuePicker(queueHeaderRaw, queueHeaderRaw->width(),
                                                   queueHeaderRaw->height(), 2);
                             }});
            showEntityMenu(queueHeaderRaw, queueHeaderRaw->width(), queueHeaderRaw->height(), std::move(items));
          },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      // Two-step guard: clearing also stops playback, so the first
      // click only arms the button for a few seconds.
      const bool clearArmed = m_clearArmed && std::chrono::steady_clock::now() < m_clearArmDeadline;
      header->addChild(ui::button({
          .text = clearArmed ? "Click again to clear" : "Clear",
          .glyph = "trash",
          .variant = ButtonVariant::Destructive,
          .tooltip = clearArmed ? "Click again to remove every queued track and stop playback"
                                : "Clear the queue — remove every queued track",
          .minHeight = Style::controlHeightSm,
          .styleRadius = Style::radiusMd,
          .onClick = [this] {
            if (m_clearArmed && std::chrono::steady_clock::now() < m_clearArmDeadline) {
              m_clearArmed = false;
              clearQueue();
            } else {
              m_clearArmed = true;
              m_clearArmDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
              requestRebuild();
            }
          },
      }));
      content->addChild(std::move(header));
      if (m_playback.queue.empty()) {
        content->addChild(emptyLabel("playlist", "Queue is empty", "Add tracks from the library."));
      } else if (m_visibleQueue.empty()) {
        content->addChild(emptyLabel("search", "No results",
                                     std::format("No tracks matching \"{}\".", m_queueQuery).c_str()));
      } else {
        // Native-style drop-line overlay over the virtualized list: the
        // lib's indicator widget, positioned by the adapter from bound
        // row geometry during grip drags (Luciole sidebar pattern).
        auto queueWrap = ui::flex(FlexDirection::Vertical, {.flexGrow = 1.0F});
        Flex* wrapRaw = queueWrap.get();
        wrapRaw->addChild(makeList(m_listScrollState));
        Box* indicatorPtr = nullptr;
        wrapRaw->addChild(makeListDropIndicator(1.0F, &indicatorPtr));
        m_listAdapter->queueDropIndicator = indicatorPtr;
        m_listAdapter->queueDropContainer = wrapRaw;
        content->addChild(std::move(queueWrap));
      }
      break;
    }
    case Page::NowPlaying: {
      // Track details view: artwork left, metadata right. Playback
      // controls live exclusively in the persistent bar below.
      const auto currentTrack = [this]() -> std::optional<Track> {
        if (m_npOverrideTrack.has_value()) {
          return *m_npOverrideTrack;
        }
        if (m_playback.current.has_value()) {
          return *m_playback.current;
        }
        if (m_playback.songPos >= 0 && m_playback.songPos < static_cast<int>(m_playback.queue.size())) {
          return m_playback.queue[static_cast<std::size_t>(m_playback.songPos)];
        }
        return std::nullopt;
      };
      auto header = ui::row({.align = FlexAlign::Start, .gap = 12.0F});
      header->addChild(ghostButton("chevron-left", "", "Close track details and go back", [this] { closeNowPlayingView(); }));
      content->addChild(std::move(header));

      const auto current = currentTrack();
      if (!current.has_value()) {
        m_npUri.clear();
        content->addChild(emptyLabel("music", "Nothing playing"));
        break;
      }
      m_npUri = current->uri;

      const bool wide = w >= 760.0F;
      const float artSize = std::min({wide ? w * 0.38F : w * 0.55F, h * 0.62F, 520.0F});
      std::unique_ptr<Flex> hero = wide ? ui::row({.align = FlexAlign::Start, .gap = 24.0F})
                                        : ui::column({.align = FlexAlign::Start, .gap = 20.0F});
      auto artBox = ui::box({
          .styleRadius = Style::radiusLg,
          .width = artSize,
          .height = artSize,
          .configure = [](Box& box) {
            box.setClipChildren(true);
            box.setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
          },
      });
      Box* artBoxRaw = static_cast<Box*>(hero->addChild(std::move(artBox)));
      auto npImage = ui::image({
          .out = &m_npArtwork,
          .fit = ImageFit::Cover,
          .styleRadius = Style::radiusLg,
          .visible = false,
          .participatesInLayout = false,
      });
      Image* npImageRaw = static_cast<Image*>(artBoxRaw->addChild(std::move(npImage)));
      npImageRaw->setFrameSize(artSize, artSize);
      auto npGlyph = ui::glyph({
          .out = &m_npArtPlaceholder,
          .glyph = "music",
          .glyphSize = 72.0F,
          .color = colorSpecFromRole(ColorRole::Primary),
          .participatesInLayout = false,
      });
      Glyph* npGlyphRaw = static_cast<Glyph*>(artBoxRaw->addChild(std::move(npGlyph)));
      const float glyphOffset = std::max(0.0F, (artSize - 72.0F) * 0.5F);
      npGlyphRaw->setPosition(glyphOffset, glyphOffset);

      const auto metaRow = [](const char* name, const std::string& value) {
        auto row = ui::row({.align = FlexAlign::Start, .gap = 20.0F});
        auto nameCell = ui::box({.width = 190.0F});
        nameCell->addChild(ui::label({
            .text = name,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        }));
        row->addChild(std::move(nameCell));
        row->addChild(ui::label({
            .text = value,
            .fontSize = Style::fontSizeBody,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 2,
            .flexGrow = 1.0F,
        }));
        return row;
      };
      const auto linkRow = [](const char* name, const std::string& value, const char* tooltip,
                              std::function<void()> onClick) {
        auto row = ui::row({.align = FlexAlign::Center, .gap = 20.0F});
        auto nameCell = ui::box({.width = 190.0F});
        nameCell->addChild(ui::label({
            .text = name,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        }));
        row->addChild(std::move(nameCell));
        row->addChild(ui::button({
            .text = value,
            .fontSize = Style::fontSizeBody,
            .contentAlign = ButtonContentAlign::Start,
            .variant = ButtonVariant::Ghost,
            .tooltip = tooltip,
            .minHeight = 28.0F,
            .paddingH = 6.0F,
            .flexGrow = 1.0F,
            .onClick = std::move(onClick),
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        return row;
      };
      const auto sectionHeading = [](const char* text) {
        return ui::label({
            .text = text,
            .fontSize = Style::fontSizeCaption,
            .fontWeight = FontWeight::Bold,
            .color = colorSpecFromRole(ColorRole::Primary),
            .maxLines = 1,
        });
      };

      auto info = ui::column({
          .align = FlexAlign::Stretch,
          .gap = 18.0F,
          .minWidth = 280.0F,
          .flexGrow = 1.0F,
      });

      auto trackInfo = ui::column({.align = FlexAlign::Stretch, .gap = 8.0F});
      trackInfo->addChild(sectionHeading("TRACK INFORMATION"));
      if (!current->displayTitle().empty()) {
        trackInfo->addChild(metaRow("Title", current->displayTitle()));
      }
      const bool showAlbumArtist = !current->albumArtist.empty() && !current->artist.empty() &&
          current->albumArtist != current->artist;
      const std::string artistValue = showAlbumArtist ? current->artist : current->displayArtist();
      if (!artistValue.empty()) {
        trackInfo->addChild(linkRow("Artist", artistValue, "Open the artist page for this track", [this, currentTrack] {
          if (const auto track = currentTrack()) {
            openArtist(track->displayArtist());
          }
        }));
      }
      if (!current->album.empty()) {
        trackInfo->addChild(linkRow("Album", current->album, "Open the album page for this track", [this, currentTrack] {
          if (const auto track = currentTrack()) {
            m_selectedAlbumKey = albumKeyForTrack(*track);
            m_albumOpenedFromArtist = false;
            m_albumDetailScrollState = ScrollViewState{};
            m_page = Page::AlbumDetail;
            requestRebuild();
          }
        }));
      }
      if (showAlbumArtist) {
        trackInfo->addChild(metaRow("Album Artist", current->albumArtist));
      }
      if (!current->genre.empty()) {
        trackInfo->addChild(metaRow("Genre", current->genre));
      }
      if (const int year = parseYear(current->date); year > 0) {
        trackInfo->addChild(metaRow("Release Year", std::to_string(year)));
      }
      if (current->trackNumber > 0) {
        trackInfo->addChild(metaRow("Track Number", std::to_string(current->trackNumber)));
      }
      if (current->discNumber > 0) {
        trackInfo->addChild(metaRow("Disc Number", std::to_string(current->discNumber)));
      }
      if (!current->composer.empty()) {
        trackInfo->addChild(metaRow("Composer", current->composer));
      }
      info->addChild(std::move(trackInfo));

      std::vector<std::pair<const char*, std::string>> fileRows;
      const std::string fileName = fileNameOfUri(current->uri);
      if (!fileName.empty()) {
        fileRows.emplace_back("Filename", fileName);
        const std::size_t dot = fileName.find_last_of('.');
        if (dot != std::string::npos && dot + 1 < fileName.size() && fileName.size() - dot <= 6) {
          std::string ext = fileName.substr(dot + 1);
          for (auto& c : ext) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
          }
          fileRows.emplace_back("Format", ext);
        }
      }
      if (current->durationSeconds > 0.0) {
        fileRows.emplace_back("Duration", formatTime(current->durationSeconds));
      }
      if (const auto audio = parseAudioFormat(m_playback.audioFormat); audio.has_value()) {
        if (audio->rate > 0) {
          fileRows.emplace_back("Sample Rate", std::format("{:.1f} kHz", static_cast<double>(audio->rate) / 1000.0));
        }
        if (audio->bits > 0) {
          fileRows.emplace_back("Bit Depth", std::format("{} bit", audio->bits));
        }
        if (audio->channels == 1) {
          fileRows.emplace_back("Channels", "Mono");
        } else if (audio->channels == 2) {
          fileRows.emplace_back("Channels", "Stereo");
        } else if (audio->channels > 2) {
          fileRows.emplace_back("Channels", std::format("{} channels", audio->channels));
        }
      }
      if (const auto size = fileSizeOfTrack(*current); size.has_value()) {
        fileRows.emplace_back("File Size", formatFileSize(*size));
      }
      if (!fileRows.empty()) {
        auto fileDetails = ui::column({.align = FlexAlign::Stretch, .gap = 8.0F});
        fileDetails->addChild(sectionHeading("FILE DETAILS"));
        for (const auto& [name, value] : fileRows) {
          fileDetails->addChild(metaRow(name, value));
        }
        info->addChild(ui::separator({.orientation = SeparatorOrientation::HorizontalRule}));
        info->addChild(std::move(fileDetails));
      }

      hero->addChild(std::move(info));
      content->addChild(std::move(hero));

      break;
    }
    case Page::Lyrics: {
      // Lyrics as its own full-page canvas (toggle overlay like
      // Queue/NowPlaying): synced lines only, click a line to seek.
      auto header = ui::row({.align = FlexAlign::Center, .gap = 12.0F});
      header->addChild(ghostButton("chevron-left", "", "Close lyrics and go back", [this] { closeLyricsView(); }));
      header->addChild(ui::label({
          .text = "Lyrics",
          .fontSize = Style::fontSizeTitle,
          .fontWeight = FontWeight::SemiBold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
      }));
      content->addChild(std::move(header));

      std::optional<Track> current;
      if (m_playback.current.has_value()) {
        current = *m_playback.current;
      } else if (m_playback.songPos >= 0 && m_playback.songPos < static_cast<int>(m_playback.queue.size())) {
        current = m_playback.queue[static_cast<std::size_t>(m_playback.songPos)];
      }
      if (!current.has_value()) {
        content->addChild(emptyLabel("music", "Nothing playing"));
        break;
      }
      const auto lyricsCaption = [](const char* text) {
        return ui::label({
            .text = text,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .maxLines = 2,
        });
      };
      if (!current->hasLyrics) {
        content->addChild(lyricsCaption("No lyrics for this track."));
        break;
      }
      if (m_lyricsUri != current->uri) {
        m_lyricsUri = current->uri;
        m_lyricsLoaded = false;
        m_lyricsLines.clear();
        m_lyricsScrollState = ScrollViewState{};
        m_lyricButtons.clear();
        m_lyricTimes.clear();
        m_lyricHighlighted = -2;
        if (m_playbackWorker != nullptr) {
          m_playbackWorker->fetchLyrics(*current);
        }
      }
      if (!m_lyricsLoaded) {
        content->addChild(lyricsCaption("Loading lyrics…"));
        break;
      }
      if (m_lyricsLines.empty()) {
        content->addChild(lyricsCaption("No lyrics found."));
        break;
      }
      m_lyricButtons.clear();
      m_lyricTimes.clear();
      m_lyricHighlighted = -2;
      auto lyricsScroll = ui::scrollView({
          .out = &m_lyricsScrollView,
          .state = &m_lyricsScrollState,
          .flexGrow = 1.0F,
      });
      Flex* linesBox = static_cast<Flex*>(
          lyricsScroll->content()->addChild(ui::column({.align = FlexAlign::Stretch, .gap = 4.0F})));
      const double position = effectivePlaybackSeconds();
      int currentLine = -1;
      for (std::size_t i = 0; i < m_lyricsLines.size(); ++i) {
        const LyricLine& line = m_lyricsLines[i];
        if (line.timeSeconds >= 0.0 && line.timeSeconds <= position) {
          currentLine = static_cast<int>(i);
        }
      }
      const std::size_t shown = std::min<std::size_t>(m_lyricsLines.size(), 300);
      for (std::size_t i = 0; i < shown; ++i) {
        const LyricLine& line = m_lyricsLines[i];
        if (line.timeSeconds >= 0.0) {
          const double seekTo = line.timeSeconds;
          Button* lineButton = nullptr;
          auto node = ui::button({
              .out = &lineButton,
              .text = line.text.empty() ? std::string{"(instrumental)"} : line.text,
              .fontSize = Style::fontSizeBody,
              .selected = static_cast<int>(i) == currentLine,
              .contentAlign = ButtonContentAlign::Start,
              .variant = ButtonVariant::Ghost,
              .tooltip = "Seek to this line",
              .minHeight = 28.0F,
              .onClick = [this, seekTo] {
            if (m_playbackWorker != nullptr) {
              m_playbackWorker->seekCurrent(seekTo);
            }
          },
              .configure = [](Button& button) { button.setTabStop(false); },
          });
          linesBox->addChild(std::move(node));
          if (lineButton != nullptr) {
            m_lyricButtons.push_back(lineButton);
            m_lyricTimes.push_back(line.timeSeconds);
          }
        } else {
          linesBox->addChild(ui::label({
              .text = line.text,
              .fontSize = Style::fontSizeBody,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 2,
          }));
        }
      }
      if (m_lyricsLines.size() > shown) {
        linesBox->addChild(lyricsCaption(
            std::format("+{} more lines", m_lyricsLines.size() - shown).c_str()));
      }
      content->addChild(std::move(lyricsScroll));
      break;
    }
    case Page::Settings: {
      // Settings is a modal dialog (see overlay below); this page is
      // never entered — goToPage(Page::Settings) opens the dialog.
      break;
    }
    }

    body->addChild(std::move(content));
    main->addChild(std::move(body));

    if (m_playbackBarWidget != nullptr) {
      m_playbackBarNode = static_cast<Node*>(main->addChild(std::move(m_playbackBarWidget)));
    } else {
        // Playback bar: three zones (track info / transport+progress /
        // secondary controls). Left and right zones flex equally so the
        // center group stays centered relative to the whole bar.
        auto playbackWrap = ui::column({.align = FlexAlign::Stretch, .gap = 0.0F});
        playbackWrap->addChild(ui::separator({.orientation = SeparatorOrientation::HorizontalRule}));
        auto bar = ui::row({
            .align = FlexAlign::Center,
            .gap = 16.0F,
            .paddingV = 12.0F,
            .paddingH = 16.0F,
            .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
            .height = 88.0F,
        });

        const auto barCurrentTrack = [this]() -> std::optional<Track> {
          if (m_playback.current.has_value()) {
            return *m_playback.current;
          }
          if (m_playback.songPos >= 0 && m_playback.songPos < static_cast<int>(m_playback.queue.size())) {
            return m_playback.queue[static_cast<std::size_t>(m_playback.songPos)];
          }
          return std::nullopt;
        };

        // Left zone: clickable artwork + title + navigable artist/album.
        auto leftZone = ui::row({.align = FlexAlign::Center, .gap = 12.0F, .flexGrow = 1.0F});
        auto artButton = ui::button({
            .out = &m_artButton,
            .glyph = "music",
            .glyphSize = 24.0F,
            .variant = ButtonVariant::Ghost,
            .tooltip = "Track details — show details of the currently playing track",
            .minWidth = 56.0F,
            .minHeight = 56.0F,
            .padding = 0.0F,
            .styleRadius = Style::radiusMd,
            .width = 56.0F,
            .height = 56.0F,
            .onClick = [this] { toggleNowPlayingView(); },
            .configure = [](Button& button) {
              button.setTabStop(false);
              button.setClipChildren(true);
            },
        });
        Button* artButtonRaw = static_cast<Button*>(leftZone->addChild(std::move(artButton)));
        auto nowImage = ui::image({
            .out = &m_nowArtwork,
            .fit = ImageFit::Cover,
            .styleRadius = Style::radiusMd,
            .visible = false,
            .participatesInLayout = false,
        });
        Image* nowImageRaw = static_cast<Image*>(artButtonRaw->addChild(std::move(nowImage)));
        nowImageRaw->setFrameSize(56.0F, 56.0F);
        // No manual placeholder glyph: the button's managed glyph
        // (music, above) is centered by Button layout and is cleared
        // while artwork is shown (see syncPlaybackBar).

        auto nowInfo = ui::column({
            .align = FlexAlign::Start,
            .gap = 2.0F,
            .maxWidth = 300.0F,
            .flexGrow = 1.0F,
        });
        nowInfo->addChild(ui::label({
            .out = &m_nowTitle,
            .text = barCurrentTrack().has_value() ? barCurrentTrack()->displayTitle() : std::string{"Nothing playing"},
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
            .flexGrow = 1.0F,
        }));
        const auto barInitial = barCurrentTrack();
        const std::string initialArtist = barInitial.has_value() ? barInitial->displayArtist() : std::string{};
        const std::string initialAlbum = barInitial.has_value() ? barInitial->album : std::string{};
        auto artistRow = ui::row({.align = FlexAlign::Center, .gap = 4.0F});
        artistRow->addChild(ui::button({
            .out = &m_barArtistButton,
            .text = initialArtist,
            .fontSize = Style::fontSizeCaption,
            .enabled = !initialArtist.empty(),
            .contentAlign = ButtonContentAlign::Start,
            .variant = ButtonVariant::Ghost,
            .tooltip = "Open the artist page for the current track",
            .minHeight = 24.0F,
            .paddingH = 6.0F,
            .onClick = [this, barCurrentTrack] {
              if (const auto track = barCurrentTrack()) {
                openArtist(track->displayArtist());
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        artistRow->addChild(ui::label({
            .out = &m_barSeparatorLabel,
            .text = "—",
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .visible = !initialArtist.empty() && !initialAlbum.empty(),
        }));
        artistRow->addChild(ui::button({
            .out = &m_barAlbumButton,
            .text = initialAlbum,
            .fontSize = Style::fontSizeCaption,
            .enabled = !initialAlbum.empty(),
            .contentAlign = ButtonContentAlign::Start,
            .variant = ButtonVariant::Ghost,
            .tooltip = "Open the album page for the current track",
            .minHeight = 24.0F,
            .paddingH = 6.0F,
            .onClick = [this, barCurrentTrack] {
              if (const auto track = barCurrentTrack()) {
                m_selectedAlbumKey = albumKeyForTrack(*track);
                m_albumOpenedFromArtist = false;
                m_albumDetailScrollState = ScrollViewState{};
                m_page = Page::AlbumDetail;
                requestRebuild();
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        nowInfo->addChild(std::move(artistRow));
        leftZone->addChild(std::move(nowInfo));
        bar->addChild(std::move(leftZone));

        // Center zone: transport controls over the progress slider,
        // centered relative to the whole bar via equal-flex side zones.
        auto centerZone = ui::row({.justify = FlexJustify::Center, .flexGrow = 1.0F});
        auto center = ui::column({
            .align = FlexAlign::Stretch,
            .gap = 8.0F,
            .maxWidth = 560.0F,
            .flexGrow = 1.0F,
        });
        auto controls = ui::row({.align = FlexAlign::Center, .justify = FlexJustify::Center, .gap = 8.0F});
        const auto transportButton = [](const char* glyph, const char* tooltip, std::function<void()> onClick) {
          return ui::button({
              .glyph = glyph,
              .variant = ButtonVariant::Ghost,
              .tooltip = tooltip,
              .minWidth = 40.0F,
              .minHeight = 40.0F,
              .onClick = std::move(onClick),
              .configure = [](Button& button) { button.setTabStop(false); },
          });
        };
        controls->addChild(transportButton("player-skip-back-filled", "Previous track — jump to the previous track in the queue", [this] {
          if (m_playbackWorker != nullptr) {
            m_playbackWorker->playPrevious();
          }
        }));
        controls->addChild(ui::button({
            .out = &m_playPauseButton,
            .glyph = "player-play-filled",
            .glyphSize = 20.0F,
            .variant = ButtonVariant::Primary,
            .tooltip = "Play or pause the current track",
            .minWidth = 44.0F,
            .minHeight = 44.0F,
            .styleRadius = Style::radiusLg,
            .onClick = [this] {
              if (m_playbackWorker != nullptr) {
                m_playbackWorker->togglePause();
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        controls->addChild(transportButton("player-skip-forward-filled", "Next track — skip to the next track in the queue", [this] {
          if (m_playbackWorker != nullptr) {
            m_playbackWorker->playNext();
          }
        }));
        center->addChild(std::move(controls));

        double barTotal = m_playback.totalSeconds;
        if (barTotal <= 0.0) {
          if (const auto initial = barCurrentTrack()) {
            barTotal = initial->durationSeconds;
          }
        }
        const double barProgress =
            barTotal > 0.0 ? std::clamp(m_playback.elapsedSeconds / barTotal, 0.0, 1.0) * 1000.0 : 0.0;
        auto progressRow = ui::row({.align = FlexAlign::Center, .gap = 10.0F});
        progressRow->addChild(ui::label({
            .out = &m_timeLabel,
            .text = formatTime(m_playback.elapsedSeconds),
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .minWidth = 36.0F,
            .maxLines = 1,
            .textAlign = TextAlign::End,
        }));
        // The Slider doubles as the progress indicator; seeking happens on drag end.
        progressRow->addChild(ui::slider({
            .out = &m_progressBar,
            .minValue = 0.0,
            .maxValue = 1000.0,
            .step = 1.0,
            .value = barProgress,
            .trackHeight = 6.0F,
            .thumbSize = 14.0F,
            .controlHeight = 20.0F,
            .wheelAdjustEnabled = false,
            .flexGrow = 1.0F,
            .tooltip = "Playback position — drag to seek within the current track",
            .onDragEnd = [this] {
              if (m_progressBar != nullptr && m_playback.totalSeconds > 0.0) {
                if (m_playbackWorker != nullptr) {
                  m_playbackWorker->seekCurrent(m_playback.totalSeconds * (m_progressBar->value() / 1000.0));
                }
              }
            },
        }));
        progressRow->addChild(ui::label({
            .out = &m_durationLabel,
            .text = formatTime(barTotal),
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .minWidth = 36.0F,
            .maxLines = 1,
        }));
        center->addChild(std::move(progressRow));
        centerZone->addChild(std::move(center));
        bar->addChild(std::move(centerZone));

        // Right zone: secondary controls (repeat, shuffle, consume,
        // volume), then the Queue button.
        auto rightZone = ui::row({
            .align = FlexAlign::Center,
            .justify = FlexJustify::End,
            .gap = 8.0F,
            .flexGrow = 1.0F,
        });
        rightZone->addChild(ui::button({
            .out = &m_repeatButton,
            .glyph = "repeat",
            .variant = ButtonVariant::Ghost,
            .tooltip = "Repeat — click to change the repeat mode",
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .onClick = [this] {
              if (m_playbackWorker != nullptr) {
                m_playbackWorker->setRepeatMode((repeatModeOf(m_playback) + 1) % 4);
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        rightZone->addChild(ui::button({
            .out = &m_shuffleButton,
            .glyph = "arrows-shuffle",
            .variant = ButtonVariant::Ghost,
            .tooltip = "Shuffle — play tracks in random order; click to toggle",
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .onClick = [this] {
              if (m_playbackWorker != nullptr) {
                m_playbackWorker->setShuffle(!m_playback.random);
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        rightZone->addChild(ui::button({
            .out = &m_consumeButton,
            .glyph = "recycle",
            .variant = ButtonVariant::Ghost,
            .tooltip = "Consume — remove played tracks from the queue; click to toggle",
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .onClick = [this] {
              if (m_playbackWorker != nullptr) {
                m_playbackWorker->setConsume(m_playback.consume == 0);
              }
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        // No volume button: loudness is controlled per-app in the
        // system mixer (PipeWire), not duplicated in the player.
        // Audio outputs ("devices"): click-toggle popup above the bar
        // with independent per-output switches (see showOutputsPopup).
        rightZone->addChild(ui::button({
            .out = &m_outputsButton,
            .glyph = "device-speaker",
            .glyphSize = 18.0F,
            .variant = ButtonVariant::Ghost,
            .tooltip = "Audio outputs — choose where playback sounds; click to toggle",
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .onClick = [this] { toggleOutputsPopup(); },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        rightZone->addChild(ui::button({
            .out = &m_lyricsButton,
            .glyph = "article",
            .glyphSize = 18.0F,
            .variant = ButtonVariant::Ghost,
            .tooltip = "Lyrics — show synchronized lyrics for the current track",
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .styleRadius = Style::radiusMd,
            .onClick = [this] { toggleLyricsView(); },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        rightZone->addChild(ui::button({
            .out = &m_queueButton,
            .glyph = "list-numbers",
            .glyphSize = 18.0F,
            .selected = m_page == Page::Queue,
            .variant = ButtonVariant::Ghost,
            .tooltip = "Queue — show the upcoming tracks; click again to close",
            .minWidth = 36.0F,
            .minHeight = 36.0F,
            .styleRadius = Style::radiusMd,
            .onClick = [this] { toggleQueueView(); },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        bar->addChild(std::move(rightZone));
        playbackWrap->addChild(std::move(bar));
        Node* wrapRaw = playbackWrap.get();
        main->addChild(std::move(playbackWrap));
        m_playbackBarNode = wrapRaw;
    }

    // Sync widget contents before layout so measured sizes include
    // real texts (sidebar status/stats, bar labels); syncing after
    // layout left them stale-sized until an unrelated relayout.
    syncPlaybackBar();
    refreshStatusLabels();

    main->setSize(w, h);
    main->layout(*m_renderer);
    syncSidebarHandle();
    m_sceneRoot->addChild(std::move(main));

    if (m_globalSearchOpen) {
      auto overlay = ui::column({
          .align = FlexAlign::Center,
          .justify = FlexJustify::Center,
          .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
          .width = w,
          .height = h,
      });
      auto panel = ui::column({
          .align = FlexAlign::Stretch,
          .gap = 10.0F,
          .width = 640.0F,
          .configure = [](Flex& flex) {
            flex.setPadding(16.0F, 16.0F, 12.0F, 16.0F);
            flex.setRadius(Style::radiusLg);
            flex.setFill(colorSpecFromRole(ColorRole::SurfaceContainerHigh));
            flex.setBorder(colorSpecFromRole(ColorRole::OutlineVariant), 1.0F);
          },
      });
      panel->addChild(ui::input({
          .out = &m_globalSearchInput,
          .value = m_globalQuery,
          .placeholder = "Search artists, albums, tracks, playlists…",
          .clearButtonEnabled = true,
          .onChange = [this](const std::string& text) {
            m_globalQuery = text;
            m_searchSelection = 0;
            queueGlobalSearchApply();
          },
      }));
      auto resultsScroll = ui::scrollView({
          .state = &m_globalSearchScrollState,
          .height = 420.0F,
      });
      ScrollView* resultsScrollRaw = resultsScroll.get();
      m_searchResultsBox = static_cast<Flex*>(resultsScrollRaw->content()->addChild(ui::column({
          .align = FlexAlign::Stretch,
          .gap = 2.0F,
      })));
      panel->addChild(std::move(resultsScroll));
      overlay->addChild(std::move(panel));
      auto overlayArea = ui::inputArea({
          .width = w,
          .height = h,
          .onClick = [this](const InputArea::PointerData&) { closeGlobalSearch(); },
          .configure = [](InputArea& area) { area.setTabStop(false); },
      });
      InputArea* overlayAreaRaw = overlayArea.get();
      overlayAreaRaw->addChild(std::move(overlay));
      m_sceneRoot->addChild(std::move(overlayArea));
      overlayAreaRaw->layout(*m_renderer);
      rebuildSearchResultsPanel();
    }

    if (m_settingsDialogOpen) {
      const float settingsPanelWidth = std::min(940.0F, std::max(320.0F, w - 80.0F));
      const float settingsPanelHeight = std::min(660.0F, std::max(320.0F, h - 80.0F));
      auto overlay = ui::column({
          .align = FlexAlign::Center,
          .justify = FlexJustify::Center,
          .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
          .width = w,
          .height = h,
      });
      auto panel = ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceMd,
          .fill = colorSpecFromRole(ColorRole::Surface),
          .width = settingsPanelWidth,
          .height = settingsPanelHeight,
          .configure = [](Flex& flex) {
            flex.setPadding(Style::spaceMd, Style::spaceMd, Style::spaceMd, Style::spaceMd);
            flex.setRadius(Style::radiusLg);
            flex.setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
          },
      });
      m_settingsTitle = nullptr;
      m_settingsResetButton = nullptr;
      auto dialogHeader = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
      dialogHeader->addChild(ui::glyph({
          .glyph = "settings",
          .color = colorSpecFromRole(ColorRole::Primary),
      }));
      dialogHeader->addChild(ui::label({
          .out = &m_settingsTitle,
          .text = "Settings",
          .fontSize = Style::fontSizeTitle,
          .fontWeight = FontWeight::SemiBold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
          .flexGrow = 1.0F,
          .configure = [](Label& label) { label.setUseMarkup(false); },
      }));
      dialogHeader->addChild(ui::button({
          .out = &m_settingsResetButton,
          .text = "Reset All Settings",
          .glyph = "refresh",
          .variant = ButtonVariant::Default,
          .tooltip = "Reset appearance settings to defaults",
          .minHeight = Style::controlHeightSm,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { onSettingsResetClicked(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      if (m_settingsResetButton != nullptr) {
        m_settingsResetButton->setOnLeave([this] { disarmSettingsReset(); });
      }
      dialogHeader->addChild(ui::button({
          .glyph = "x",
          .glyphSize = Style::baseGlyphSize,
          .controlHeight = 24.0F,
          .variant = ButtonVariant::Ghost,
          .tooltip = "Close (Esc)",
          .padding = Style::spaceXs,
          .width = 24.0F,
          .onClick = [this] { closeSettingsDialog(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      panel->addChild(std::move(dialogHeader));
      panel->addChild(ui::separator({}));
      const std::string serverText = m_playback.serverPort > 0
          ? std::format("{}:{}", m_playback.serverHost, m_playback.serverPort)
          : (m_playback.serverHost.empty() ? "—" : m_playback.serverHost);
      const std::string versionText = m_playback.serverVersion.empty() ? "—" : m_playback.serverVersion;
      if (m_settingsSection < 0 || m_settingsSection > 5) {
        m_settingsSection = 0;
      }

      // Luciole-style settings: navigation rail + section pages of
      // titled cards. Pages/cards/rows are registered for in-place
      // search filtering (applySettingsSearch); section switches and
      // search changes never rebuild the scene.
      m_settingsSearchRows.clear();
      m_settingsCards.clear();
      m_settingsPages.clear();
      m_settingsHeadings.clear();
      m_settingsNavButtons.clear();
      m_settingsSearchInput = nullptr;
      m_settingsResetArmed = false;
      m_streamPortInput = nullptr;
      m_streamPathInput = nullptr;
      m_settingsNoResults = nullptr;
      m_settingsBodyScroll = nullptr;


      auto layoutRow = ui::row({.align = FlexAlign::Stretch, .gap = Style::spaceMd, .flexGrow = 1.0F});
      Flex* layoutRaw = layoutRow.get();

      auto navColumn = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm, .width = 192.0F});
      Flex* navRaw = navColumn.get();
      navRaw->addChild(ui::input({
          .out = &m_settingsSearchInput,
          .value = m_settingsQuery,
          .placeholder = "Search settings…",
          .clearButtonEnabled = true,
          .width = 192.0F,
          .height = Style::controlHeight,
          .onChange = [this](const std::string& text) {
            m_settingsQuery = text;
            applySettingsSearch();
            if (m_surface != nullptr) {
              m_surface->requestLayout();
            }
          },
      }));
      auto navScroll = ui::scrollView({.flexGrow = 1.0F});
      Flex* navContent = static_cast<Flex*>(navScroll->content()->addChild(ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceXs,
      })));
      navRaw->addChild(std::move(navScroll));
      layoutRaw->addChild(std::move(navColumn));
      layoutRaw->addChild(ui::box({.fill = colorSpecFromRole(ColorRole::OutlineVariant), .width = Style::borderWidth}));

      auto bodyScroll = ui::scrollView({
          .out = &m_settingsBodyScroll,
          .state = &m_settingsScrollState,
          .fillWidth = true,
          .flexGrow = 1.0F,
      });
      Flex* body = static_cast<Flex*>(bodyScroll->content()->addChild(ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceLg,
          // Explicit width so cards fill the pane (scroll content would
          // otherwise shrink-wrap to the widest card): panel width minus
          // dialog padding, nav column, gap and separator.
          .width = std::max(320.0F, settingsPanelWidth - 229.0F),
      })));
      body->addChild(ui::label({
          .out = &m_settingsNoResults,
          .text = "No results.",
          .fontSize = Style::fontSizeBody,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .visible = false,
          .participatesInLayout = false,
      }));
      layoutRaw->addChild(std::move(bodyScroll));

      int currentPage = -1;
      int currentCard = -1;
      std::vector<std::string> sectionTitles;
      const auto section = [&, this](const char* title, const char* glyph) {
        const int index = static_cast<int>(m_settingsPages.size());
        currentPage = index;
        sectionTitles.push_back(title);
        Button* navButton = nullptr;
        navContent->addChild(ui::button({
            .out = &navButton,
            .text = title,
            .glyph = glyph,
            .controlHeight = Style::controlHeightSm,
            .contentAlign = ButtonContentAlign::Start,
            .variant = ButtonVariant::Ghost,
            .paddingH = Style::spaceSm,
            .gap = Style::spaceSm,
            .onClick = [this, index] { selectSettingsSection(index); },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        m_settingsNavButtons.push_back(navButton);
        auto page = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm});
        Flex* pageRaw = page.get();
        auto heading = ui::row({
            .align = FlexAlign::Center,
            .gap = Style::spaceSm,
            .visible = false,
            .participatesInLayout = false,
        });
        heading->addChild(ui::glyph({
            .glyph = glyph,
            .glyphSize = Style::fontSizeTitle,
            .color = colorSpecFromRole(ColorRole::Primary),
        }));
        heading->addChild(ui::label({
            .text = title,
            .fontSize = Style::fontSizeTitle,
            .fontWeight = FontWeight::Bold,
            .color = colorSpecFromRole(ColorRole::Primary),
        }));
        m_settingsHeadings.push_back(static_cast<Flex*>(heading.get()));
        pageRaw->addChild(std::move(heading));
        m_settingsPages.push_back(pageRaw);
        body->addChild(std::move(page));
      };
      const auto card = [&, this](const char* title) -> Flex* {
        auto cardFlex = ui::column({
            .align = FlexAlign::Stretch,
            .gap = Style::spaceSm,
            .configure = [](Flex& container) {
              container.setCardStyle();
              container.setFill(colorSpecFromRole(ColorRole::SurfaceContainerLow));
            },
        });
        Flex* cardRaw = cardFlex.get();
        if (title[0] != '\0') {
          auto heading = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
          heading->addChild(ui::label({
              .text = title,
              .fontSize = Style::fontSizeTitle,
              .fontWeight = FontWeight::Bold,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .flexGrow = 1.0F,
          }));
          cardRaw->addChild(std::move(heading));
        }
        auto cardBody = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm});
        Flex* cardBodyRaw = cardBody.get();
        cardRaw->addChild(std::move(cardBody));
        currentCard = static_cast<int>(m_settingsCards.size());
        m_settingsCards.push_back({cardRaw, currentPage});
        m_settingsPages[static_cast<std::size_t>(currentPage)]->addChild(std::move(cardFlex));
        return cardBodyRaw;
      };
      const auto rowCopy = [](const char* title, const char* subtitle) -> std::unique_ptr<Node> {
        auto titleLabel = ui::label({
            .text = title,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::SemiBold,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 2,
            .flexGrow = 1.0F,
        });
        if (subtitle == nullptr || subtitle[0] == '\0') {
          return titleLabel;
        }
        return ui::column(
            {.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F}, std::move(titleLabel),
            ui::label({
                .text = subtitle,
                .fontSize = Style::fontSizeCaption,
                .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                .maxLines = 3,
            })
        );
      };
      const auto endControl = [](std::unique_ptr<Node> control) {
        return ui::row({.justify = FlexJustify::End, .width = 180.0F}, std::move(control));
      };
      const auto settingsRow = [&, this](Flex* parent, const char* title, const char* subtitle,
                                         std::unique_ptr<Node> control) {
        auto row = ui::row(
            {.align = FlexAlign::Center,
             .gap = 8.0F,
             .paddingV = 2.0F,
             .minHeight = Style::controlHeight},
            rowCopy(title, subtitle), std::move(control)
        );
        Flex* rowRaw = static_cast<Flex*>(row.get());
        const std::string pageTitle = currentPage >= 0 && currentPage < static_cast<int>(sectionTitles.size())
            ? sectionTitles[static_cast<std::size_t>(currentPage)]
            : "";
        registerSettingsRow(rowRaw, currentCard, currentPage,
                            std::format("{} {} {}", pageTitle, title, subtitle == nullptr ? "" : subtitle));
        parent->addChild(std::move(row));
        return rowRaw;
      };
      const auto settingsCaption = [&, this](Flex* parent, const char* text) {
        auto label = ui::label({
            .text = text,
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        });
        Label* labelRaw = label.get();
        const std::string pageTitle = currentPage >= 0 && currentPage < static_cast<int>(sectionTitles.size())
            ? sectionTitles[static_cast<std::size_t>(currentPage)]
            : "";
        registerSettingsRow(labelRaw, currentCard, currentPage, std::format("{} {}", pageTitle, text));
        parent->addChild(std::move(label));
      };
      const auto valueControl = [&](const std::string& text) {
        // maxWidth + ellipsize keep long values (addresses, URLs,
        // errors) inside the 180px end column instead of overflowing
        // past the card edge.
        return endControl(ui::label({
            .text = text,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxWidth = 180.0F,
            .maxLines = 1,
            .textAlign = TextAlign::End,
            .ellipsize = TextEllipsize::End,
        }));
      };
      const auto toggleControl = [&](bool checked, const std::function<void(bool)>& onChange) {
        return endControl(ui::toggle({.checkedImmediate = checked, .onChange = onChange}));
      };

      const MpdEndpoint& effectiveEndpoint = m_mpdEndpoint.endpoint;
      const std::string shownServer = m_browseKind == BackendKind::Mpd && serverText != "—"
          ? serverText
          : displayMpdEndpoint(effectiveEndpoint);
      const char* endpointSource = m_mpdEndpoint.source == MpdEndpointSource::Environment
          ? "From MPD_HOST / MPD_PORT (environment overrides the saved value)."
          : m_mpdEndpoint.source == MpdEndpointSource::Gui
              ? "Saved in Sirinia — change it any time below."
              : "Default (localhost:6600) — not configured yet.";
      section("Source", "server");
      {
        Flex* cardBody = card("Music sources");
        const auto sourceRow = [&](BackendKind kind, const char* title, const std::string& subtitle,
                                   const char* glyph) {
          const std::string state = kind == m_browseKind     ? "Browsing"
              : sourceConfigured(kind)                       ? "Configured"
                                                             : "Not configured";
          settingsRow(cardBody, title, subtitle.c_str(), valueControl(state));
          (void)glyph;
        };
        sourceRow(BackendKind::Mpd, "MPD server",
                  std::format("{} — {}", shownServer, endpointSource), "server");
        sourceRow(BackendKind::Local, "Local music folder", m_localMusicDir, "folder");
        if (debugModeEnabled()) {
          sourceRow(BackendKind::Mock, "Demo library", "Built-in demo tracks (no server, no audio)", "music");
        }
        settingsRow(
            cardBody, "Setup wizard",
            "Re-run first-run setup to enable/disable sources and set their connections.",
            endControl(ui::button({
                .text = "Open wizard",
                .glyph = "server",
                .tooltip = "Open the first-run setup wizard",
                .minHeight = Style::controlHeightSm,
                .styleRadius = Style::radiusMd,
                .onClick = [this] { openOnboarding(); },
                .configure = [](Button& button) { button.setTabStop(false); },
            })));
        settingsCaption(cardBody,
                        "Switch the browsing source with the selector at the top right of the library. "
                        "Each source keeps its own catalog; playback continues from its own source until "
                        "you play something from the browsed one.");
        {
          // Health check for the external player: it makes local
          // HTTP-stream listening (MPD source) and all local-file
          // playback (Local source) work at all.
          const std::string mpvPath = mpvExecutablePath();
          const bool mpvUnavailable = m_browseKind == BackendKind::Mpd && m_streamPlayer != nullptr &&
              m_streamPlayer->unavailable();
          const std::string mpvText = mpvUnavailable        ? "Unavailable (failed to start)"
                                      : mpvPath.empty()     ? "Not installed"
                                      : std::format("Installed — {}", mpvPath);
          settingsRow(cardBody, "Local player (mpv)",
                      "External player used for local audio (HTTP stream listening and "
                      "local-file playback). Optional — Sirinia runs fully without it.",
                      valueControl(mpvText));
        }
      }
      {
        Flex* cardBody = card("MPD");
        const bool mpdConnected = m_playbackKind == BackendKind::Mpd
            ? m_playback.connected
            : (m_browseKind == BackendKind::Mpd && m_library.connected);
        const std::string mpdStatusText = mpdConnected        ? "Connected"
            : !sourceConfigured(BackendKind::Mpd)             ? "Not configured"
            : m_playbackKind == BackendKind::Mpd && !m_playback.error.empty() ? m_playback.error
            : m_browseKind == BackendKind::Mpd && !m_library.error.empty()    ? m_library.error
                                                                              : "Not connected";
        settingsRow(cardBody, "Status", mpdConnected ? "MPD server connection." : "", valueControl(mpdStatusText));
        settingsRow(cardBody, "Server", endpointSource, valueControl(shownServer));
        {
          // Inline connection editor: one connection-string field
          // (host:port or socket path) + password, with separate
          // Test (non-destructive probe) and Apply (save + reconnect,
          // enabled only for the exact values that just passed).
          const bool testedNow = connectionCandidateTested();
          const bool probeBusy = m_connProbeAwaiting || m_connApplyAwaiting;
          std::string messageText;
          bool messageIsError = false;
          if (probeBusy || testedNow) {
            messageText = m_connMessage;
            messageIsError = m_connMessageIsError;
          } else if (m_connTestedValid) {
            messageText = "Connection changed — test again before applying.";
          } else if (!m_connMessage.empty()) {
            messageText = m_connMessage;
            messageIsError = m_connMessageIsError;
          }
          auto block = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceXs, .paddingV = 2.0F});
          Flex* blockRaw = static_cast<Flex*>(block.get());
          block->addChild(ui::label({
              .text = "Connection",
              .fontSize = Style::fontSizeBody,
              .fontWeight = FontWeight::SemiBold,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .maxLines = 1,
          }));
          block->addChild(ui::label({
              .text = "One connection string: host:port, or a Unix socket path "
                      "(empty = localhost:6600). Test it first, then Apply to switch.",
              .fontSize = Style::fontSizeCaption,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .maxLines = 2,
          }));
          auto connectionRow = ui::row({.align = FlexAlign::Center, .gap = 8.0F});
          connectionRow->addChild(ui::input({
              .out = &m_connInput,
              .value = m_connText,
              .placeholder = "localhost:6600 — or /run/user/1000/mpd/socket",
              .height = Style::controlHeight,
              .flexGrow = 1.0F,
              .onChange = [this](const std::string& text) { m_connText = text; },
              .onSubmit = [this](const std::string& text) {
                m_connText = text;
                testConnectionCandidate();
              },
          }));
          block->addChild(std::move(connectionRow));
          auto passwordRow = ui::row({.align = FlexAlign::Center, .gap = 8.0F});
          passwordRow->addChild(ui::input({
              .out = &m_connPasswordInput,
              .value = m_connPassword,
              .placeholder = "Password (optional)",
              .passwordMode = true,
              .height = Style::controlHeight,
              .flexGrow = 1.0F,
              .onChange = [this](const std::string& text) { m_connPassword = text; },
              .onSubmit = [this](const std::string& text) {
                m_connPassword = text;
                testConnectionCandidate();
              },
          }));
          passwordRow->addChild(ui::button({
              .text = m_connProbeAwaiting ? "Testing…" : "Test connection",
              .glyph = "server",
              .enabled = !probeBusy,
              .tooltip = "Probe this address with a temporary connection — "
                         "changes nothing yet",
              .minHeight = Style::controlHeight,
              .styleRadius = Style::radiusMd,
              .onClick = [this] { testConnectionCandidate(); },
              .configure = [](Button& button) { button.setTabStop(false); },
          }));
          passwordRow->addChild(ui::button({
              .text = m_connApplyAwaiting ? "Connecting…" : "Apply",
              .glyph = "check",
              .enabled = testedNow && !probeBusy,
              .variant = ButtonVariant::Primary,
              .tooltip = testedNow ? "Save this connection and connect now"
                                   : "Enabled after a successful test of the current values",
              .minHeight = Style::controlHeight,
              .styleRadius = Style::radiusMd,
              .onClick = [this] { applyConnectionCandidate(); },
              .configure = [](Button& button) { button.setTabStop(false); },
          }));
          block->addChild(std::move(passwordRow));
          if (!messageText.empty()) {
            block->addChild(ui::label({
                .text = messageText,
                .fontSize = Style::fontSizeCaption,
                .fontWeight = FontWeight::Medium,
                .color = colorSpecFromRole(messageIsError ? ColorRole::Error : ColorRole::Primary),
                .maxLines = 2,
            }));
          }
          if (m_mpdEndpoint.source == MpdEndpointSource::Environment) {
            block->addChild(ui::label({
                .text = "Note: MPD_HOST / MPD_PORT are set in your environment and override the "
                        "saved value until they are unset.",
                .fontSize = Style::fontSizeCaption,
                .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                .maxLines = 2,
            }));
          }
          registerSettingsRow(blockRaw, currentCard, currentPage,
                              "MPD Connection host port password socket test apply connect");
          cardBody->addChild(std::move(block));
        }
        settingsRow(cardBody, "Stream port",
                    "Port of the server's httpd/shout output in its mpd.conf "
                    "(mpd.streamPort). Press Enter to save.",
                    endControl(ui::input({
                        .out = &m_streamPortInput,
                        .value = m_streamPortText,
                        .placeholder = "8000",
                        .width = 170.0F,
                        .height = Style::controlHeight,
                        .onChange = [this](const std::string& text) { m_streamPortText = text; },
                        .onSubmit = [this](const std::string& text) { commitStreamPort(text); },
                        .submitOnFocusLoss = true,
                    })));
        settingsRow(cardBody, "Stream path",
                    "Client-side path appended to the stream URL hint "
                    "(mpd.streamPath). Press Enter to save.",
                    endControl(ui::input({
                        .out = &m_streamPathInput,
                        .value = m_streamPathText,
                        .placeholder = "mpd.flac",
                        .width = 170.0F,
                        .height = Style::controlHeight,
                        .onChange = [this](const std::string& text) { m_streamPathText = text; },
                        .onSubmit = [this](const std::string& text) { commitStreamPath(text); },
                        .submitOnFocusLoss = true,
                    })));
        {
          const bool hasStreamOutput =
              std::ranges::any_of(m_audioOutputs, [](const AudioOutputInfo& output) {
                return isStreamOutputPlugin(output.plugin);
              });
          const auto streamUrl = streamUrlHint(effectiveEndpoint, m_streamPort, m_streamPath);
          const std::string streamUrlText =
              streamUrl.has_value() ? *streamUrl
                                    : hasStreamOutput ? "— (socket endpoint)"
                                                      : "No stream output on the server";
          settingsRow(cardBody, "HTTP stream URL",
                      "Built from the endpoint host plus the stream port/path above. "
                      "The server's mpd.conf decides the real listener — this is a hint, not discovery.",
                      // Wider than the usual 180px value column (URLs
                      // are long), still capped + ellipsized so it can
                      // never overflow the card.
                      ui::label({
                          .text = streamUrlText,
                          .fontSize = Style::fontSizeBody,
                          .fontWeight = FontWeight::Medium,
                          .color = colorSpecFromRole(ColorRole::OnSurface),
                          .maxWidth = 300.0F,
                          .maxLines = 1,
                          .textAlign = TextAlign::End,
                          .ellipsize = TextEllipsize::End,
                      }));
        }
        settingsRow(cardBody, "Play stream locally",
                    (mpvExecutablePath().empty()
                         ? "Play the server's HTTP stream (httpd output) on this machine via mpv. "
                           "Needs a stream output enabled on the server (devices popup in the playback bar) — "
                           "Sirinia never toggles server outputs automatically. "
                           "Note: mpv is not installed on this machine, so this cannot play yet."
                         : "Play the server's HTTP stream (httpd output) on this machine via mpv. "
                           "Needs a stream output enabled on the server (devices popup in the playback bar) — "
                           "Sirinia never toggles server outputs automatically."),
                    toggleControl(m_localStreamPlayback,
                                  [this](bool value) { setLocalStreamPlaybackEnabled(value); }));
        if (!m_streamSettingsError.empty()) {
          settingsCaption(cardBody, m_streamSettingsError.c_str());
        }
        settingsRow(cardBody, "MPD version", "", valueControl(versionText));
      }
      {
        Flex* cardBody = card("Local music");
        settingsRow(cardBody, "Music folder",
                    "Folder scanned for audio files (empty = ~/Music). Press Enter to save and rescan, "
                    "or pick it with the system file browser.",
                    ui::row({
                        .gap = 8.0F,
                        .width = 320.0F,
                    },
                    ui::input({
                        .out = &m_localDirInput,
                        .value = m_localDirText,
                        .placeholder = "~/Music",
                        .height = Style::controlHeight,
                        .flexGrow = 1.0F,
                        .onChange = [this](const std::string& entered) { m_localDirText = entered; },
                        .onSubmit = [this](const std::string& entered) { commitLocalMusicDir(entered); },
                        .submitOnFocusLoss = true,
                    }),
                    ui::button({
                        .text = "Browse…",
                        .glyph = "folder",
                        .tooltip = "Choose the music folder with the system file browser",
                        .minHeight = Style::controlHeight,
                        .styleRadius = Style::radiusMd,
                        .onClick = [this] {
                          m_folderChooser.chooseDirectory(
                              "Choose your music folder", m_localMusicDir, [this](const std::string& path) {
                                if (!path.empty()) {
                                  commitLocalMusicDir(path);
                                }
                              });
                        },
                        .configure = [](Button& button) { button.setTabStop(false); },
                    })));
        if (!m_localDirError.empty()) {
          settingsCaption(cardBody, m_localDirError.c_str());
        }
      }
      {
        Flex* cardBody = card("Music library");
        const char* updateText = m_databaseUpdateState == DatabaseUpdateState::Running ? "Updating music database…"
            : m_databaseUpdateState == DatabaseUpdateState::Done ? "Last database update completed; library reloaded."
                                                                : "No database update run this session.";
        settingsRow(cardBody, "Database update", updateText,
                    endControl(ui::button({
                        .text = "Rescan library",
                        .glyph = "refresh",
                        .enabled = m_databaseUpdateState != DatabaseUpdateState::Running &&
                            (m_library.connected || m_library.mock) && m_backendCapabilities.rescan,
                        .variant = ButtonVariant::Primary,
                        .tooltip = "Rescan music library — re-read the active source's music files",
                        .minHeight = Style::controlHeightSm,
                        .styleRadius = Style::radiusMd,
                        .onClick = [this] {
                          if (m_worker != nullptr) {
                            m_worker->startRescan();
                          }
                        },
                        .configure = [](Button& button) { button.setTabStop(false); },
                    })));
      }

      section("Appearance", "palette");
      {
        Flex* cardBody = card("Theme");
        const int modeIndex = m_appearanceMode == "noctalia" ? 1
            : m_appearanceMode == "pollen"                   ? 2
            : m_appearanceMode == "system"                   ? 3
            : m_appearanceMode == "builtin"                  ? 4
            : m_appearanceMode == "custom"                   ? 5
                                                             : 0;
        settingsRow(cardBody, "Color scheme",
                    "Automatic follows the palette source's light/dark mode (in System mode: the desktop "
                    "preference); Dark and Light force the scheme for every palette mode.",
                    endControl(ui::select({
                        .options = std::vector<std::string>{"Automatic", "Dark", "Light"},
                        .selectedIndex = static_cast<std::size_t>(m_appearanceScheme == "dark"   ? 1
                                                                       : m_appearanceScheme == "light" ? 2
                                                                                                       : 0),
                        .fontSize = Style::fontSizeCaption,
                        .width = 180.0F,
                        .onSelectionChanged = [this](std::size_t index, std::string_view) {
                          setAppearanceScheme(index == 1 ? "dark" : index == 2 ? "light" : "auto");
                        },
                    })));
        settingsRow(cardBody, "Color mode",
                    "Shell (auto) follows the running desktop shell — Pollen or Noctalia; System follows "
                    "the desktop light/dark setting. Builtin shows its palette picker; Custom shows key colors below.",
                    endControl(ui::select({
                        .options = std::vector<std::string>{"Shell (auto)", "Noctalia", "Pollen", "System", "Builtin", "Custom"},
                        .selectedIndex = static_cast<std::size_t>(modeIndex),
                        .fontSize = Style::fontSizeCaption,
                        .width = 180.0F,
                        .onSelectionChanged = [this](std::size_t index, std::string_view) {
                          setAppearanceMode(index == 1   ? "noctalia"
                                            : index == 2 ? "pollen"
                                            : index == 3 ? "system"
                                            : index == 4 ? "builtin"
                                            : index == 5 ? "custom"
                                                         : "auto");
                        },
                    })));
        if (m_appearanceMode == "builtin") {
          const std::vector<std::string> names = builtinPaletteNames();
          int builtinIndex = 0;
          for (int i = 0; i < static_cast<int>(names.size()); ++i) {
            if (names[static_cast<std::size_t>(i)] == m_appearanceBuiltin) {
              builtinIndex = i;
            }
          }
          settingsRow(cardBody, "Builtin palette",
                      "Built-in palette shared with the shells; light/dark follow the color scheme above.",
                      endControl(ui::select({
                          .options = names,
                          .selectedIndex = static_cast<std::size_t>(builtinIndex),
                          .fontSize = Style::fontSizeCaption,
                          .width = 180.0F,
                          .onSelectionChanged = [this, names](std::size_t index, std::string_view) {
                            if (index < names.size()) {
                              setAppearanceBuiltin(names[index]);
                            }
                          },
                      })));
        }
        if (m_appearanceMode == "custom") {
          // Key-color editor: fields only stage hex text — nothing
          // applies until Preview (temporary, revertible via the bar
          // below) or Apply (persisted). The swatch button opens a
          // color palette grid; the placeholder shows the role's
          // current palette color, an empty field clears its override.
          const auto roles = customColorRoles();
          const auto hexOf = [](const Color& color) {
            const auto channel = [](float value) {
              return static_cast<int>(std::clamp(value, 0.0F, 1.0F) * 255.0F + 0.5F);
            };
            char hex[16];
            std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", channel(color.r), channel(color.g), channel(color.b));
            return std::string(hex);
          };
          const auto labelOf = [&roles](ColorRole role) {
            for (const auto& def : roles) {
              if (def.role == role) {
                return std::string(def.label);
              }
            }
            return std::string{"color"};
          };
          const std::string baseCaption = m_appearanceCustom.empty()
              ? "Base palette: baseline (no file imported below). Scheme Automatic follows the running "
                "shell's light/dark mode."
              : "Base palette: the imported file below; these fields override individual roles.";
          settingsCaption(cardBody, baseCaption.c_str());
          static constexpr char const* kRoleHints[] = {
              "Buttons, highlights and the play button",
              "Secondary accents and badges",
              "Supporting accents",
              "Destructive actions and errors",
              "Window background",
              "Text on the background",
          };
          for (std::size_t i = 0; i < roles.size(); ++i) {
            const auto& def = roles[i];
            const auto stagedIt = m_customStaged.find(def.role);
            const auto storedIt = m_customColors.find(def.role);
            const std::string initial = stagedIt != m_customStaged.end() ? stagedIt->second
                : storedIt != m_customColors.end() ? storedIt->second
                                                   : std::string{};
            Color swatch = colorForRole(def.role);
            if (!initial.empty()) {
              Color parsed;
              if (tryParseHexColor(initial, parsed)) {
                swatch = parsed;
              }
            }
            auto controls = ui::row({.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = 8.0F, .width = 320.0F});
            Button::ButtonPalette swatchPalette;
            swatchPalette.borderWidth = 1.0F;
            const ColorSpec swatchSpec = fixedColorSpec(swatch);
            const ColorSpec swatchBorder = colorSpecFromRole(ColorRole::OutlineVariant);
            for (auto* state : {&swatchPalette.normal, &swatchPalette.hover, &swatchPalette.pressed,
                                &swatchPalette.disabled}) {
              state->bg = swatchSpec;
              state->border = swatchBorder;
              state->label = swatchSpec;
            }
            controls->addChild(ui::button({
                .customPalette = swatchPalette,
                .tooltip = "Pick a color",
                .minWidth = 30.0F,
                .minHeight = 30.0F,
                .padding = 0.0F,
                .width = 30.0F,
                .height = 30.0F,
                .onClick =
                    [this, role = def.role]() {
                      m_customStaged = captureCustomColorFields();
                      m_colorPickerRole = m_colorPickerRole.has_value() && *m_colorPickerRole == role
                          ? std::nullopt
                          : std::optional<ColorRole>(role);
                      requestRebuild();
                    },
                .configure = [](Button& button) { button.setTabStop(false); },
            }));
            controls->addChild(ui::input({
                .out = &m_customColorInputs[i],
                .value = initial,
                .placeholder = hexOf(colorForRole(def.role)),
                .width = 150.0F,
                .height = Style::controlHeight,
                .onSubmit = [this](const std::string&) { previewCustomColorFields(); },
            }));
            settingsRow(cardBody, def.label,
                        i < sizeof(kRoleHints) / sizeof(kRoleHints[0]) ? kRoleHints[i] : "", std::move(controls));
          }
          if (m_colorPickerRole.has_value()) {
            static constexpr const char* kSwatches[] = {
                "#F44336", "#E91E63", "#9C27B0", "#673AB7", "#3F51B5", "#2196F3", "#03A9F4", "#00BCD4",
                "#009688", "#4CAF50", "#8BC34A", "#CDDC39", "#FFEB3B", "#FFC107", "#FF9800", "#FF5722",
                "#795548", "#9E9E9E", "#607D8B", "#000000", "#FFFFFF", "#B71C1C", "#880E4F", "#4A148C",
                "#1A237E", "#0D47A1", "#006064", "#004D40", "#1B5E20", "#33691E", "#F57F17", "#E65100",
                "#4E342E", "#212121", "#616161", "#EEEEEE",
            };
            auto grid = ui::row({.justify = FlexJustify::End, .wrap = true, .gap = 6.0F, .width = 320.0F});
            for (const char* hexText : kSwatches) {
              Color color;
              if (!tryParseHexColor(hexText, color)) {
                continue;
              }
              Button::ButtonPalette palette;
              palette.borderWidth = 1.0F;
              const ColorSpec spec = fixedColorSpec(color);
              const ColorSpec border = colorSpecFromRole(ColorRole::OutlineVariant);
              for (auto* state : {&palette.normal, &palette.hover, &palette.pressed, &palette.disabled}) {
                state->bg = spec;
                state->border = border;
                state->label = spec;
              }
              const std::string hex = hexText;
              grid->addChild(ui::button({
                  .customPalette = palette,
                  .tooltip = hex,
                  .minWidth = 26.0F,
                  .minHeight = 26.0F,
                  .padding = 0.0F,
                  .width = 26.0F,
                  .height = 26.0F,
                  .onClick =
                      [this, role = *m_colorPickerRole, hex]() {
                        auto staged = captureCustomColorFields();
                        staged[role] = hex;
                        m_customStaged = std::move(staged);
                        m_colorPickerRole.reset();
                        requestRebuild();
                      },
                  .configure = [](Button& button) { button.setTabStop(false); },
              }));
            }
            const std::string pickerHint =
                std::format("Pick a color for {} — or type a hex value in its field.", labelOf(*m_colorPickerRole));
            settingsRow(cardBody, "Color palette", pickerHint.c_str(), endControl(std::move(grid)));
          }
          {
            auto controls = ui::row({.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = 8.0F, .width = 320.0F});
            controls->addChild(ui::button({
                .text = "Preview",
                .variant = ButtonVariant::Ghost,
                .tooltip = "Show the staged colors on the canvas without saving",
                .minHeight = Style::controlHeightSm,
                .styleRadius = Style::radiusMd,
                .onClick = [this]() { previewCustomColorFields(); },
                .configure = [](Button& button) { button.setTabStop(false); },
            }));
            controls->addChild(ui::button({
                .text = "Apply",
                .variant = ButtonVariant::Default,
                .tooltip = "Save the staged colors",
                .minHeight = Style::controlHeightSm,
                .styleRadius = Style::radiusMd,
                .onClick = [this]() { applyCustomColorFields(); },
                .configure = [](Button& button) { button.setTabStop(false); },
            }));
            settingsRow(cardBody, "Preview / apply custom colors",
                        "Typing alone never changes the theme. Preview renders the staged colors "
                        "temporarily; Apply saves them. An empty field clears that role's override.",
                        std::move(controls));
          }
          if (m_customPreview.has_value()) {
            auto controls = ui::row({.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = 8.0F, .width = 320.0F});
            controls->addChild(ui::button({
                .text = "Keep changes",
                .variant = ButtonVariant::Default,
                .tooltip = "Save the previewed colors",
                .minHeight = Style::controlHeightSm,
                .styleRadius = Style::radiusMd,
                .onClick =
                    [this]() {
                      if (m_customPreview.has_value()) {
                        applyCustomColors(*m_customPreview);
                      }
                    },
                .configure = [](Button& button) { button.setTabStop(false); },
            }));
            controls->addChild(ui::button({
                .text = "Revert",
                .variant = ButtonVariant::Ghost,
                .tooltip = "Restore the applied palette",
                .minHeight = Style::controlHeightSm,
                .styleRadius = Style::radiusMd,
                .onClick = [this]() { revertCustomColors(); },
                .configure = [](Button& button) { button.setTabStop(false); },
            }));
            settingsRow(cardBody, "Preview active",
                        "The canvas shows unapplied custom colors. Keep to save them, or revert to the "
                        "applied palette.",
                        std::move(controls));
          }
        }
        if (m_appearanceMode == "custom") {
          auto controls = ui::row({.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = 8.0F, .width = 320.0F});
          controls->addChild(ui::button({
              .text = "Import…",
              .glyph = "download",
              .variant = ButtonVariant::Default,
              .tooltip = "Import a palette JSON file (shell format v1/v2/v3)",
              .minHeight = Style::controlHeightSm,
              .styleRadius = Style::radiusMd,
              .onClick = [this] {
                m_folderChooser.chooseFile("Choose a palette JSON file", (siriniaConfigDir() / "palettes").string(),
                                           [this](const std::string& path) {
                                             if (path.empty()) {
                                               return;
                                             }
                                             std::error_code ec;
                                             const std::filesystem::path destDir = siriniaConfigDir() / "palettes";
                                             std::filesystem::create_directories(destDir, ec);
                                             const std::filesystem::path dest =
                                                 destDir / std::filesystem::path(path).filename();
                                             std::filesystem::copy_file(path, dest,
                                                                        std::filesystem::copy_options::overwrite_existing, ec);
                                             if (ec) {
                                               m_appearanceNote = "Import failed: could not copy the file.";
                                               requestRebuild();
                                               return;
                                             }
                                             m_appearanceNote = "Imported palette file.";
                                             setAppearanceCustom(dest.stem().string());
                                           });
              },
              .configure = [](Button& button) { button.setTabStop(false); },
          }));
          controls->addChild(ui::button({
              .text = "Export",
              .glyph = "upload",
              .variant = ButtonVariant::Ghost,
              .tooltip = "Save the current palette as palettes/exported.json",
              .minHeight = Style::controlHeightSm,
              .styleRadius = Style::radiusMd,
              .onClick = [this] {
                struct ExportField {
                  ColorRole role;
                  Color Palette::*member;
                };
                static constexpr ExportField kFields[] = {
                    {ColorRole::Primary, &Palette::primary},
                    {ColorRole::OnPrimary, &Palette::onPrimary},
                    {ColorRole::Secondary, &Palette::secondary},
                    {ColorRole::OnSecondary, &Palette::onSecondary},
                    {ColorRole::Tertiary, &Palette::tertiary},
                    {ColorRole::OnTertiary, &Palette::onTertiary},
                    {ColorRole::Error, &Palette::error},
                    {ColorRole::OnError, &Palette::onError},
                    {ColorRole::Surface, &Palette::surface},
                    {ColorRole::OnSurface, &Palette::onSurface},
                    {ColorRole::SurfaceContainer, &Palette::surfaceContainer},
                    {ColorRole::OnSurfaceVariant, &Palette::onSurfaceVariant},
                    {ColorRole::OutlineVariant, &Palette::outlineVariant},
                    {ColorRole::Hover, &Palette::hover},
                    {ColorRole::OnHover, &Palette::onHover},
                };
                const auto channel = [](float value) {
                  return static_cast<int>(std::clamp(value, 0.0F, 1.0F) * 255.0F + 0.5F);
                };
                std::string json = "{\"version\":2,\"";
                json += isResolvedLightTheme() ? "light" : "dark";
                json += "\":{";
                bool firstField = true;
                for (const auto& field : kFields) {
                  const Color color = palette.*field.member;
                  char hex[16];
                  std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", channel(color.r), channel(color.g),
                                channel(color.b));
                  if (!firstField) {
                    json += ',';
                  }
                  json += '"';
                  json += colorRoleToken(field.role);
                  json += "\":\"";
                  json += hex;
                  json += '"';
                  firstField = false;
                }
                json += "}}";
                std::error_code ec;
                const std::filesystem::path destDir = siriniaConfigDir() / "palettes";
                std::filesystem::create_directories(destDir, ec);
                std::ofstream out(destDir / "exported.json", std::ios::binary | std::ios::trunc);
                if (!out) {
                  m_appearanceNote = "Export failed: could not write the file.";
                } else {
                  out << json << '\n';
                  m_appearanceNote = "Exported the current palette to palettes/exported.json — Import it to use it.";
                }
                requestRebuild();
              },
              .configure = [](Button& button) { button.setTabStop(false); },
          }));
          const std::string customSubtitle =
              m_appearanceCustom.empty()
                  ? "None imported — the baseline palette for the current scheme is shown. Set key "
                    "colors above, or import a palette JSON to use it as the base."
                  : std::format("Active file: {}.json — key colors above override its roles.",
                                m_appearanceCustom);
          settingsRow(cardBody, "Custom palette",
                      "Import a full palette JSON (shell format v1/v2/v3) as the base palette. "
                      "Missing roles are derived; an unreadable file falls back to the baseline.",
                      std::move(controls));
          settingsCaption(cardBody, customSubtitle.c_str());
        }
        {
          const float radiusScale = Style::cornerRadiusScale();
          settingsRow(cardBody, "Corner radius",
                      std::format("Global corner rounding scale ({:.2f}x).", radiusScale).c_str(),
                      endControl(ui::slider({
                          .minValue = 0.5,
                          .maxValue = 2.0,
                          .step = 0.05,
                          .value = radiusScale,
                          .trackHeight = 6.0F,
                          .thumbSize = 14.0F,
                          .controlHeight = 20.0F,
                          .wheelAdjustEnabled = false,
                          .width = 180.0F,
                          .tooltip = "Corner radius scale — larger means rounder corners everywhere",
                          .onValueChanged = [this](double value) { setCornerRadiusScale(value); },
                          .onDragEnd = [this] { requestRebuild(); },
                      })));
        }
        settingsRow(cardBody, "Reduce animations",
                    "Minimizes interface animation durations.",
                    toggleControl(m_reduceAnimations, [this](bool reduce) { setReduceAnimations(reduce); }));
        if (m_surface != nullptr && m_surface->supportsSSD()) {
          settingsRow(cardBody, "Force in-app window controls",
                      "Show Sirinia's own minimize / maximize / close buttons even when the compositor "
                      "provides its own decorations. Off: buttons appear only on compositors without "
                      "server-side decorations (e.g. GNOME).",
                      toggleControl(m_windowControls, [this](bool enabled) { setWindowControlsEnabled(enabled); }));
        }
        if (!m_appearanceNote.empty()) {
          settingsCaption(cardBody, m_appearanceNote.c_str());
        }
      }

      section("Keybindings", "keyboard");
      {
        Flex* cardBody = card("Shortcuts");
        struct BindRowDef {
          KeyAction action;
          const char* label;
        };
        const BindRowDef bindRows[] = {
            {KeyAction::TogglePause, "Play / pause"},
            {KeyAction::Next, "Next track"},
            {KeyAction::Previous, "Previous track"},
            {KeyAction::GlobalSearch, "Global search"},
            {KeyAction::Back, "Back / clear search"},
            {KeyAction::Undo, "Undo queue change"},
            {KeyAction::Redo, "Redo queue change"},
        };
        for (const auto& def : bindRows) {
          const KeyBinding binding = bindingFor(def.action);
          std::string description = describeBinding(binding);
          for (const auto& other : bindRows) {
            if (other.action != def.action && bindingFor(other.action) == binding) {
              description += std::format(" (conflicts with {})", other.label);
              break;
            }
          }
          const bool capturing = m_captureAction.has_value() && *m_captureAction == def.action;
          auto controls = ui::row({.gap = 8.0F});
          controls->addChild(ui::button({
              .text = capturing ? "Cancel" : "Change",
              .variant = capturing ? ButtonVariant::Primary : ButtonVariant::Default,
              .minHeight = Style::controlHeightSm,
              .styleRadius = Style::radiusMd,
              .onClick = [this, action = def.action] { beginCapture(action); },
              .configure = [](Button& button) { button.setTabStop(false); },
          }));
          controls->addChild(ui::button({
              .text = "Reset",
              .enabled = binding != defaultBindingFor(def.action),
              .variant = ButtonVariant::Ghost,
              .minHeight = Style::controlHeightSm,
              .styleRadius = Style::radiusMd,
              .onClick = [this, action = def.action] { resetBinding(action); },
              .configure = [](Button& button) { button.setTabStop(false); },
          }));
          settingsRow(cardBody, def.label, capturing ? "Press a key… (Esc cancels)" : description.c_str(),
                      endControl(std::move(controls)));
        }
        settingsRow(cardBody, "Restore all defaults", "",
                    endControl(ui::button({
                        .text = "Reset all",
                        .variant = ButtonVariant::Default,
                        .minHeight = Style::controlHeightSm,
                        .styleRadius = Style::radiusMd,
                        .onClick = [this] { resetAllBindings(); },
                        .configure = [](Button& button) { button.setTabStop(false); },
                    })));
        settingsCaption(cardBody,
                        "Bindings apply immediately and are saved. While typing in a search field, "
                        "only Global search is intercepted. Arrow keys and Enter navigate lists and "
                        "grids; Esc always closes search overlays.");
      }

      section("Network", "wifi");
      {
        Flex* cardBody = card("Artist images");
        settingsRow(cardBody, "Fetch artist photos (Deezer)",
                    "Artist photos are fetched from api.deezer.com and cached locally. "
                    "Turning this off stops all network requests; cached images remain visible.",
                    toggleControl(m_artistImagesEnabled, [this](bool value) { setArtistImagesEnabled(value); }));
      }

      section("Sidebar", "layout-sidebar");
      {
        Flex* cardBody = card("Tabs");
        static constexpr std::pair<Page, const char*> kSidebarToggles[] = {
            {Page::Albums, "Albums"},
            {Page::Artists, "Artists"},
            {Page::Tracks, "Tracks"},
            {Page::Folders, "Folders"},
            {Page::Playlists, "Playlists"},
        };
        for (const auto& [navPage, navLabel] : kSidebarToggles) {
          const bool hidden = m_hiddenNavPages.contains(navPage);
          settingsRow(cardBody, navLabel, "",
                      toggleControl(!hidden, [this, navPage](bool shown) { setNavPageHidden(navPage, !shown); }));
        }
        settingsCaption(cardBody,
                        "Hidden destinations are removed from the icon rail and the choice is saved. "
                        "Settings always stays visible.");
      }

      section("About", "info-circle");
      {
        Flex* cardBody = card("About");
        settingsRow(cardBody, "Sirinia version", "Application version (see README Versioning).",
                    valueControl(SIRINIA_VERSION));
      }

      applySettingsSearch();
      panel->addChild(std::move(layoutRow));
      overlay->addChild(std::move(panel));
      auto overlayArea = ui::inputArea({
          .width = w,
          .height = h,
          .onClick = [this](const InputArea::PointerData&) { closeSettingsDialog(); },
          .configure = [](InputArea& area) { area.setTabStop(false); },
      });
      InputArea* overlayAreaRaw = overlayArea.get();
      overlayAreaRaw->addChild(std::move(overlay));
      m_sceneRoot->addChild(std::move(overlayArea));
      overlayAreaRaw->layout(*m_renderer);
    }

    if (m_setupDialogOpen) {
      // First-launch MPD setup (reused as the connection editor from
      // Settings → MPD): shows what was found on this machine, then
      // host/port/password fields for a local or remote server.
      const float panelWidth = std::min(540.0F, std::max(320.0F, w - 80.0F));
      const float innerWidth = panelWidth - 2.0F * Style::spaceLg;
      auto overlay = ui::column({
          .align = FlexAlign::Center,
          .justify = FlexJustify::Center,
          .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
          .width = w,
          .height = h,
      });
      auto panel = ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceMd,
          .fill = colorSpecFromRole(ColorRole::Surface),
          .width = panelWidth,
          .configure = [](Flex& flex) {
            flex.setPadding(Style::spaceLg, Style::spaceLg, Style::spaceLg, Style::spaceLg);
            flex.setRadius(Style::radiusLg);
            flex.setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
          },
      });
      auto header = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
      header->addChild(ui::glyph({
          .glyph = "server",
          .glyphSize = Style::fontSizeTitle,
          .color = colorSpecFromRole(ColorRole::Primary),
      }));
      header->addChild(ui::label({
          .text = m_setupFirstRun ? "Welcome to Sirinia" : "MPD connection",
          .fontSize = Style::fontSizeTitle,
          .fontWeight = FontWeight::SemiBold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
          .flexGrow = 1.0F,
          .configure = [](Label& label) { label.setUseMarkup(false); },
      }));
      header->addChild(ui::button({
          .glyph = "x",
          .glyphSize = Style::baseGlyphSize,
          .controlHeight = 24.0F,
          .variant = ButtonVariant::Ghost,
          .tooltip = m_setupFirstRun ? "Skip setup (Esc)" : "Close (Esc)",
          .padding = Style::spaceXs,
          .width = 24.0F,
          .onClick = [this] { dismissSetupDialog(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      panel->addChild(std::move(header));
      panel->addChild(ui::label({
          .text = m_setupFirstRun
              ? "Sirinia plays your music through an MPD server. We looked around this computer — "
                "here is what we found:"
              : "How Sirinia reaches your MPD server. Changes apply immediately, no restart needed.",
          .fontSize = Style::fontSizeBody,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      }));

      const auto detectionRow = [](bool ok, const std::string& title, const std::string& caption) {
        auto row = ui::row({.align = FlexAlign::Start, .gap = Style::spaceSm});
        row->addChild(ui::glyph({
            .glyph = ok ? "check" : "x",
            .glyphSize = Style::fontSizeBody,
            .color = colorSpecFromRole(ok ? ColorRole::Primary : ColorRole::OnSurfaceVariant),
        }));
        row->addChild(ui::column(
            {.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F},
            ui::label({
                .text = title,
                .fontSize = Style::fontSizeBody,
                .fontWeight = FontWeight::Medium,
                .color = colorSpecFromRole(ColorRole::OnSurface),
                .maxLines = 2,
            }),
            ui::label({
                .text = caption,
                .fontSize = Style::fontSizeCaption,
                .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            })));
        return row;
      };
      auto detectionCard = ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceSm,
          .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
          .configure = [](Flex& flex) {
            flex.setPadding(Style::spaceMd, Style::spaceMd, Style::spaceMd, Style::spaceMd);
            flex.setRadius(Style::radiusMd);
          },
      });
      detectionCard->addChild(detectionRow(
          m_setupProbe.installed,
          m_setupProbe.installed ? std::format("MPD is installed on this computer ({})", m_setupProbe.executablePath)
                                 : "MPD is not installed on this computer",
          m_setupProbe.installed ? "A local server can be started with: mpd"
                                 : "No problem — Sirinia can still connect to an MPD server on another machine."));
      detectionCard->addChild(detectionRow(
          m_setupProbe.tcpResponds, "MPD answered on localhost:6600",
          m_setupProbe.tcpResponds ? "Your local server looks ready — just press Connect."
                                   : "Nothing answered on the default port yet. MPD may not be running, "
                                     "or your server lives elsewhere."));
      if (m_setupProbe.socketExists) {
        detectionCard->addChild(detectionRow(true,
                                             std::format("Local socket found: {}", m_setupProbe.socketPath),
                                             "Type this path as the host to use the socket instead of TCP."));
      }
      panel->addChild(std::move(detectionCard));

      const auto fieldLabel = [](const char* text) {
        return ui::label({
            .text = text,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
        });
      };
      panel->addChild(std::move(fieldLabel("Host")));
      panel->addChild(ui::input({
          .out = &m_setupHostInput,
          .value = m_setupHost,
          .placeholder = "localhost — or a socket path like /run/user/1000/mpd/socket",
          .width = innerWidth,
          .height = Style::controlHeight,
          .onChange = [this](const std::string& text) { m_setupHost = text; },
          .onSubmit = [this](const std::string&) { submitSetupDialog(); },
      }));
      auto portPasswordRow = ui::row({.align = FlexAlign::Start, .gap = Style::spaceMd});
      auto portColumn = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceXs});
      portColumn->addChild(std::move(fieldLabel("Port")));
      portColumn->addChild(ui::input({
          .out = &m_setupPortInput,
          .value = m_setupPortText,
          .placeholder = "6600",
          .width = 150.0F,
          .height = Style::controlHeight,
          .onChange = [this](const std::string& text) { m_setupPortText = text; },
          .onSubmit = [this](const std::string&) { submitSetupDialog(); },
      }));
      portPasswordRow->addChild(std::move(portColumn));
      auto passwordColumn = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F});
      passwordColumn->addChild(std::move(fieldLabel("Password (optional)")));
      passwordColumn->addChild(ui::input({
          .out = &m_setupPasswordInput,
          .value = m_setupPassword,
          .placeholder = "Leave empty if your server has none",
          .passwordMode = true,
          .width = std::max(120.0F, innerWidth - 150.0F - Style::spaceMd),
          .height = Style::controlHeight,
          .onChange = [this](const std::string& text) { m_setupPassword = text; },
          .onSubmit = [this](const std::string&) { submitSetupDialog(); },
      }));
      portPasswordRow->addChild(std::move(passwordColumn));
      panel->addChild(std::move(portPasswordRow));

      panel->addChild(ui::label({
          .text = "The password is stored unencrypted in Sirinia's settings file. "
                  "MPD on another machine? Enter its host name or IP address above.",
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      }));
      if (m_mpdEndpoint.source == MpdEndpointSource::Environment) {
        panel->addChild(ui::label({
            .text = "Note: MPD_HOST / MPD_PORT are set in your environment and override the saved "
                    "values until they are unset.",
            .fontSize = Style::fontSizeCaption,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        }));
      }
      if (!m_setupError.empty()) {
        panel->addChild(ui::label({
            .text = m_setupError,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::Error),
            .maxLines = 3,
        }));
      }

      auto buttons = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
      buttons->addChild(ui::button({
          .text = m_setupFirstRun ? "Continue without MPD" : "Cancel",
          .glyph = "x",
          .enabled = !m_setupAwaitingConnection,
          .variant = ButtonVariant::Ghost,
          .tooltip = m_setupFirstRun ? "Explore the demo library; connect later in Settings → MPD"
                                     : "Close without changes",
          .minHeight = Style::controlHeight,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { dismissSetupDialog(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      buttons->addChild(ui::box({.height = 1.0F, .flexGrow = 1.0F}));
      buttons->addChild(ui::button({
          .text = m_setupAwaitingConnection ? "Connecting…" : "Connect",
          .glyph = "server",
          .enabled = !m_setupAwaitingConnection,
          .variant = ButtonVariant::Primary,
          .tooltip = "Save this connection and connect now",
          .minHeight = Style::controlHeight,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { submitSetupDialog(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      panel->addChild(std::move(buttons));

      overlay->addChild(std::move(panel));
      auto overlayArea = ui::inputArea({
          .width = w,
          .height = h,
          .onClick = [this](const InputArea::PointerData&) { dismissSetupDialog(); },
          .configure = [](InputArea& area) { area.setTabStop(false); },
      });
      InputArea* overlayAreaRaw = overlayArea.get();
      overlayAreaRaw->addChild(std::move(overlay));
      m_sceneRoot->addChild(std::move(overlayArea));
      overlayAreaRaw->layout(*m_renderer);
    }

    if (m_onboardingOpen) {
      // First-run wizard: welcome toggles -> Local folder -> MPD
      // connection (tested) -> summary. Each integration is
      // skippable; Finish/dismiss saves only validated choices.
      const float panelWidth = std::min(560.0F, std::max(320.0F, w - 80.0F));
      const float innerWidth = panelWidth - 2.0F * Style::spaceLg;
      const char* stepTitles[] = {"Welcome to Sirinia", "Local music library", "MPD server", "You're all set"};
      auto overlay = ui::column({
          .align = FlexAlign::Center,
          .justify = FlexJustify::Center,
          .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
          .width = w,
          .height = h,
      });
      auto panel = ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceMd,
          .fill = colorSpecFromRole(ColorRole::Surface),
          .width = panelWidth,
          .configure = [](Flex& flex) {
            flex.setPadding(Style::spaceLg, Style::spaceLg, Style::spaceLg, Style::spaceLg);
            flex.setRadius(Style::radiusLg);
            flex.setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
          },
      });
      auto header = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
      header->addChild(ui::glyph({
          .glyph = "music",
          .glyphSize = Style::fontSizeTitle,
          .color = colorSpecFromRole(ColorRole::Primary),
      }));
      header->addChild(ui::label({
          .text = stepTitles[m_obStep],
          .fontSize = Style::fontSizeTitle,
          .fontWeight = FontWeight::SemiBold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
          .flexGrow = 1.0F,
          .configure = [](Label& label) { label.setUseMarkup(false); },
      }));
      header->addChild(ui::label({
          .text = std::format("Step {} of 4", m_obStep + 1),
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
      }));
      panel->addChild(std::move(header));

      const auto captionLabel = [](const std::string& text) {
        return ui::label({
            .text = text,
            .fontSize = Style::fontSizeBody,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        });
      };
      const auto fieldLabel = [](const char* text) {
        return ui::label({
            .text = text,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
        });
      };
      const auto navButton = [](const char* text, const char* glyph, bool primary, bool enabled,
                                std::function<void()> onClick) {
        return ui::button({
            .text = text,
            .glyph = glyph,
            .enabled = enabled,
            .variant = primary ? ButtonVariant::Primary : ButtonVariant::Ghost,
            .minHeight = Style::controlHeight,
            .styleRadius = Style::radiusMd,
            .onClick = std::move(onClick),
            .configure = [](Button& button) { button.setTabStop(false); },
        });
      };
      const auto buttonsRow = [&panel](std::unique_ptr<Flex> row) { panel->addChild(std::move(row)); };
      (void)buttonsRow;

      if (m_obStep == 0) {
        panel->addChild(captionLabel(
            "Sirinia keeps each music source separate — switch between them with the selector at the "
            "top right of the library, and playback keeps playing while you browse another source. "
            "Pick what to set up now; anything can be changed later in Settings → Source."));
        const auto toggleRow = [&panel, this](const char* glyph, const char* title, const char* caption,
                                              bool checked, const std::function<void(bool)>& onChange) {
          auto row = ui::row({.align = FlexAlign::Center, .gap = Style::spaceMd});
          row->addChild(ui::glyph({
              .glyph = glyph,
              .glyphSize = Style::fontSizeTitle,
              .color = colorSpecFromRole(ColorRole::Primary),
          }));
          row->addChild(ui::column(
              {.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F},
              ui::label({
                  .text = title,
                  .fontSize = Style::fontSizeBody,
                  .fontWeight = FontWeight::SemiBold,
                  .color = colorSpecFromRole(ColorRole::OnSurface),
                  .maxLines = 1,
              }),
              ui::label({
                  .text = caption,
                  .fontSize = Style::fontSizeCaption,
                  .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  .maxLines = 2,
              })));
          row->addChild(ui::toggle({.checkedImmediate = checked, .onChange = onChange}));
          panel->addChild(std::move(row));
        };
        toggleRow("folder", "Local music library",
                  "Scan a folder on this computer (default ~/Music). Local playback uses the mpv player.",
                  m_obEnableLocal, [this](bool value) {
                    m_obEnableLocal = value;
                    requestRebuild();
                  });
        toggleRow("server", "MPD server",
                  "Connect to an MPD server here or on another machine — its library, playlists and outputs.",
                  m_obEnableMpd, [this](bool value) {
                    m_obEnableMpd = value;
                    requestRebuild();
                  });
        panel->addChild(captionLabel(
            debugModeEnabled()
                ? "Neither? In debug mode the built-in demo library is available as a fallback — "
                  "setup can be re-run any time from Settings → Source."
                : "Neither? Finish anyway and configure a source later in Settings → Source — "
                  "Sirinia will start on the default MPD connection (localhost:6600)."));
        auto buttons = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
        buttons->addChild(navButton("Skip setup", "x", false, true, [this] { finishOnboarding(); }));
        buttons->addChild(ui::box({.height = 1.0F, .flexGrow = 1.0F}));
        buttons->addChild(navButton("Continue", "chevron-right", true, true,
                                    [this] { onboardingContinueFromWelcome(); }));
        panel->addChild(std::move(buttons));
      } else if (m_obStep == 1) {
        panel->addChild(captionLabel(
            "Choose the folder Sirinia scans for audio files. Subfolders become collections, and "
            "playlists are stored as standard .m3u files next to the library data."));
        panel->addChild(std::move(fieldLabel("Music folder")));
        const float browseWidth = 110.0F;
        auto folderRow = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
        folderRow->addChild(ui::input({
            .out = &m_obLocalInput,
            .value = m_obLocalDir,
            .placeholder = "~/Music",
            .height = Style::controlHeight,
            .flexGrow = 1.0F,
            .onChange = [this](const std::string& text) {
              m_obLocalDir = text;
              m_obLocalValidated = false;
            },
            .onSubmit = [this](const std::string&) { onboardingContinueFromLocal(); },
        }));
        folderRow->addChild(ui::button({
            .text = "Browse…",
            .glyph = "folder",
            .tooltip = "Choose the music folder with the system file browser",
            .minHeight = Style::controlHeight,
            .styleRadius = Style::radiusMd,
            .width = browseWidth,
            .onClick = [this] {
              m_folderChooser.chooseDirectory("Choose your music folder", m_obLocalDir,
                                              [this](const std::string& path) {
                                                if (!path.empty()) {
                                                  m_obLocalDir = path;
                                                  m_obLocalValidated = false;
                                                  m_obLocalError.clear();
                                                  requestRebuild();
                                                }
                                              });
            },
            .configure = [](Button& button) { button.setTabStop(false); },
        }));
        panel->addChild(std::move(folderRow));
        if (!m_obLocalError.empty()) {
          panel->addChild(ui::label({
              .text = m_obLocalError,
              .fontSize = Style::fontSizeBody,
              .fontWeight = FontWeight::Medium,
              .color = colorSpecFromRole(ColorRole::Error),
              .maxLines = 2,
          }));
        }
        auto buttons = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
        buttons->addChild(navButton("Back", "chevron-left", false, true, [this] { onboardingBack(); }));
        buttons->addChild(navButton("Skip local", "x", false, true, [this] { onboardingSkipLocal(); }));
        buttons->addChild(ui::box({.height = 1.0F, .flexGrow = 1.0F}));
        buttons->addChild(navButton("Continue", "chevron-right", true, true,
                                    [this] { onboardingContinueFromLocal(); }));
        panel->addChild(std::move(buttons));
      } else if (m_obStep == 2) {
        panel->addChild(captionLabel(
            m_setupProbe.tcpResponds
                ? "MPD answered on localhost:6600 — press Test connection, then Continue."
                : m_setupProbe.installed
                    ? "MPD is installed on this computer but nothing answered on localhost:6600 yet. "
                      "Start it (mpd) or enter another server below."
                    : "No local MPD found — Sirinia can still connect to a server on another machine. "
                      "Enter its host name or IP address below."));
        panel->addChild(std::move(fieldLabel("Host")));
        panel->addChild(ui::input({
            .out = &m_obMpdHostInput,
            .value = m_obMpdHost,
            .placeholder = "localhost — or a socket path like /run/user/1000/mpd/socket",
            .width = innerWidth,
            .height = Style::controlHeight,
            .onChange = [this](const std::string& text) { m_obMpdHost = text; },
            .onSubmit = [this](const std::string&) { testOnboardingMpd(); },
        }));
        auto portPasswordRow = ui::row({.align = FlexAlign::Start, .gap = Style::spaceMd});
        auto portColumn = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceXs});
        portColumn->addChild(std::move(fieldLabel("Port")));
        portColumn->addChild(ui::input({
            .out = &m_obMpdPortInput,
            .value = m_obMpdPortText,
            .placeholder = "6600",
            .width = 150.0F,
            .height = Style::controlHeight,
            .onChange = [this](const std::string& text) { m_obMpdPortText = text; },
            .onSubmit = [this](const std::string&) { testOnboardingMpd(); },
        }));
        portPasswordRow->addChild(std::move(portColumn));
        auto passwordColumn = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F});
        passwordColumn->addChild(std::move(fieldLabel("Password (optional)")));
        passwordColumn->addChild(ui::input({
            .out = &m_obMpdPasswordInput,
            .value = m_obMpdPassword,
            .placeholder = "Leave empty if your server has none",
            .passwordMode = true,
            .width = std::max(120.0F, innerWidth - 150.0F - Style::spaceMd),
            .height = Style::controlHeight,
            .onChange = [this](const std::string& text) { m_obMpdPassword = text; },
            .onSubmit = [this](const std::string&) { testOnboardingMpd(); },
        }));
        portPasswordRow->addChild(std::move(passwordColumn));
        panel->addChild(std::move(portPasswordRow));
        if (!m_obMpdMessage.empty()) {
          panel->addChild(ui::label({
              .text = m_obMpdMessage,
              .fontSize = Style::fontSizeBody,
              .fontWeight = FontWeight::Medium,
              .color = colorSpecFromRole(m_obMpdMessageIsError ? ColorRole::Error : ColorRole::Primary),
              .maxLines = 3,
          }));
        }
        if (m_mpdEndpoint.source == MpdEndpointSource::Environment) {
          panel->addChild(captionLabel(
              "Note: MPD_HOST / MPD_PORT are set in your environment and override the saved values "
              "until they are unset."));
        }
        auto buttons = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
        buttons->addChild(navButton("Back", "chevron-left", false, true, [this] { onboardingBack(); }));
        buttons->addChild(navButton("Skip MPD", "x", false, true, [this] { onboardingSkipMpd(); }));
        buttons->addChild(ui::box({.height = 1.0F, .flexGrow = 1.0F}));
        buttons->addChild(navButton(m_obProbeAwaiting ? "Testing…" : "Test connection", "server", false,
                                    !m_obProbeAwaiting, [this] { testOnboardingMpd(); }));
        buttons->addChild(navButton("Continue", "chevron-right", true, onboardingMpdTested(),
                                    [this] { onboardingContinueFromMpd(); }));
        panel->addChild(std::move(buttons));
      } else {
        const bool useLocal = m_obEnableLocal && m_obLocalValidated;
        const bool useMpd = m_obEnableMpd && (onboardingMpdTested() || m_obMpdWasConfigured);
        std::string mpdText = "Not configured";
        if (useMpd) {
          std::string error;
          if (const auto candidate = onboardingMpdCandidate(error)) {
            mpdText = displayMpdEndpoint(*candidate);
          }
        }
        const auto summaryRow = [&panel](const char* title, const std::string& value) {
          auto row = ui::row({.align = FlexAlign::Center, .gap = Style::spaceMd});
          row->addChild(ui::label({
              .text = title,
              .fontSize = Style::fontSizeBody,
              .fontWeight = FontWeight::SemiBold,
              .color = colorSpecFromRole(ColorRole::OnSurface),
              .width = 150.0F,
              .maxLines = 1,
          }));
          row->addChild(ui::label({
              .text = value,
              .fontSize = Style::fontSizeBody,
              .fontWeight = FontWeight::Medium,
              .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              .maxLines = 2,
              .flexGrow = 1.0F,
          }));
          panel->addChild(std::move(row));
        };
        summaryRow("Local Library", useLocal ? m_obLocalDir : std::string{"Not configured"});
        summaryRow("MPD server",
                   (!useMpd && !debugModeEnabled()) ? std::string{"Not configured — starts on the default connection"}
                                                    : mpdText);
        if (debugModeEnabled()) {
          summaryRow("Demo library", "Available in debug mode");
        }
        summaryRow("Starts browsing",
                   useLocal ? "Local Library" : (useMpd || !debugModeEnabled() ? "MPD server" : "Demo library"));
        panel->addChild(captionLabel(
            "Switch sources any time with the selector at the top right of the library; configure "
            "connections later in Settings → Source. Playback keeps its source while you browse another."));
        auto buttons = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
        buttons->addChild(navButton("Back", "chevron-left", false, true, [this] { onboardingBack(); }));
        buttons->addChild(ui::box({.height = 1.0F, .flexGrow = 1.0F}));
        buttons->addChild(navButton("Finish", "check", true, true, [this] { finishOnboarding(); }));
        panel->addChild(std::move(buttons));
      }

      overlay->addChild(std::move(panel));
      auto overlayArea = ui::inputArea({
          .width = w,
          .height = h,
          .onClick = [this](const InputArea::PointerData&) { finishOnboarding(); },
          .configure = [](InputArea& area) { area.setTabStop(false); },
      });
      InputArea* overlayAreaRaw = overlayArea.get();
      overlayAreaRaw->addChild(std::move(overlay));
      m_sceneRoot->addChild(std::move(overlayArea));
      overlayAreaRaw->layout(*m_renderer);
    }

    if (m_promptOpen) {
      // Name prompt / destructive confirm modal (playlist create,
      // rename, save-as, delete/clear/replace confirms). Topmost
      // overlay: built last, Esc handled first in onKeyboardEvent.
      const float promptPanelWidth = std::min(440.0F, std::max(320.0F, w - 80.0F));
      const float promptInnerWidth = promptPanelWidth - 2.0F * Style::spaceLg;
      auto overlay = ui::column({
          .align = FlexAlign::Center,
          .justify = FlexJustify::Center,
          .fill = scaleAlpha(colorSpecFromRole(ColorRole::Scrim), 0.45F),
          .width = w,
          .height = h,
      });
      auto panel = ui::column({
          .align = FlexAlign::Stretch,
          .gap = Style::spaceMd,
          .fill = colorSpecFromRole(ColorRole::Surface),
          .width = promptPanelWidth,
          .configure = [](Flex& flex) {
            flex.setPadding(Style::spaceLg, Style::spaceLg, Style::spaceLg, Style::spaceLg);
            flex.setRadius(Style::radiusLg);
            flex.setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
          },
      });
      auto promptHeader = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
      promptHeader->addChild(ui::glyph({
          .glyph = "playlist",
          .glyphSize = Style::fontSizeTitle,
          .color = colorSpecFromRole(m_promptConfirm ? ColorRole::Error : ColorRole::Primary),
      }));
      promptHeader->addChild(ui::label({
          .text = m_promptTitle,
          .fontSize = Style::fontSizeTitle,
          .fontWeight = FontWeight::SemiBold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .maxLines = 1,
          .flexGrow = 1.0F,
          .configure = [](Label& label) { label.setUseMarkup(false); },
      }));
      promptHeader->addChild(ui::button({
          .glyph = "x",
          .glyphSize = Style::baseGlyphSize,
          .controlHeight = 24.0F,
          .variant = ButtonVariant::Ghost,
          .tooltip = "Cancel (Esc)",
          .padding = Style::spaceXs,
          .width = 24.0F,
          .onClick = [this] { dismissPrompt(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      panel->addChild(std::move(promptHeader));
      panel->addChild(ui::label({
          .text = m_promptCaption,
          .fontSize = Style::fontSizeBody,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      }));
      if (!m_promptConfirm) {
        panel->addChild(ui::input({
            .out = &m_promptInput,
            .value = m_promptInitial,
            .placeholder = "Playlist name",
            .width = promptInnerWidth,
            .height = Style::controlHeight,
            .onChange = [this](const std::string& text) { m_promptText = text; },
            .onSubmit = [this](const std::string&) { submitPrompt(); },
        }));
      }
      if (!m_promptError.empty()) {
        panel->addChild(ui::label({
            .text = m_promptError,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::Error),
            .maxLines = 3,
        }));
      }
      auto promptButtons = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
      promptButtons->addChild(ui::button({
          .text = "Cancel",
          .glyph = "x",
          .variant = ButtonVariant::Ghost,
          .tooltip = "Cancel (Esc)",
          .minHeight = Style::controlHeight,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { dismissPrompt(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      promptButtons->addChild(ui::box({.height = 1.0F, .flexGrow = 1.0F}));
      promptButtons->addChild(ui::button({
          .text = m_promptConfirmLabel,
          .glyph = m_promptConfirm ? "trash" : "check",
          .variant = m_promptConfirm ? ButtonVariant::Destructive : ButtonVariant::Primary,
          .tooltip = m_promptConfirmLabel,
          .minHeight = Style::controlHeight,
          .styleRadius = Style::radiusMd,
          .onClick = [this] { submitPrompt(); },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      panel->addChild(std::move(promptButtons));
      overlay->addChild(std::move(panel));
      auto overlayArea = ui::inputArea({
          .width = w,
          .height = h,
          .onClick = [this](const InputArea::PointerData&) { dismissPrompt(); },
          .configure = [](InputArea& area) { area.setTabStop(false); },
      });
      InputArea* overlayAreaRaw = overlayArea.get();
      overlayAreaRaw->addChild(std::move(overlay));
      m_sceneRoot->addChild(std::move(overlayArea));
      overlayAreaRaw->layout(*m_renderer);
    }

    m_inputDispatcher.setTextInputContext(
        m_surface != nullptr ? m_surface->wlSurface() : nullptr, m_wayland.textInputService());
    m_inputDispatcher.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t shape) {
      m_wayland.setCursorShape(serial, shape);
    });
    m_inputDispatcher.setSceneRoot(m_sceneRoot.get());
    if (m_surface != nullptr) {
      m_surface->setSceneRoot(m_sceneRoot.get());
    }
    if (m_globalSearchOpen && m_globalSearchInput != nullptr) {
      m_inputDispatcher.setFocus(m_globalSearchInput->inputArea());
    }
    if (m_settingsDialogOpen && m_settingsDialogJustOpened) {
      m_settingsDialogJustOpened = false;
      if (m_settingsSearchInput != nullptr) {
        m_inputDispatcher.setFocus(m_settingsSearchInput->inputArea());
      }
    }
    if (m_setupDialogOpen && m_setupDialogJustOpened) {
      m_setupDialogJustOpened = false;
      if (m_setupHostInput != nullptr) {
        m_inputDispatcher.setFocus(m_setupHostInput->inputArea());
      }
    }
    if (m_onboardingOpen) {
      m_onboardingJustOpened = false;
      if (m_obStep == 1 && m_obLocalInput != nullptr) {
        m_inputDispatcher.setFocus(m_obLocalInput->inputArea());
      } else if (m_obStep == 2 && m_obMpdHostInput != nullptr) {
        m_inputDispatcher.setFocus(m_obMpdHostInput->inputArea());
      }
    }
    if (m_promptOpen && m_promptJustOpened) {
      m_promptJustOpened = false;
      if (m_promptInput != nullptr) {
        m_inputDispatcher.setFocus(m_promptInput->inputArea());
      }
    }
    if (m_testSourceMenu && m_sourceButton != nullptr && !m_menuVisible && !m_onboardingOpen) {
      // Debug aid (MPDPLAYER_TEST_SOURCE_MENU): open the source menu
      // once after the first scene build for screenshot verification.
      m_testSourceMenu = false;
      showSourceMenu(m_sourceButton, m_sourceButton->width(), 0.0F);
    }
    if (m_testOutputsPopup && m_outputsButton != nullptr && !m_outputsPopupVisible) {
      // Debug aid (MPDPLAYER_TEST_OUTPUTS_POPUP): open once after the
      // first scene build so the popup can be screenshot-verified.
      m_testOutputsPopup = false;
      showOutputsPopup(true);
    }
  }

  std::string Application::tooltipTextOf(InputArea* area) const {
    if (area == nullptr || !area->hasTooltip()) {
      return {};
    }
    const TooltipContent content = area->tooltipContent();
    if (const auto* text = std::get_if<std::string>(&content)) {
      return *text;
    }
    if (const auto* rows = std::get_if<std::vector<TooltipRow>>(&content)) {
      std::string joined;
      for (const TooltipRow& row : *rows) {
        if (!joined.empty()) {
          joined += '\n';
        }
        if (!row.key.empty()) {
          joined += row.key;
          joined += ": ";
        }
        joined += row.value;
      }
      return joined;
    }
    return {};
  }

  void Application::onTooltipHoverChanged(InputArea* newArea) {
    m_tooltipArea = newArea;
    dismissTooltipPopup();
    if (newArea != nullptr && !tooltipTextOf(newArea).empty()) {
      m_tooltipPending = true;
      m_tooltipDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    }
  }

  void Application::dismissTooltipPopup() {
    m_tooltipPending = false;
    m_tooltipVisible = false;
    m_tooltipText.clear();
    if (m_tooltipNode != nullptr && m_tooltipNode->parent() != nullptr) {
      m_tooltipWidget = m_tooltipNode->parent()->removeChild(m_tooltipNode);
    }
    m_tooltipWidget.reset();
    m_tooltipNode = nullptr;
    m_tooltipLabel = nullptr;
  }

  void Application::showTooltip() {
    if (m_tooltipArea == nullptr || m_sceneRoot == nullptr || m_renderer == nullptr ||
        m_inputDispatcher.hoveredArea() != m_tooltipArea) {
      return;
    }
    const std::string text = tooltipTextOf(m_tooltipArea);
    if (text.empty()) {
      return;
    }
    dismissTooltipPopup();

    auto label = ui::label({
        .out = &m_tooltipLabel,
        .text = text,
        .fontSize = Style::fontSizeCaption,
        .color = colorSpecFromRole(ColorRole::OnSurface),
        .maxWidth = 340.0F,
    });
    auto popup = ui::row({
        .paddingV = 6.0F,
        .paddingH = 10.0F,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
        .styleRadius = Style::radiusSm,
        .border = colorSpecFromRole(ColorRole::OutlineVariant),
        .participatesInLayout = false,
    });
    popup->addChild(std::move(label));
    popup->setZIndex(1000);
    m_tooltipNode = static_cast<Node*>(m_sceneRoot->addChild(std::move(popup)));
    m_tooltipNode->layout(*m_renderer);
    const float popupW = m_tooltipNode->width();
    const float popupH = m_tooltipNode->height();

    Node* anchor = m_tooltipArea->tooltipAnchorNode() != nullptr
        ? m_tooltipArea->tooltipAnchorNode()
        : static_cast<Node*>(m_tooltipArea);
    float sx = 0.0F;
    float sy = 0.0F;
    Node::mapToScene(anchor, 0.0F, 0.0F, sx, sy);
    const TooltipAnchorInsets insets = m_tooltipArea->tooltipAnchorInsets();
    sx -= insets.left;
    sy -= insets.top;
    const float anchorW = anchor->width() + insets.left + insets.right;
    const float anchorH = anchor->height() + insets.top + insets.bottom;
    const float sceneW = m_sceneRoot->width();
    const float sceneH = m_sceneRoot->height();
    constexpr float gap = 6.0F;

    TooltipPlacement placement = m_tooltipArea->tooltipPlacement();
    if (placement == TooltipPlacement::Default) {
      placement = sy + anchorH + gap + popupH <= sceneH ? TooltipPlacement::Below : TooltipPlacement::Above;
    }
    float x = sx;
    float y = sy + anchorH + gap;
    switch (placement) {
    case TooltipPlacement::Above:
      y = sy - gap - popupH;
      break;
    case TooltipPlacement::Below:
      break;
    case TooltipPlacement::Left:
      x = sx - gap - popupW;
      y = sy + (anchorH - popupH) * 0.5F;
      break;
    case TooltipPlacement::Right:
      x = sx + anchorW + gap;
      y = sy + (anchorH - popupH) * 0.5F;
      break;
    case TooltipPlacement::Default:
      break;
    }
    x = std::clamp(x, 4.0F, std::max(4.0F, sceneW - popupW - 4.0F));
    y = std::clamp(y, 4.0F, std::max(4.0F, sceneH - popupH - 4.0F));
    m_tooltipNode->setPosition(x, y);

    m_tooltipText = text;
    m_tooltipVisible = true;
    requestLayout();
  }

  void Application::refreshTooltip() {
    if (!m_tooltipVisible) {
      return;
    }
    if (m_tooltipArea == nullptr || m_inputDispatcher.hoveredArea() != m_tooltipArea) {
      dismissTooltipPopup();
      return;
    }
    if (tooltipTextOf(m_tooltipArea) != m_tooltipText) {
      showTooltip();
    }
  }

  void Application::toggleOutputsPopup() {
    if (m_outputsPopupVisible) {
      hideOutputsPopup();
    } else {
      showOutputsPopup(true);
    }
  }

  void Application::showOutputsPopup(bool requestLoad) {
    if (m_outputsButton == nullptr || m_sceneRoot == nullptr || m_renderer == nullptr) {
      return;
    }
    hideOutputsPopup();

    const float sceneW = m_sceneRoot->width();
    const float sceneH = m_sceneRoot->height();

    auto overlayArea = ui::inputArea({
        .acceptedButtons = InputArea::buttonMask(BTN_LEFT),
        .hitShape = InputArea::HitShape::Rect,
        .width = sceneW,
        .height = sceneH,
        .zIndex = 999,
        .participatesInLayout = false,
        .onClick = [this](const InputArea::PointerData&) {
          // Deferred: destroying the popup (and this overlay area)
          // during click dispatch would free the captured area.
          DeferredCall::callLater([this] { hideOutputsPopup(); });
        },
        .configure = [](InputArea& inputArea) { inputArea.setTabStop(false); },
    });
    m_outputsPopupOverlayNode = static_cast<Node*>(m_sceneRoot->addChild(std::move(overlayArea)));

    auto panel = ui::column({
        .align = FlexAlign::Stretch,
        .gap = Style::spaceSm,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
        .styleRadius = Style::radiusLg,
        .border = colorSpecFromRole(ColorRole::OutlineVariant),
        .width = 300.0F,
        .participatesInLayout = false,
        .configure = [](Flex& flex) {
          flex.setPadding(Style::spaceMd, Style::spaceMd, Style::spaceMd, Style::spaceMd);
          flex.setRadius(Style::radiusLg);
          flex.setBorder(colorSpecFromRole(ColorRole::OutlineVariant), Style::borderWidth);
        },
    });
    auto header = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
    header->addChild(ui::glyph({
        .glyph = "device-speaker",
        .glyphSize = Style::fontSizeTitle,
        .color = colorSpecFromRole(ColorRole::Primary),
    }));
    header->addChild(ui::label({
        .text = "Audio outputs",
        .fontSize = Style::fontSizeBody,
        .fontWeight = FontWeight::SemiBold,
        .color = colorSpecFromRole(ColorRole::OnSurface),
        .maxLines = 1,
        .flexGrow = 1.0F,
        .configure = [](Label& label) { label.setUseMarkup(false); },
    }));
    panel->addChild(std::move(header));
    panel->addChild(ui::separator({}));

    m_outputsPopupToggles.clear();
    if (!m_audioOutputsLoaded) {
      panel->addChild(ui::label({
          .text = m_audioOutputsError.empty() ? "Loading audio outputs…" : m_audioOutputsError,
          .fontSize = Style::fontSizeBody,
          .color = colorSpecFromRole(m_audioOutputsError.empty() ? ColorRole::OnSurfaceVariant : ColorRole::Error),
          .maxLines = 2,
      }));
    } else if (m_audioOutputs.empty()) {
      panel->addChild(ui::label({
          .text = "No audio outputs reported by the server.",
          .fontSize = Style::fontSizeBody,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 2,
      }));
    } else {
      for (const AudioOutputInfo& output : m_audioOutputs) {
        auto row = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
        auto texts = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceXs, .flexGrow = 1.0F});
        texts->addChild(ui::label({
            .text = output.name,
            .fontSize = Style::fontSizeBody,
            .fontWeight = FontWeight::Medium,
            .color = colorSpecFromRole(ColorRole::OnSurface),
            .maxLines = 1,
        }));
        if (!output.plugin.empty()) {
          const bool streamOutput = isStreamOutputPlugin(output.plugin);
          texts->addChild(ui::label({
              .text = outputPluginCaption(output.plugin),
              .fontSize = Style::fontSizeCaption,
              .color = colorSpecFromRole(streamOutput ? ColorRole::Primary : ColorRole::OnSurfaceVariant),
              .maxLines = 1,
          }));
          if (streamOutput) {
            if (const auto streamUrl = streamUrlHint(m_mpdEndpoint.endpoint, m_streamPort, m_streamPath)) {
              texts->addChild(ui::label({
                  .text = *streamUrl,
                  .fontSize = Style::fontSizeCaption,
                  .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                  .maxLines = 1,
              }));
            }
          }
        }
        row->addChild(std::move(texts));
        Toggle* toggleRaw = nullptr;
        const int outputId = output.id;
        row->addChild(ui::toggle({
            .out = &toggleRaw,
            .checkedImmediate = output.enabled,
            .onChange = [this, outputId](bool value) {
              if (m_playbackWorker != nullptr) {
                m_playbackWorker->setOutputEnabled(outputId, value);
              }
            },
        }));
        if (toggleRaw != nullptr) {
          m_outputsPopupToggles.emplace_back(output.id, toggleRaw);
        }
        panel->addChild(std::move(row));
      }
      panel->addChild(ui::label({
          .text = "Outputs are independent: playback can sound through several at once.",
          .fontSize = Style::fontSizeCaption,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 2,
      }));
    }
    panel->measure(*m_renderer, LayoutConstraints::unconstrained());
    const float popupW = panel->width();
    const float popupH = panel->height();

    auto area = ui::inputArea({
        .acceptedButtons = 0,
        .hitShape = InputArea::HitShape::Rect,
        .width = popupW,
        .height = popupH,
        .zIndex = 1000,
        .participatesInLayout = false,
        .configure = [](InputArea& inputArea) { inputArea.setTabStop(false); },
    });
    area->addChild(std::move(panel));
    m_outputsPopupNode = static_cast<Node*>(m_sceneRoot->addChild(std::move(area)));
    m_outputsPopupNode->layout(*m_renderer);

    float anchorX = 0.0F;
    float anchorY = 0.0F;
    Node::mapToScene(m_outputsButton, 0.0F, 0.0F, anchorX, anchorY);
    const float x = std::clamp(anchorX + m_outputsButton->width() * 0.5F - popupW * 0.5F, 4.0F,
                               std::max(4.0F, sceneW - popupW - 4.0F));
    float y = anchorY - popupH - 8.0F;
    if (y < 4.0F) {
      y = anchorY + m_outputsButton->height() + 8.0F;
    }
    y = std::clamp(y, 4.0F, std::max(4.0F, sceneH - popupH - 4.0F));
    m_outputsPopupNode->setPosition(x, y);

    m_outputsPopupVisible = true;
    if (m_outputsButton != nullptr) {
      m_outputsButton->setSelected(true);
    }
    if (requestLoad && m_playbackWorker != nullptr) {
      m_playbackWorker->loadOutputs();
    }
    requestLayout();
  }

  void Application::hideOutputsPopup() {
    m_outputsPopupVisible = false;
    m_outputsPopupToggles.clear();
    if (m_outputsPopupNode != nullptr && m_outputsPopupNode->parent() != nullptr) {
      m_outputsPopupWidget = m_outputsPopupNode->parent()->removeChild(m_outputsPopupNode);
    }
    if (m_outputsPopupOverlayNode != nullptr && m_outputsPopupOverlayNode->parent() != nullptr) {
      m_outputsPopupOverlayWidget = m_outputsPopupOverlayNode->parent()->removeChild(m_outputsPopupOverlayNode);
    }
    m_outputsPopupWidget.reset();
    m_outputsPopupOverlayWidget.reset();
    m_outputsPopupNode = nullptr;
    m_outputsPopupOverlayNode = nullptr;
    if (m_outputsButton != nullptr) {
      m_outputsButton->setSelected(false);
    }
  }

  void Application::refreshOutputsPopup() {
    if (!m_outputsPopupVisible || m_outputsButton == nullptr || m_sceneRoot == nullptr || m_renderer == nullptr) {
      return;
    }
    if (!m_audioOutputsLoaded) {
      // Loading -> error/loaded transitions need a freshly built popup.
      if (!m_outputsPopupToggles.empty() || !m_audioOutputsError.empty()) {
        hideOutputsPopup();
        showOutputsPopup(false);
      }
      return;
    }
    bool sameIds = m_outputsPopupToggles.size() == m_audioOutputs.size();
    if (sameIds) {
      for (std::size_t i = 0; i < m_audioOutputs.size(); ++i) {
        if (m_outputsPopupToggles[i].first != m_audioOutputs[i].id) {
          sameIds = false;
          break;
        }
      }
    }
    if (!sameIds) {
      hideOutputsPopup();
      showOutputsPopup(false);
      return;
    }
    for (const auto& [id, toggle] : m_outputsPopupToggles) {
      if (toggle == nullptr) {
        continue;
      }
      for (const AudioOutputInfo& output : m_audioOutputs) {
        if (output.id == id) {
          toggle->setCheckedImmediate(output.enabled);
          break;
        }
      }
    }
  }

  void Application::rebuildSearchResultsPanel() {
    if (m_searchResultsBox == nullptr) {
      return;
    }
    Flex* box = m_searchResultsBox;
    while (!box->children().empty()) {
      box->removeChild(box->children().front().get());
    }
    const auto sectionLabel = [](const char* text) {
      auto wrap = ui::row({.paddingV = 3.0F});
      wrap->addChild(ui::label({
          .text = text,
          .fontSize = Style::fontSizeCaption,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
      }));
      return wrap;
    };
    const auto hintLabel = [](const std::string& text) {
      auto wrap = ui::row({.paddingV = 4.0F});
      wrap->addChild(ui::label({
          .text = text,
          .fontSize = Style::fontSizeBody,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
      }));
      return wrap;
    };
    int flatIndex = 0;
    const auto resultRow = [&](const char* glyph, const std::string& text, const char* tooltip,
                               std::function<void()> action) {
      auto row = ui::row({.align = FlexAlign::Center, .gap = 6.0F});
      row->addChild(ui::button({
          .text = text,
          .glyph = glyph,
          .fontSize = Style::fontSizeBody,
          .selected = flatIndex == m_searchSelection,
          .contentAlign = ButtonContentAlign::Start,
          .variant = ButtonVariant::Ghost,
          .tooltip = tooltip,
          .minHeight = 36.0F,
          .flexGrow = 1.0F,
          .onClick = [this, action = std::move(action)] {
            m_searchSelection = -1;
            action();
          },
          .configure = [](Button& button) { button.setTabStop(false); },
      }));
      box->addChild(std::move(row));
      ++flatIndex;
    };

    if (m_globalQuery.empty()) {
      if (!m_searchHistory.empty()) {
        box->addChild(sectionLabel("RECENT SEARCHES"));
        for (const auto& query : m_searchHistory) {
          box->addChild(ui::button({
              .text = query,
              .glyph = "history",
              .fontSize = Style::fontSizeBody,
              .contentAlign = ButtonContentAlign::Start,
              .variant = ButtonVariant::Ghost,
              .tooltip = std::format("Search again for \"{}\"", query),
              .minHeight = 36.0F,
              .onClick = [this, query] {
                m_globalQuery = query;
                m_searchSelection = 0;
                if (m_globalSearchInput != nullptr) {
                  m_globalSearchInput->setValue(query);
                }
                applyGlobalSearch();
                rebuildSearchResultsPanel();
              },
              .configure = [](Button& button) { button.setTabStop(false); },
          }));
        }
      } else {
        box->addChild(hintLabel("Start typing to search your library."));
      }
    } else if (m_globalResults.total() == 0) {
      box->addChild(hintLabel(std::format("No results for \"{}\".", m_globalQuery)));
    } else {
      if (!m_globalResults.artists.empty()) {
        box->addChild(sectionLabel("ARTISTS"));
        for (std::size_t i = 0; i < m_globalResults.artists.size(); ++i) {
          const ArtistInfo* artist = m_globalResults.artists[i];
          resultRow("microphone",
                    std::format("{} · {} albums", artist->name, artist->albumCount),
                    "Open this artist's page",
                    [this, i] { activateSearchResult(GlobalSearchKind::Artist, i); });
        }
      }
      if (!m_globalResults.albums.empty()) {
        box->addChild(sectionLabel("ALBUMS"));
        for (std::size_t i = 0; i < m_globalResults.albums.size(); ++i) {
          const Album* album = m_globalResults.albums[i];
          resultRow("album",
                    joinParts({album->title, album->artist,
                               album->year > 0 ? std::to_string(album->year) : std::string{}}),
                    "Open this album's page",
                    [this, i] { activateSearchResult(GlobalSearchKind::Album, i); });
        }
      }
      if (!m_globalResults.tracks.empty()) {
        box->addChild(sectionLabel("TRACKS"));
        for (std::size_t i = 0; i < m_globalResults.tracks.size(); ++i) {
          const Track* track = m_globalResults.tracks[i];
          resultRow("music",
                    joinParts({track->displayTitle(), track->displayArtist(), track->album}),
                    "Play this track now",
                    [this, i] { activateSearchResult(GlobalSearchKind::Track, i); });
        }
      }
      if (!m_globalResults.playlists.empty()) {
        box->addChild(sectionLabel("PLAYLISTS"));
        for (std::size_t i = 0; i < m_globalResults.playlists.size(); ++i) {
          const PlaylistInfo* playlist = m_globalResults.playlists[i];
          resultRow("playlist", playlist->name, "Open this playlist",
                    [this, i] { activateSearchResult(GlobalSearchKind::Playlist, i); });
        }
      }
    }
    requestLayout();
  }

  void Application::updateArtworkImage(Image& image, const std::string& key) {
    if (m_renderer == nullptr) {
      return;
    }
    const std::string path = artPathForKey(key);
    if (path.empty()) {
      if (!image.sourcePath().empty()) {
        image.clear(*m_renderer);
      }
      image.setVisible(false);
      return;
    }
    if (image.sourcePath() != path) {
      image.setSourceFile(*m_renderer, path, ImageSourceOptions{.targetSize = 160});
    }
    image.setVisible(true);
  }

  void Application::syncPlaybackBar() {
    if (m_nowTitle == nullptr || m_playPauseButton == nullptr || m_progressBar == nullptr) {
      return;
    }
    const Track* current = nullptr;
    if (m_playback.current.has_value()) {
      current = &*m_playback.current;
    } else if (m_playback.songPos >= 0 && m_playback.songPos < static_cast<int>(m_playback.queue.size())) {
      current = &m_playback.queue[static_cast<std::size_t>(m_playback.songPos)];
    }

    if (m_albumAdapter != nullptr) {
      const std::string currentUri = current != nullptr ? current->uri : std::string{};
      const bool nowPlaying = m_playback.state == PlayState::Play;
      if (m_albumAdapter->currentTrackUri != currentUri || m_albumAdapter->currentIsPlaying != nowPlaying) {
        m_albumAdapter->currentTrackUri = currentUri;
        m_albumAdapter->currentIsPlaying = nowPlaying;
        if (m_albumGrid != nullptr) {
          m_albumGrid->notifyDataChanged();
        }
      }
      // Same current-track state for list rows and entity tiles
      // (equalizer overlays); notify only on change, like above.
      const bool changed = m_listAdapter != nullptr &&
          (m_listAdapter->currentIsPlaying != nowPlaying ||
           m_listAdapter->hasCurrentTrack != (current != nullptr) ||
           (current != nullptr &&
            (!m_listAdapter->hasCurrentTrack || m_listAdapter->currentTrack.uri != current->uri)));
      if (m_listAdapter != nullptr && changed) {
        m_listAdapter->currentIsPlaying = nowPlaying;
        m_listAdapter->hasCurrentTrack = current != nullptr;
        if (current != nullptr) {
          m_listAdapter->currentTrack = *current;
        }
        if (m_listView != nullptr) {
          m_listView->notifyDataChanged();
        }
      }
      if (m_entityGridAdapter != nullptr) {
        const bool entityChanged =
            m_entityGridAdapter->currentIsPlaying != nowPlaying ||
            m_entityGridAdapter->hasCurrentTrack != (current != nullptr) ||
            (current != nullptr &&
             (!m_entityGridAdapter->hasCurrentTrack || m_entityGridAdapter->currentTrack.uri != current->uri));
        if (entityChanged) {
          m_entityGridAdapter->currentIsPlaying = nowPlaying;
          m_entityGridAdapter->hasCurrentTrack = current != nullptr;
          if (current != nullptr) {
            m_entityGridAdapter->currentTrack = *current;
          }
          if (m_entityGrid != nullptr) {
            m_entityGrid->notifyDataChanged();
          }
        }
      }
    }

    if (current != nullptr) {
      m_nowTitle->setText(current->displayTitle());
      if (m_barArtistButton != nullptr) {
        m_barArtistButton->setText(current->displayArtist());
        m_barArtistButton->setEnabled(!current->displayArtist().empty());
      }
      if (m_barAlbumButton != nullptr) {
        m_barAlbumButton->setText(current->album);
        m_barAlbumButton->setEnabled(!current->album.empty());
      }
      if (m_barSeparatorLabel != nullptr) {
        m_barSeparatorLabel->setVisible(!current->displayArtist().empty() && !current->album.empty());
      }
      const std::string key = current->uri;
      requestArtworkForTrack(*current);
      if (m_nowArtwork != nullptr) {
        const std::string path = artPathForKey(key);
        if (key != m_barArtKey || path != m_barArtPath) {
          updateArtworkImage(*m_nowArtwork, key);
          if (m_artButton != nullptr) {
            if (path.empty()) {
              m_artButton->setGlyph("music");
            } else {
              m_artButton->clearGlyph();
            }
          }
          m_barArtKey = key;
          m_barArtPath = path;
        }
      }
    } else {
      m_nowTitle->setText("Nothing playing");
      if (m_barArtistButton != nullptr) {
        m_barArtistButton->setText("");
        m_barArtistButton->setEnabled(false);
      }
      if (m_barAlbumButton != nullptr) {
        m_barAlbumButton->setText("");
        m_barAlbumButton->setEnabled(false);
      }
      if (m_barSeparatorLabel != nullptr) {
        m_barSeparatorLabel->setVisible(false);
      }
      if (m_nowArtwork != nullptr && !m_barArtKey.empty()) {
        updateArtworkImage(*m_nowArtwork, "");
        if (m_artButton != nullptr) {
          m_artButton->setGlyph("music");
        }
        m_barArtKey.clear();
        m_barArtPath.clear();
      }
    }

    const bool playing = m_playback.state == PlayState::Play;
    m_playPauseButton->setGlyph(playing ? "player-pause-filled" : "player-play-filled");
    m_playPauseButton->setTooltip(playing ? "Pause — click to pause the current track"
                                          : "Play — click to play or resume the current track");

    if (m_shuffleButton != nullptr) {
      m_shuffleButton->setSelected(m_playback.random);
      m_shuffleButton->setTooltip(m_playback.random
                                      ? "Shuffle: on — tracks play in random order; click to turn shuffle off"
                                      : "Shuffle: off — tracks play in queue order; click to turn shuffle on");
    }
    if (m_repeatButton != nullptr) {
      const int mode = repeatModeOf(m_playback);
      m_repeatButton->setSelected(mode != 0);
      m_repeatButton->setGlyph(mode == 3 ? "player-stop-filled" : mode == 2 ? "repeat-once" : "repeat");
      m_repeatButton->setTooltip(
          mode == 3 ? "Repeat: stop after track — playback stops when this track ends; click to change mode"
          : mode == 2     ? "Repeat: one track — repeat the current track; click to change mode"
          : mode == 1     ? "Repeat: all — repeat the whole queue; click to change mode"
                          : "Repeat: off — click to repeat the queue or the current track");
    }
    if (m_consumeButton != nullptr) {
      m_consumeButton->setSelected(m_playback.consume != 0);
      m_consumeButton->setTooltip(
          m_playback.consume == 2
              ? "Consume: oneshot — the next played track is removed from the queue, then consume turns off; click to turn off"
          : m_playback.consume == 1
              ? "Consume: on — each played track is removed from the queue when it finishes; click to turn off"
              : "Consume: off — played tracks stay in the queue; click to turn consume on");
    }
    if (m_queueButton != nullptr) {
      m_queueButton->setSelected(m_page == Page::Queue);
    }
    if (m_lyricsButton != nullptr) {
      m_lyricsButton->setVisible(m_playbackCapabilities.lyrics);
      const bool hasLyrics = current != nullptr && current->hasLyrics;
      m_lyricsButton->setEnabled(hasLyrics);
      m_lyricsButton->setSelected(m_page == Page::Lyrics);
      m_lyricsButton->setTooltip(hasLyrics ? "Lyrics — show synchronized lyrics; click again to hide"
                                            : "No lyrics available for this track");
    }
    if (m_page == Page::Lyrics && !m_lyricButtons.empty()) {
      const double position = effectivePlaybackSeconds();
      int currentLine = -1;
      for (std::size_t i = 0; i < m_lyricTimes.size(); ++i) {
        if (m_lyricTimes[i] <= position) {
          currentLine = static_cast<int>(i);
        }
      }
      if (currentLine != m_lyricHighlighted) {
        m_lyricHighlighted = currentLine;
        for (std::size_t i = 0; i < m_lyricButtons.size(); ++i) {
          if (m_lyricButtons[i] != nullptr) {
            m_lyricButtons[i]->setSelected(static_cast<int>(i) == currentLine);
          }
        }
        if (currentLine >= 0 && m_lyricsScrollView != nullptr &&
            static_cast<std::size_t>(currentLine) < m_lyricButtons.size()) {
          m_lyricsScrollView->requestScrollIntoView(m_lyricButtons[static_cast<std::size_t>(currentLine)]);
        }
      }
    }
    if (m_outputsButton != nullptr) {
      m_outputsButton->setVisible(m_backendCapabilities.outputs);
      m_outputsButton->setSelected(m_outputsPopupVisible);
      m_outputsButton->setEnabled(m_playback.connected || m_library.connected || m_playback.mock || m_library.mock);
    }

    double total = m_playback.totalSeconds;
    if (total <= 0.0 && current != nullptr) {
      total = current->durationSeconds;
    }
    const double elapsed = m_playback.elapsedSeconds;
    const float progress = total > 0.0 ? std::clamp(static_cast<float>(elapsed / total), 0.0F, 1.0F) : 0.0F;
    m_progressBar->setValue(static_cast<double>(progress) * 1000.0);
    if (m_timeLabel != nullptr) {
      m_timeLabel->setText(formatTime(elapsed));
    }
    if (m_durationLabel != nullptr) {
      m_durationLabel->setText(formatTime(total));
    }
    if (m_mpris != nullptr) {
      MprisState mprisState;
      mprisState.connected = m_playback.connected || m_playback.mock;
      mprisState.playbackStatus = m_playback.state == PlayState::Play ? "Playing"
                                  : m_playback.state == PlayState::Pause ? "Paused"
                                                                        : "Stopped";
      const int loopMode = repeatModeOf(m_playback);
      mprisState.loopStatus = loopMode == 1 ? "Playlist" : loopMode == 2 ? "Track" : "None";
      mprisState.shuffle = m_playback.random;
      mprisState.volumeKnown = m_playback.volume >= 0;
      mprisState.volume = mprisState.volumeKnown ? m_playback.volume / 100.0 : 0.0;
      mprisState.positionSeconds = elapsed;
      mprisState.lengthSeconds = total;
      if (current != nullptr) {
        mprisState.trackId = "/org/mpris/MediaPlayer2/Track/" + artCacheFileName(current->uri).substr(0, 16);
        mprisState.title = current->displayTitle();
        mprisState.artist = current->displayArtist();
        mprisState.album = current->album;
        if (!m_barArtPath.empty()) {
          std::string url = "file://";
          static constexpr char kHex[] = "0123456789ABCDEF";
          for (const char c : m_barArtPath) {
            if (c == ' ' || c == '#' || c == '?') {
              const auto byte = static_cast<unsigned char>(c);
              url += '%';
              url += kHex[(byte >> 4) & 0xF];
              url += kHex[byte & 0xF];
            } else {
              url += c;
            }
          }
          mprisState.artUrl = std::move(url);
        }
      }
      m_mpris->notifyState(mprisState);
    }
    syncNowPlaying();
  }

  void Application::syncNowPlaying() {
    if (m_page != Page::NowPlaying) {
      return;
    }
    const Track* current = nullptr;
    if (m_npOverrideTrack.has_value()) {
      current = &*m_npOverrideTrack;
    } else if (m_playback.current.has_value()) {
      current = &*m_playback.current;
    } else if (m_playback.songPos >= 0 && m_playback.songPos < static_cast<int>(m_playback.queue.size())) {
      current = &m_playback.queue[static_cast<std::size_t>(m_playback.songPos)];
    }
    if (current == nullptr) {
      if (!m_npUri.empty()) {
        m_npUri.clear();
        requestRebuild();
      }
      return;
    }
    if (current->uri != m_npUri) {
      // Metadata rows are built per track; rebuild to refresh them.
      m_npUri = current->uri;
      requestRebuild();
      return;
    }
    if (m_npArtwork != nullptr) {
      const std::string key = current->uri;
      const std::string path = artPathForKey(key);
      if (key != m_npArtKey || path != m_npArtPath) {
        updateArtworkImage(*m_npArtwork, key);
        if (m_npArtPlaceholder != nullptr) {
          m_npArtPlaceholder->setVisible(path.empty());
        }
        m_npArtKey = key;
        m_npArtPath = path;
      }
    }
  }

} // namespace mpdplayer
