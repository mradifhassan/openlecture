# Open Lecture — native GTK4 desktop client for educational YouTube lectures.
project('openlecture', 'c',
  version: '3.0.2',
  license: 'AGPL-3.0',
  default_options: [
    'c_std=c11',
    'warning_level=1',
    'buildtype=release',
  ],
)

# ---------------------------------------------------------------- dependencies
gtk4_dep = dependency('gtk4', version: '>=4.0')
sdl2_dep = dependency('sdl2')
cairo_dep = dependency('cairo')
pango_dep = dependency('pango')
pangocairo_dep = dependency('pangocairo')
curl_dep = dependency('libcurl')
jsonc_dep = dependency('json-c')
glib_dep = dependency('glib-2.0', version: '>=2.60')
gobject_dep = dependency('gobject-2.0')
ffmpeg_deps = [
    dependency('libavformat'),
    dependency('libavcodec'),
    dependency('libswscale'),
    dependency('libswresample'),
    dependency('libavutil'),
]

# ---------------------------------------------------------------- resources
gnome = import('gnome')
app_resources = gnome.compile_resources(
  'openlecture-resources',
  'data/openlecture.gresource.xml',
  source_dir: 'data',
  c_name: 'openlecture',
)

# ---------------------------------------------------------------- include dirs
inc_dirs = include_directories('include')

# ---------------------------------------------------------------- sources
sources = [
  'src/main.c',
  'src/app.c',
  'src/smoke.c',
  'src/config.c',
  'src/storage.c',
  'src/api.c',
  'src/stream_formats.c',
  'src/catalog.c',
  'src/router.c',
  'src/platform.c',
  'src/player.c',
  'src/ui/widgets/video_card.c',
  'src/ui/widgets/avatar.c',
  'src/ui/widgets/seekbar.c',
  'src/ui/widgets/icon_render.c',
  'src/ui/widgets/card_pool.c',
  'src/ui/widgets/flow_wrap.c',
  'src/ui/widgets/thumb_async.c',
  'src/ui/views/home.c',
  'src/ui/views/watch.c',
  'src/ui/views/search.c',
  'src/ui/views/channel.c',
  'src/ui/views/playlist.c',
  'src/ui/views/library.c',
  'src/ui/views/isolated.c',
]

subdir('src/catalog_data')
sources += catalog_data_sources

# A Windows resource gives the .exe its own taskbar/Explorer icon.
if host_machine.system() == 'windows'
  windows = import('windows')
  sources += windows.compile_resources(
    'data/openlecture.rc',
    include_directories: include_directories('data'),
    depend_files: files('data/openlecture.ico'),
  )
endif

# ---------------------------------------------------------------- executable
executable('openlecture',
  sources, app_resources,
  include_directories: inc_dirs,
  install: true,
  dependencies: [
    gtk4_dep, sdl2_dep, cairo_dep, pango_dep, pangocairo_dep,
    curl_dep, jsonc_dep, glib_dep, gobject_dep,
  ] + ffmpeg_deps,
)

# ---------------------------------------------------------------- install
install_data('data/com.openlecture.desktop',
  install_dir: join_paths(get_option('datadir'), 'applications'),
)
install_subdir('data/icons/hicolor',
  install_dir: join_paths(get_option('datadir'), 'icons'),
  exclude_files: 'index.theme',
)
