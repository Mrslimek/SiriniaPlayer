#pragma once

#include "core/input/key_modifiers.h"
#include "models/models.hpp"
#include "metadata/artist_artwork.hpp"
#include "theme/noctalia_palette.hpp"
#include "backend/mpd/mpd_endpoint.hpp"
#include "backend/backend.hpp"
#include "render/animation/animation_manager.h"
#include "render/core/async_texture_cache.h"
#include "render/gl_shared_context.h"
#include "render/render_context.h"
#include "render/scene/input_dispatcher.h"
#include "system/folder_chooser.hpp"
#include "system/window_surface.hpp"
#include "system/portal_appearance.hpp"
#include "system/icon_resolver.hpp"
#include "system/mpris_server.hpp"
#include "ui/adapters.hpp"
#include "ui/controls/scroll_view.h"
#include "ui/controls/select_dropdown_popup.h"
#include "wayland/wayland_connection.h"

#include <array>
#include <chrono>
#include <map>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <set>
#include <unordered_set>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#ifndef SIRINIA_VERSION
#define SIRINIA_VERSION "0.0.4" // fallback; meson defines it from project version
#endif

class Button;
class Flex;
class InputArea;
class Glyph;
class Image;
class Input;
class Label;
class Node;
class Renderer;
class Slider;
class Toggle;
class ToplevelSurface;

namespace mpdplayer {
  class LocalStreamPlayer;
  class WaylandClipboard;
} // namespace mpdplayer

namespace mpdplayer {

  class WaylandClipboard;

  enum class Page : std::uint8_t {
    Albums,
    Artists,
    Tracks,
    Folders,
    Playlists,
    Queue,
    AlbumDetail,
    PlaylistDetail,
    ArtistDetail,
    Settings,
    NowPlaying,
    Lyrics,
  };

  enum class DatabaseUpdateState : std::uint8_t { Idle, Running, Done };

  // One configurable shortcut: an XKB keysym plus a KeyMod modifier mask
  // (Ctrl/Alt/Super always compared; Shift only when bound).
  struct KeyBinding {
    std::uint32_t sym = 0;
    std::uint32_t mods = 0;
    bool operator==(const KeyBinding&) const = default;
  };

  enum class KeyAction : std::uint8_t { TogglePause, Next, Previous, GlobalSearch, Back, Undo, Redo };

  // One reversible queue mutation (move / delete / clear), recorded
  // when issued through Application's queue methods so Ctrl+Z /
  // Ctrl+Y (bindable like every other action) can undo/redo it.
  // Positions refer to the queue at issue time; execution validates
  // them against the current queue size.
  struct QueueUndoAction {
    enum class Kind : std::uint8_t { Move, Delete, Clear };
    Kind kind = Kind::Move;
    int from = -1; // Move: original position
    int to = -1; // Move: destination position
    int pos = -1; // Delete: position the URI was removed from
    std::string uri; // Delete: removed track URI
    std::vector<std::string> uris; // Clear: whole queue URIs before clearing
  };

  enum class GlobalSearchKind : std::uint8_t { Artist, Album, Track, Playlist };

  struct GlobalSearchResults {
    std::vector<const ArtistInfo*> artists;
    std::vector<const Album*> albums;
    std::vector<const Track*> tracks;
    std::vector<const PlaylistInfo*> playlists;
    [[nodiscard]] std::size_t total() const noexcept {
      return artists.size() + albums.size() + tracks.size() + playlists.size();
    }
  };

  // The one active music source. Exactly one backend is active at a
  // time; switching replaces the whole library/playback surface (no
  // merging across sources). Persisted as `backend.kind`.
  enum class BackendKind : std::uint8_t { Mpd, Local, Mock };

  // Sirinia's user config directory ($XDG_CONFIG_HOME/sirinia).
  [[nodiscard]] std::filesystem::path siriniaConfigDir();

  // Debug mode (--debug): all configuration/state lives in memory
  // only; nothing is read from or written to the user's settings.
  void enableDebugMode();
  [[nodiscard]] bool debugModeEnabled();

  class Application {
  public:
    Application();
    ~Application();
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    int run();

    // ---- Used by the UI adapters (main_window.cpp) ----
    [[nodiscard]] Renderer* renderer() const noexcept { return m_renderer; }
    [[nodiscard]] const std::string& artPathFor(const Album& album);
    void requestArtworkFor(const Album& album);
    [[nodiscard]] std::string artPathForTrack(const Track& track);
    void requestArtworkForTrack(const Track& track);
    [[nodiscard]] std::string artPathForArtist(const std::string& name);
    void requestArtistArtwork(const std::string& name);
    void setArtistImagesEnabled(bool enabled);
    void setAppearanceMode(const std::string& mode);
    void setAppearanceScheme(const std::string& scheme);
    void setReduceAnimations(bool reduce);
    void setCornerRadiusScale(double scale);
    void setAppearanceBuiltin(const std::string& name);
    // Custom-mode color editing: fields stage values, Preview shows
    // them temporarily (revertible), Apply persists them. Nothing
    // applies on typing/focus-loss.
    void previewCustomColors(std::map<ColorRole, std::string> staged);
    void applyCustomColors(std::map<ColorRole, std::string> staged);
    void revertCustomColors();
    [[nodiscard]] std::map<ColorRole, std::string> captureCustomColorFields();
    void previewCustomColorFields();
    void applyCustomColorFields();
    void setAppearanceCustom(const std::string& name);
    void setWindowControlsEnabled(bool enabled);
    void resetAppearanceSettings();
    // Settings → MPD stream hint values (`mpd.streamPort` /
    // `mpd.streamPath`): commit on Enter/focus-loss, revert on invalid.
    void commitStreamPort(const std::string& text);
    // Settings → Playback toggle for local HTTP-stream playback.
    void setLocalStreamPlaybackEnabled(bool enabled);
    // Start/stop the local mpv stream player to match
    // (setting + connection + stream output enabled).
    void updateLocalStreamPlayback();
    void commitStreamPath(const std::string& text);
    // Backend selection: factory + callback attach + total switch
    // (stops current backend, resets library/playback/navigation
    // state, starts the new source). See BackendKind.
    void attachWorkerCallback(IMusicBackend* worker);
    // Browsing-source switch (the source selector): replaces only the
    // browsing backend; a distinct playback backend keeps playing.
    // resetPlayback additionally stops the playback backend and starts
    // a single aliased pair (first-run onboarding finish).
    void switchBrowseSource(BackendKind kind, bool resetPlayback = false);
    void ensurePlaybackFollowsBrowse();
    void refreshWorkerAliases();
    void stopAllWorkers();
    void showSourceMenu(Node* anchor, float offsetX, float offsetY);
    // Play entry points for browsing actions: making the browsing
    // source the playback source first is what "start playing a track
    // from this source" means (the previous playback source stops).
    void playBrowseContext(std::vector<std::string> uris, int startIndex);
    void playBrowsePlaylist(const std::string& name);
    void playBrowseFolder(const std::string& path, const std::string& startUri = {});
    // Configured-source queries for the selector/settings: a source is
    // listed when enabled in onboarding/settings (legacy settings
    // derive enablement for pre-onboarding installs). The demo library
    // is always available as the built-in fallback.
    [[nodiscard]] bool sourceConfigured(BackendKind kind) const;
    [[nodiscard]] std::vector<BackendKind> configuredSources() const;
    [[nodiscard]] std::string sourceName(BackendKind kind) const;
    [[nodiscard]] const char* sourceGlyph(BackendKind kind) const;
    void commitLocalMusicDir(const std::string& text);
    // Playback position for lyrics highlighting: last snapshot value
    // interpolated by wall-clock while playing.
    [[nodiscard]] double effectivePlaybackSeconds() const;
    // Settings → MPD inline connection editor: sync fields from an
    // endpoint, read the current candidate from the field texts,
    // health-check it (Test), and save+reconnect (Apply, tested only).
    void syncConnectionFields(const MpdEndpoint& endpoint);
    [[nodiscard]] std::optional<MpdEndpoint> connectionCandidate(std::string& error) const;
    [[nodiscard]] bool connectionCandidateTested() const;
    void testConnectionCandidate();
    void applyConnectionCandidate();
    // Settings health check: mpv binary for local stream playback,
    // "" when not found on PATH.
    [[nodiscard]] std::string mpvExecutablePath() const;
    void openAlbumAt(std::size_t visibleIndex);
    void playTrackInContext(const Track& track, int position);
    void playLibraryTrack(const Track& track);
    void playArtist(const std::string& name);
    // "Add to queue" menu actions: append the entity's tracks (the
    // same resolution/order Play uses) to the queue end. Playback
    // and the existing queue are left untouched.
    void addTrackToQueue(const Track& track);
    void addAlbumToQueue(const Album& album);
    void addArtistToQueue(const std::string& name);
    void addPlaylistToQueue(const std::string& name);
    void addFolderToQueue(const std::string& path);
    // Stored-playlist management (server-side; changes are visible to
    // every client connected to the same MPD server).
    void createPlaylist(const std::string& name);
    void deletePlaylist(const std::string& name);
    void renamePlaylist(const std::string& from, const std::string& to);
    void addTracksToPlaylist(const std::string& name, const std::vector<std::string>& uris);
    void addFolderToPlaylist(const std::string& name, const std::string& path);
    void clearPlaylist(const std::string& name);
    void removeFromPlaylist(const std::string& name, int position);
    void moveInPlaylist(const std::string& name, int from, int to);
    // Save the server queue as a playlist: mode 0 create, 1 append, 2 replace.
    void saveQueueAsPlaylist(const std::string& name, int mode);
    // Name-prompt modal entries (new / rename / save-as / confirms).
    void promptNewPlaylist();
    void promptRenamePlaylist(const std::string& name);
    void promptSaveQueueAsNew();
    void promptConfirmDeletePlaylist(const std::string& name);
    void promptConfirmClearPlaylist(const std::string& name);
    void setNavPageHidden(Page page, bool hidden);
    // System icon-theme lookup (folder icons etc., Luciole-style).
    [[nodiscard]] const std::string& themeIconPath(const std::string& name, int targetSize);
    void setAlbumsListView(bool list);
    void setPageGridView(Page page, bool grid);
    void setFoldersViewMode(int mode);
    // Double-click gate for entity activation (Luciole file-view
    // model): the first click on an entity only records it (the row/
    // tile is highlighted as selected), and a second click on the
    // same entity within 400 ms activates it — opens albums/artists/
    // playlists/folders, plays tracks. Explicit Play buttons are not
    // gated. There is no setting to change this.
    [[nodiscard]] bool activationAllowed(const std::string& key);
    struct EntityMenuItem {
      std::string label;
      std::string glyph;
      bool danger = false;
      bool enabled = true;
      std::function<void()> action;
    };
    void showEntityMenu(Node* anchor, float offsetX, float offsetY, std::vector<EntityMenuItem> items);
    void hideEntityMenu();
    void showTrackMenu(Node* anchor, float offsetX, float offsetY, const Track& track, int queuePos);
    void showAlbumMenu(Node* anchor, float offsetX, float offsetY, const Album& album);
    void showArtistMenu(Node* anchor, float offsetX, float offsetY, const std::string& name);
    void showPlaylistMenu(Node* anchor, float offsetX, float offsetY, const std::string& name);
    void showFolderMenu(Node* anchor, float offsetX, float offsetY, const std::string& path);
    [[nodiscard]] std::vector<std::string> artistCollectionUris(const std::string& name) const;
    void toggleAlbumCollapsed(const std::string& albumKey);
    void playQueuePosition(int pos);
    void deleteQueuePosition(int pos);
    void moveQueuePosition(int from, int to);
    // Clear the whole queue (recorded for undo; see QueueUndoAction).
    void clearQueue();
    // Undo/redo the last queue mutation (move/delete/clear).
    void undoQueueAction();
    void redoQueueAction();
    void openArtist(const std::string& name);
    void openPlaylist(const std::string& name);
    void openFolder(const std::string& path);

    void syncPlaybackBar();
    void requestRebuild();

  private:
    void applyWorkerUpdate(WorkerUpdate update, IMusicBackend* sender);
    void prepareFrame(bool needsUpdate, bool needsLayout);
    void buildScene(std::uint32_t width, std::uint32_t height);
    void onPointerEvent(const PointerEvent& event);
    void onKeyboardEvent(const KeyboardEvent& event);
    // View keyboard handling (Luciole-style): Ctrl+1/2/3 switches the
    // current page's display mode; zoom and arrow/Enter navigation
    // join this. Returns true when the key was consumed.
    bool handleViewKeyboard(const KeyboardEvent& event);
    [[nodiscard]] float gridCellWidth() const;
    [[nodiscard]] bool showingGrid() const;
    void setGridZoomStep(int step);
    void setKeyboardModality(bool on);
    bool handleListNavigation(const KeyboardEvent& event);
    // Queue-page keyboard ops (Delete removes the focused row,
    // Alt+Up/Down reorders it); only reached with no text field
    // focused. Returns true when the key was consumed.
    bool handleQueueKeyboard(const KeyboardEvent& event);
    // Record a queue mutation for undo (clears the redo stack);
    // executeQueueAction applies one direction without recording.
    void recordQueueAction(QueueUndoAction action);
    void executeQueueAction(const QueueUndoAction& action, bool inverse);
    // Invalidate undo history (queue replaced by a Play action).
    void clearQueueUndo();
    // Scroll the Queue list to the currently playing track and focus
    // its row (no-op when stopped or filtered out by the find query).
    void jumpToCurrentQueueTrack();
    bool handleGridNavigation(const KeyboardEvent& event, VirtualGridAdapter* adapter, VirtualGridView* view,
                              const std::function<std::optional<std::size_t>()>& getFocus,
                              const std::function<void(std::optional<std::size_t>)>& setFocus,
                              const std::function<void(std::size_t)>& activateForced);
    // Settings page (Luciole-style nav + cards + search): row registry
    // for in-place search filtering without rebuilding the scene.
    struct SettingsSearchRow {
      Node* node = nullptr;
      int card = -1;
      int page = 0;
      std::string text;
    };
    struct SettingsCardRef {
      Flex* node = nullptr;
      int page = 0;
    };
    void registerSettingsRow(Node* node, int card, int page, const std::string& text);
    void applySettingsSearch();
    void selectSettingsSection(int index);
    void updateSettingsTitle();
    void onSettingsResetClicked();
    void disarmSettingsReset();
    void clearSettingsSearch();
    void openSettingsDialog();
    void closeSettingsDialog();
    // First-launch MPD setup dialog (also reused as the connection
    // editor from Settings): detects a local MPD first, then collects
    // host/port/password or a socket path and reconnects live.
    void openSetupDialog(bool firstRun);
    void dismissSetupDialog();
    void submitSetupDialog();
    // First-run onboarding wizard (Local + MPD steps, each skippable):
    // validated choices are saved at Finish; Esc/dismiss saves only
    // what was already validated. Reopenable from Settings → Source.
    void openOnboarding();
    void finishOnboarding();
    void onboardingContinueFromWelcome();
    void onboardingBack();
    void onboardingContinueFromLocal();
    void onboardingSkipLocal();
    void onboardingSkipMpd();
    void onboardingContinueFromMpd();
    void testOnboardingMpd();
    [[nodiscard]] std::optional<MpdEndpoint> onboardingMpdCandidate(std::string& error) const;
    [[nodiscard]] bool onboardingMpdTested() const;
    // Live MPD backend for Settings connection test/apply (browsing
    // first, then playback); falls back to a throwaway prober.
    IMusicBackend* mpdConfigWorker();
    IMusicBackend* ensureMpdProber();
    [[nodiscard]] ResolvedMpdEndpoint resolveEffectiveMpdEndpoint() const;
    void initMpris();
    void goToPage(Page page);
    void toggleQueueView();
    void openQueueView();
    void closeQueueView();
    void toggleNowPlayingView();
    void toggleLyricsView();
    void closeLyricsView();
    void openNowPlayingView();
    void closeNowPlayingView();
    void requestLayout();
    void rebuildVisibleAlbums();
    [[nodiscard]] const SortSpec* sortSpecFor(Page page) const;
    void setSort(Page page, SortSpec spec);
    // Header-click sort cycle for one field: asc -> desc -> default
    // (library) order -> asc...
    void toggleSortCycle(Page page, const std::string& field);
    [[nodiscard]] std::string sortSummary(Page page) const;
    void showSortMenu(Page page, Node* anchor, float offsetX, float offsetY);
    const Album* findAlbum(const std::string& key) const;
    [[nodiscard]] std::filesystem::path artCachePathFor(const Album& album) const;
    [[nodiscard]] std::filesystem::path artCachePathForKey(const std::string& key) const;
    [[nodiscard]] std::string artPathForKey(const std::string& key);
    void rebuildArtistDetail();
    void applyArtistArtwork(ArtistArtworkUpdate update);
    void requestFolderListing(const std::string& path);
    void navigateUpFolder();
    void adoptFolderListing(const FolderListing& listing);
    // Miller (columns) view for Folders: one level per path component,
    // each backed by its own TrackListAdapter clone.
    struct MillerLevel {
      std::string path;
      FolderListing listing;
      std::vector<std::size_t> counts;
      FolderListing filtered;
      std::vector<std::size_t> filteredCounts;
      bool loaded = false;
    };
    void initMillerFromPath(const std::string& path);
    void refreshMillerLevels();
    void requestMillerListing(const std::string& path);
    void openMillerFolder(int column, const std::string& path);
    void updateArtworkImage(Image& image, const std::string& key);
    void refreshStatusLabels();
    void applySearchFilters();
    // Rebuild m_visibleQueue from the playback queue + find query
    // (copies keep their real queue position in Track::pos).
    void rebuildVisibleQueue();
    void rebuildVisiblePlaylistTracks();
    void applyGlobalSearch();
    void rebuildSearchResultsPanel();
    void activateSearchResult(GlobalSearchKind kind, std::size_t index);
    void activateSearchSelection();
    void moveSearchSelection(int delta);
    void toggleGlobalSearch();
    void closeGlobalSearch();
    void clearActiveSearch();
    void setSearchExpanded(bool expanded);
    void recordSearchHistory(const std::string& query);
    void queueSearchApply();
    void queueGlobalSearchApply();
    void syncNowPlaying();
    void syncSidebarHandle();
    // Push the current palette into FollowsColorScheme icon themes
    // (codecs::setIconColorScheme) and invalidate cached icon
    // textures so they re-decode with the new stylesheet.
    void applyIconColorScheme();
    // Audio-outputs popup (playback bar, click-toggle): independent
    // per-output switches, refreshed in place on OutputsUpdate.
    void showOutputsPopup(bool requestLoad = true);
    void hideOutputsPopup();
    void toggleOutputsPopup();
    void refreshOutputsPopup();
    void sidebarHandlePressed(float sceneX);
    void sidebarHandleMoved(float sceneX);
    // Tooltip host side: the lib only stores tooltip text on the
    // hovered InputArea; rendering the popup is the app's job.
    void onTooltipHoverChanged(InputArea* newArea);
    void dismissTooltipPopup();
    void showTooltip();
    void refreshTooltip();
    [[nodiscard]] std::string tooltipTextOf(InputArea* area) const;
    KeyBinding& bindingRef(KeyAction action);
    [[nodiscard]] KeyBinding bindingFor(KeyAction action) const;
    [[nodiscard]] static KeyBinding defaultBindingFor(KeyAction action);
    [[nodiscard]] static std::string describeBinding(const KeyBinding& binding);
    void setBinding(KeyAction action, const KeyBinding& binding);
    void resetBinding(KeyAction action);
    void resetAllBindings();
    void beginCapture(KeyAction action);
    [[nodiscard]] bool matchesBinding(const KeyBinding& binding, const KeyboardEvent& event) const;

    WaylandConnection m_wayland;
    // Wayland clipboard transport for lib Input fields (paste/cut/copy
    // in text fields are no-ops without a TextClipboard provider).
    std::unique_ptr<WaylandClipboard> m_clipboard;
    GlSharedContext m_glShared;
    RenderContext m_renderContext;
    // Dropdown host for Select controls (popup child of the main
    // toplevel); declared after connection/renderer so it destructs first.
    SelectDropdownPopup m_selectDropdown;
    AsyncTextureCache m_asyncTextures;
    AnimationManager m_animations;
    InputDispatcher m_inputDispatcher;
    // Active music backend (MPD today; see src/backend/backend.hpp).
    // Browsing and playback sources are independent: m_worker is the
    // browsing backend (library surface), m_playbackWorker the one
    // feeding the playback bar/MPRIS. They alias the same instance
    // while their kinds match; ownership lives in exactly one slot.
    std::unique_ptr<IMusicBackend> m_browseOwned;
    std::unique_ptr<IMusicBackend> m_playbackOwned;
    IMusicBackend* m_worker = nullptr;
    IMusicBackend* m_playbackWorker = nullptr;
    BackendCapabilities m_backendCapabilities;
    BackendCapabilities m_playbackCapabilities;
    BackendKind m_browseKind = BackendKind::Mpd;
    BackendKind m_playbackKind = BackendKind::Mpd;
    Button* m_sourceButton = nullptr;
    std::string m_localMusicDir;
    Input* m_localDirInput = nullptr;
    std::string m_localDirText;
    std::string m_localDirError;
    // Local playback of the server's HTTP stream via mpv (started
    // when a stream output is enabled and MPD is playing).
    std::unique_ptr<LocalStreamPlayer> m_streamPlayer;
    FolderChooser m_folderChooser;
    bool m_localStreamPlayback = false; // opt-in; loaded from settings at startup
    NoctaliaPaletteWatcher m_paletteWatcher;
    PortalAppearance m_portalAppearance;

    std::unique_ptr<SiriniaWindowSurface> m_surface;
    std::unique_ptr<Node> m_sceneRoot;
    // Playback bar subtree, built once and reattached across scene
    // rebuilds so its layout never shifts when pages toggle.
    std::unique_ptr<Node> m_playbackBarWidget;
    Node* m_playbackBarNode = nullptr;
    Node* m_background = nullptr;
    Flex* m_mainColumn = nullptr;
    // Sidebar rail width, persisted in settings.txt.
    float m_sidebarWidth = 48.0F;
    Flex* m_sidebarNode = nullptr;
    InputArea* m_sidebarHandle = nullptr;
    bool m_sidebarDragging = false;
    float m_sidebarDragStartX = 0.0F;
    float m_sidebarDragStartWidth = 0.0F;
    wl_output* m_output = nullptr;
    Renderer* m_renderer = nullptr;

    bool m_shutdown = false;
    bool m_rebuildRequested = true;
    bool m_pointerInside = false;
    std::uint32_t m_lastWidth = 0;
    std::uint32_t m_lastHeight = 0;
    std::chrono::steady_clock::time_point m_nextRefresh{};
    std::chrono::steady_clock::time_point m_nextPlaylistSync{};
    // Last failed stored-playlist mutation, shown in the sidebar
    // error label for a few seconds (worker PlaylistOperation).
    std::string m_playlistError;
    std::chrono::steady_clock::time_point m_playlistErrorDeadline{};

    // Library / playback state, mutated only on the UI thread.
    LibrarySnapshot m_library;
    PlaybackSnapshot m_playback;
    std::vector<ArtistInfo> m_artists;
    Page m_page = Page::Albums;
    // Queue and Now Playing are toggle full-page views over the
    // current section, not sidebar destinations: remember the page
    // underneath (shared, since only one overlay page is open at a
    // time) so closing returns there and the sidebar keeps its
    // selection.
    Page m_pageBeforeOverlay = Page::Albums;
    std::string m_artistFilter;
    std::string m_selectedAlbumKey;
    bool m_albumOpenedFromArtist = false;
    std::string m_selectedPlaylist;
    std::vector<Track> m_playlistTracks;
    bool m_playlistTracksLoaded = false;
    // Playlist-detail find/filter: filtered copy (real playlist index
    // kept in Track::pos) backing the adapter while the query is
    // non-empty, mirroring the queue find model.
    std::string m_playlistQuery;
    std::vector<Track> m_visiblePlaylistTracks;
    std::string m_selectedArtist;
    std::vector<const Album*> m_artistAlbums;
    std::vector<Track> m_artistTracks;
    std::vector<ArtistGroupedItem> m_artistGroupedItems;
    std::set<Page> m_hiddenNavPages;
    bool m_albumsListView = false;
    bool m_artistsGridView = false;
    bool m_playlistsGridView = false;
    // Folders display mode by segmented index: 0 grid, 1 list, 2 columns (Miller).
    int m_foldersViewMode = 1;
    SortSpec m_albumsSort;
    SortSpec m_artistsSort;
    SortSpec m_tracksSort;
    SortSpec m_playlistsSort;
    SortSpec m_foldersSort;
    std::vector<TrackColumnDef> m_trackColumns;
    std::string m_lastActivationKey;
    std::chrono::steady_clock::time_point m_lastActivationTime{};
    std::unordered_set<std::string> m_collapsedAlbums;
    ArtistArtworkProvider m_artistArtwork;
    IconResolver m_iconResolver;
    std::unique_ptr<MprisServer> m_mpris;
    std::unordered_map<std::string, std::string> m_artistArtByName;
    bool m_artistImagesEnabled = true;
    std::string m_folderPath;
    FolderListing m_folderListing;
    std::vector<std::size_t> m_folderTrackCounts;
    bool m_folderLoaded = false;
    // nullopt = no listing request in flight. A plain "" cannot be the
    // sentinel: "" is also the root folder path.
    std::optional<std::string> m_folderRequestedFor;
    std::string m_folderError;
    std::vector<MillerLevel> m_millerLevels;
    std::array<std::unique_ptr<TrackListAdapter>, 6> m_millerListAdapters;
    std::array<ScrollViewState, 6> m_millerScrollStates{};
    std::array<VirtualListView*, 6> m_millerListViews{};
    std::unordered_set<std::string> m_millerRequested;
    std::unordered_map<std::string, FolderListing> m_folderCache;
    std::vector<AudioOutputInfo> m_audioOutputs;
    bool m_audioOutputsLoaded = false;
    std::string m_audioOutputsError;
    DatabaseUpdateState m_databaseUpdateState = DatabaseUpdateState::Idle;
    // Debug/testing aids: MPDPLAYER_START_PAGE, MPDPLAYER_TEST_OPEN_ALBUM,
    // MPDPLAYER_TEST_ARTIST and MPDPLAYER_TEST_FOLDER.
    bool m_testOutputsPopup = false;
    bool m_testSourceMenu = false;
    std::string m_testOpenAlbum;
    std::string m_testPlaylist;
    std::string m_testArtist;
    std::string m_testFolder;
    bool m_testAlbumApplied = false;
    std::vector<const Album*> m_visibleAlbums;

    // Search state (Phase 6): per-page contextual queries with filtered
    // copies for the adapters, plus the Ctrl+K global overlay.
    std::string m_albumsQuery;
    std::string m_artistsQuery;
    std::string m_tracksQuery;
    std::string m_foldersQuery;
    std::string m_playlistsQuery;
    // Queue find/filter (overlay page: cleared on open/close, not by
    // sidebar-tab switches). m_visibleQueue always backs the queue
    // adapter — a full copy when the query is empty, a filtered copy
    // (real positions preserved in Track::pos) otherwise.
    std::string m_queueQuery;
    std::vector<Track> m_visibleQueue;
    // Two-step Clear guard in the Queue header: first click arms
    // ("Click again to clear"), second within the deadline clears.
    bool m_clearArmed = false;
    std::chrono::steady_clock::time_point m_clearArmDeadline{};
    std::vector<ArtistInfo> m_visibleArtists;
    std::vector<PlaylistInfo> m_visiblePlaylists;
    std::vector<Track> m_visibleTracks;
    FolderListing m_filteredFolderListing;
    std::vector<std::size_t> m_filteredFolderCounts;
    bool m_searchPending = false;
    std::chrono::steady_clock::time_point m_searchDeadline{};
    bool m_searchFieldFocused = false;
    bool m_globalSearchOpen = false;
    std::string m_globalQuery;
    GlobalSearchResults m_globalResults;
    std::vector<std::pair<GlobalSearchKind, std::size_t>> m_globalFlat;
    int m_searchSelection = 0;
    bool m_globalSearchPending = false;
    std::chrono::steady_clock::time_point m_globalSearchDeadline{};
    std::vector<std::string> m_searchHistory;
    KeyBinding m_bindTogglePause{XKB_KEY_space, 0};
    KeyBinding m_bindNext{XKB_KEY_n, KeyMod::Ctrl};
    KeyBinding m_bindPrevious{XKB_KEY_p, KeyMod::Ctrl};
    KeyBinding m_bindGlobalSearch{XKB_KEY_k, KeyMod::Ctrl};
    KeyBinding m_bindBack{XKB_KEY_Escape, 0};
    KeyBinding m_bindUndo{XKB_KEY_z, KeyMod::Ctrl};
    KeyBinding m_bindRedo{XKB_KEY_y, KeyMod::Ctrl};
    std::vector<QueueUndoAction> m_undoStack;
    std::vector<QueueUndoAction> m_redoStack;
    std::optional<KeyAction> m_captureAction;

    // Artwork bookkeeping: key -> cache file, plus per-session request marks.
    std::unordered_map<std::string, std::string> m_artByKey;
    std::unordered_set<std::string> m_artRequested;
    std::unordered_set<std::string> m_artFailed;
    std::string m_barArtKey;
    std::string m_barArtPath;

    std::unique_ptr<AlbumGridAdapter> m_albumAdapter;
    std::unique_ptr<EntityGridAdapter> m_entityGridAdapter;
    std::unique_ptr<TrackListAdapter> m_listAdapter;
    ScrollViewState m_albumScrollState{};
    ScrollViewState m_listScrollState{};
    ScrollViewState m_detailScrollState{};
    ScrollViewState m_artistScrollState{};
    ScrollViewState m_albumDetailScrollState{};
    ScrollViewState m_globalSearchScrollState{};
    ScrollViewState m_settingsScrollState{};
    int m_settingsSection = 0;
    bool m_settingsDialogOpen = false;
    bool m_settingsDialogJustOpened = false;
    std::string m_settingsQuery;
    std::vector<SettingsSearchRow> m_settingsSearchRows;
    std::vector<SettingsCardRef> m_settingsCards;
    std::vector<Flex*> m_settingsPages;
    std::vector<Flex*> m_settingsHeadings;
    std::vector<Button*> m_settingsNavButtons;
    Input* m_settingsSearchInput = nullptr;
    Label* m_settingsTitle = nullptr;
    Button* m_settingsResetButton = nullptr;
    bool m_settingsResetArmed = false;
    // Name-prompt / confirm modal (playlist create, rename, save-as,
    // destructive confirms). One reusable dialog, purpose-driven.
    enum class PromptPurpose : std::uint8_t {
      None,
      NewPlaylist,
      RenamePlaylist,
      SaveQueueCreate,
      AddTracksToNewPlaylist,
      AddFolderToNewPlaylist,
      ConfirmDeletePlaylist,
      ConfirmClearPlaylist,
      ConfirmReplacePlaylist,
    };
    void openPrompt(PromptPurpose purpose, std::string title, std::string caption, std::string initial,
                    std::string confirmLabel, bool confirmMode, std::string playlistName = {},
                    std::vector<std::string> uris = {}, std::string folderPath = {});
    void dismissPrompt();
    void submitPrompt();
    void showAddToPlaylistPicker(Node* anchor, float offsetX, float offsetY, std::vector<std::string> uris);
    void showAddFolderToPlaylistPicker(Node* anchor, float offsetX, float offsetY, const std::string& path);
    void showSaveQueuePicker(Node* anchor, float offsetX, float offsetY, int mode);
    bool m_promptOpen = false;
    bool m_promptJustOpened = false;
    PromptPurpose m_promptPurpose = PromptPurpose::None;
    bool m_promptConfirm = false;
    std::string m_promptTitle;
    std::string m_promptCaption;
    std::string m_promptConfirmLabel;
    std::string m_promptInitial;
    std::string m_promptText;
    std::string m_promptError;
    std::string m_promptPlaylistName;
    std::string m_promptPath;
    std::vector<std::string> m_promptUris;
    Input* m_promptInput = nullptr;

    // MPD setup dialog state. m_mpdEndpoint is the effective endpoint
    // resolved at startup (env > saved > default) and updated when the
    // dialog saves a new one. Field texts mirror the dialog inputs.
    ResolvedMpdEndpoint m_mpdEndpoint;
    // Outbound stream URL hint (Phase C): the httpd/shout listener is
    // mpd.conf on the server; these settings only shape the hint shown
    // in the devices popup / Settings → MPD. Loaded at startup from
    // `mpd.streamPort` / `mpd.streamPath`; the *Text mirrors are the
    // Settings input contents while editing.
    unsigned m_streamPort = 8000;
    std::string m_streamPath = "mpd.flac";
    std::string m_streamPortText = "8000";
    // Appearance settings (config.toml [appearance]); the palette
    // watcher reads these through its provider each poll.
    std::string m_appearanceMode = "auto";
    std::string m_appearanceScheme = "auto";
    bool m_reduceAnimations = false;
    std::string m_appearanceBuiltin = "Ayu";
    std::string m_appearanceCustom;
    // Custom-mode key-color overrides (stored), field staging, and
    // the temporary preview set (nullopt = not previewing).
    std::map<ColorRole, std::string> m_customColors;
    std::map<ColorRole, std::string> m_customStaged;
    std::optional<std::map<ColorRole, std::string>> m_customPreview;
    std::optional<ColorRole> m_colorPickerRole;
    std::string m_appearanceNote;
    bool m_windowControls = false;
    bool m_windowFullscreen = false;
    std::string m_streamPathText = "mpd.flac";
    std::string m_streamSettingsError;
    Input* m_streamPortInput = nullptr;
    std::array<Input*, 6> m_customColorInputs{};
    Input* m_streamPathInput = nullptr;
    MpdLocalProbe m_setupProbe;
    bool m_setupDialogOpen = false;
    bool m_setupDialogJustOpened = false;
    bool m_setupFirstRun = true;
    bool m_setupAwaitingConnection = false;
    std::string m_setupHost;
    std::string m_setupPortText;
    std::string m_setupPassword;
    std::string m_setupError;
    Input* m_setupHostInput = nullptr;
    Input* m_setupPortInput = nullptr;
    Input* m_setupPasswordInput = nullptr;
    // Onboarding wizard state (steps: 0 welcome/toggles, 1 local,
    // 2 MPD, 3 done). m_obLocalValidated/m_obMpdTestedValid track the
    // per-step validation Finish/dismiss relies on.
    bool m_onboardingOpen = false;
    bool m_onboardingJustOpened = false;
    int m_obStep = 0;
    bool m_obEnableLocal = true;
    bool m_obEnableMpd = true;
    bool m_obLocalValidated = false;
    std::string m_obLocalDir;
    std::string m_obLocalError;
    Input* m_obLocalInput = nullptr;
    std::string m_obMpdHost;
    std::string m_obMpdPortText;
    std::string m_obMpdPassword;
    std::string m_obMpdMessage;
    bool m_obMpdMessageIsError = false;
    bool m_obProbeAwaiting = false;
    bool m_obMpdTestedValid = false;
    bool m_obMpdWasConfigured = false; // wizard reopened from Settings
    MpdEndpoint m_obTestedEndpoint;
    MpdEndpoint m_obPendingEndpoint;
    Input* m_obMpdHostInput = nullptr;
    Input* m_obMpdPortInput = nullptr;
    Input* m_obMpdPasswordInput = nullptr;
    // Throwaway MPD backend probing a candidate endpoint while no
    // live MPD worker exists (wizard/Settings on a Local-only setup).
    std::unique_ptr<IMusicBackend> m_mpdProber;
    // Settings → MPD inline connection editor (one connection-string
    // field + password): Test probes the candidate on a throwaway
    // connection; Apply (enabled only for the exact tested candidate)
    // saves it and reconnects. Synced from the effective endpoint when
    // Settings opens.
    Input* m_connInput = nullptr;
    Input* m_connPasswordInput = nullptr;
    std::string m_connText;
    std::string m_connPassword;
    bool m_connProbeAwaiting = false;
    bool m_connApplyAwaiting = false;
    bool m_connTestedValid = false;
    bool m_connMessageIsError = false;
    std::string m_connMessage;
    MpdEndpoint m_connTestedEndpoint;
    MpdEndpoint m_connPendingEndpoint;
    Label* m_settingsNoResults = nullptr;
    ScrollView* m_settingsBodyScroll = nullptr;
    ScrollViewState m_artistsGridScrollState{};
    ScrollViewState m_playlistsGridScrollState{};
    ScrollViewState m_foldersGridScrollState{};

    // Persistent playback-bar / sidebar widgets, updated in place so the
    // one-second playback refresh never rebuilds the scene.
    Label* m_statusLabel = nullptr;
    Label* m_errorLabel = nullptr;
    Label* m_statsLabel = nullptr;
    Label* m_nowTitle = nullptr;
    Button* m_barArtistButton = nullptr;
    Button* m_barAlbumButton = nullptr;
    Label* m_barSeparatorLabel = nullptr;
    Label* m_timeLabel = nullptr;
    Label* m_durationLabel = nullptr;
    Button* m_playPauseButton = nullptr;
    Button* m_shuffleButton = nullptr;
    Button* m_repeatButton = nullptr;
    Button* m_consumeButton = nullptr;
    Button* m_queueButton = nullptr;
    Button* m_lyricsButton = nullptr;
    Button* m_outputsButton = nullptr;
    std::unique_ptr<Node> m_outputsPopupWidget;
    std::unique_ptr<Node> m_outputsPopupOverlayWidget;
    Node* m_outputsPopupNode = nullptr;
    Node* m_outputsPopupOverlayNode = nullptr;
    bool m_outputsPopupVisible = false;
    std::vector<std::pair<int, Toggle*>> m_outputsPopupToggles;
    std::unique_ptr<Node> m_menuWidget;
    std::unique_ptr<Node> m_menuOverlayWidget;
    Node* m_menuNode = nullptr;
    Node* m_menuOverlayNode = nullptr;
    bool m_menuVisible = false;
    std::optional<Track> m_npOverrideTrack;
    // Lyrics panel (track details): fetched on demand for the track
    // in m_lyricsUri, rendered only when the active backend supports
    // lyrics (m_backendCapabilities.lyrics).
    std::string m_lyricsUri;
    bool m_lyricsLoaded = false;
    std::vector<LyricLine> m_lyricsLines;
    ScrollView* m_lyricsScrollView = nullptr;
    ScrollViewState m_lyricsScrollState{};
    std::vector<Button*> m_lyricButtons;
    std::vector<double> m_lyricTimes;
    int m_lyricHighlighted = -2;
    std::chrono::steady_clock::time_point m_playbackUpdatedAt{};
    Slider* m_progressBar = nullptr;
    Image* m_nowArtwork = nullptr;
    Button* m_artButton = nullptr; // artwork button (managed glyph = placeholder)
    VirtualGridView* m_albumGrid = nullptr;
    VirtualGridView* m_entityGrid = nullptr;
    VirtualListView* m_listView = nullptr;
    int m_gridZoomStep = 2;
    float m_zoomScrollAccum = 0.0F;
    bool m_keyboardModality = false;
    std::uint32_t m_keyboardModifiers = 0;
    Label* m_searchCountLabel = nullptr;
    Input* m_searchInput = nullptr;
    Button* m_searchIconButton = nullptr;
    Flex* m_searchSpacer = nullptr;
    bool m_searchExpanded = false;
    const std::string* m_activeSearchQuery = nullptr;
    Input* m_globalSearchInput = nullptr;
    Flex* m_searchResultsBox = nullptr;
    // Expanded Now Playing (track details) page widgets. Metadata
    // rows are built per track; only the artwork is synced in place.
    Image* m_npArtwork = nullptr;
    Glyph* m_npArtPlaceholder = nullptr;
    std::string m_npArtKey;
    std::string m_npArtPath;
    std::string m_npUri;
    InputArea* m_tooltipArea = nullptr;
    bool m_tooltipPending = false;
    std::chrono::steady_clock::time_point m_tooltipDeadline{};
    bool m_tooltipVisible = false;
    std::string m_tooltipText;
    std::unique_ptr<Node> m_tooltipWidget;
    Node* m_tooltipNode = nullptr;
    Label* m_tooltipLabel = nullptr;
    std::shared_ptr<void> m_aliveGuard = std::make_shared<int>(0);
  };

} // namespace mpdplayer
