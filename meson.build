project('sirinia', ['c', 'cpp'],
  version: '0.0.10',
  meson_version: '>=1.1',
  default_options: [
    'cpp_std=c++23',
    'cpp_extensions=false',
    'warning_level=0',
    'b_ndebug=if-release',
  ],
)

# App version: single source of truth is the project() version above
# (see "Versioning" in README.md). Exposed to the binary so the UI and
# startup log can show it.
add_project_arguments('-DSIRINIA_VERSION="' + meson.project_version() + '"', language: 'cpp')

# noctalia-ui is vendored verbatim in lib/ (the consumer pattern documented in
# upstream CONTRIBUTING.md: copy lib/ and run subdir('lib')). The codec pack is
# enabled so Image can decode JPEG/PNG/WebP album artwork.
noctalia_ui_build_codecs = true
subdir('lib')

libmpdclient_dep = dependency('libmpdclient', version: '>=2.22')
threads_dep = dependency('threads')
libcurl_dep = dependency('libcurl')
nlohmann_json_dep = dependency('nlohmann_json')
taglib_dep = dependency('taglib')
gio_dep = dependency('gio-2.0')

executable('sirinia',
  sources: files(
    'src/main.cpp',
    'src/app/application.cpp',
    'src/models/models.cpp',
    'src/backend/mpd/mpd_backend.cpp',
    'src/backend/mock_backend.cpp',
    'src/backend/local_backend.cpp',
    'src/backend/mpd/mpd_client.cpp',
    'src/backend/mpd/mpd_endpoint.cpp',
    'src/backend/mpd/mpd_worker.cpp',
    'src/ui/main_window.cpp',
    'src/ui/list_header.cpp',
    'src/system/icon_resolver.cpp',
    'src/system/wayland_clipboard.cpp',
    'src/system/local_stream_player.cpp',
    'src/system/folder_chooser.cpp',
    'src/system/window_surface.cpp',
    'src/system/portal_appearance.cpp',
    'src/system/mpris_server.cpp',
    'src/theme/noctalia_palette.cpp',
    'src/metadata/artist_artwork.cpp',
  ),
  dependencies: [
    noctalia_ui_dep,
    noctalia_ui_codecs_dep,
    libmpdclient_dep,
    threads_dep,
    libcurl_dep,
    nlohmann_json_dep,
    taglib_dep,
    gio_dep,
  ],
  include_directories: include_directories('src'),
  cpp_args: [
    '-Wall', '-Wextra', '-Wno-missing-field-initializers', '-Wpedantic',
    '-fno-strict-aliasing', '-fno-strict-overflow',
  ],
  install: true,
)

# Library assets (glyph font + metadata) install beside the application assets,
# mirroring the upstream shell layout: <datadir>/sirinia/assets.
install_subdir('lib/assets',
  install_dir: get_option('datadir') / 'sirinia',
)

install_data('assets/sirinia.desktop',
  install_dir: get_option('datadir') / 'applications',
)

# Unit tests for the pure-logic layers (run with `meson test`).
test_models = executable('test_models',
  sources: files(
    'tests/test_models.cpp',
    'src/models/models.cpp',
  ),
  include_directories: include_directories('src'),
)
test('models', test_models)

test_icon_resolver = executable('test_icon_resolver',
  sources: files(
    'tests/test_icon_resolver.cpp',
    'src/system/icon_resolver.cpp',
  ),
  dependencies: [
    dependency('gio-2.0'),
    noctalia_ui_dep,
  ],
  include_directories: include_directories('src'),
)
test('icon-resolver', test_icon_resolver)

test_theme = executable('test_theme',
  sources: files(
    'tests/test_theme.cpp',
    'src/theme/noctalia_palette.cpp',
  ),
  dependencies: [
    noctalia_ui_dep,
  ],
  include_directories: include_directories('src'),
)
test('theme', test_theme)

test_mpd_endpoint = executable('test_mpd_endpoint',
  sources: files(
    'tests/test_mpd_endpoint.cpp',
    'src/backend/mpd/mpd_endpoint.cpp',
  ),
  include_directories: include_directories('src'),
)
test('mpd-endpoint', test_mpd_endpoint)

# Sandbox-gated playlist integration test: builds always, runs (and
# really connects) only when SIRINIA_TEST_MPD_PORT is set; see
# tests/test_mpd_playlists.cpp and tests/sandbox-mpd.sh.
test_mpd_playlists = executable('test_mpd_playlists',
  sources: files(
    'tests/test_mpd_playlists.cpp',
    'src/backend/mpd/mpd_client.cpp',
    'src/backend/mpd/mpd_endpoint.cpp',
    'src/backend/mpd/mpd_worker.cpp',
    'src/models/models.cpp',
  ),
  dependencies: [
    noctalia_ui_dep,
    libmpdclient_dep,
    threads_dep,
  ],
  include_directories: include_directories('src'),
)
test('mpd-playlists', test_mpd_playlists)

# Gated clipboard harness (needs a live compositor + touches the user
# clipboard): builds always, runs only with SIRINIA_TEST_CLIPBOARD=1.
test_clipboard = executable('test_clipboard',
  sources: files(
    'tests/test_clipboard.cpp',
    'src/system/wayland_clipboard.cpp',
  ),
  dependencies: [
    noctalia_ui_dep,
  ],
  include_directories: include_directories('src'),
)
test('clipboard', test_clipboard)

foreach icon_size : ['512x512', '256x256', '128x128', '64x64']
  install_data(files('assets/icons/hicolor' / icon_size / 'apps' / 'sirinia.png'),
    install_dir: get_option('datadir') / 'icons' / 'hicolor' / icon_size / 'apps',
  )
endforeach
