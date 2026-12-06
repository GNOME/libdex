libdex_sources = [
  'dex-aio.c',
  'dex-aio-backend.c',
  'dex-async-pair.c',
  'dex-async-result.c',
  'dex-block.c',
  'dex-cancellable.c',
  'dex-channel.c',
  'dex-thunk.c',
  'dex-deferred.c',
  'dex-generator.c',
  'dex-generator-functional.c',
  'dex-tuple.c',
  'dex-delayed.c',
  'dex-disowned.c',
  'dex-enums.c',
  'dex-error.c',
  'dex-fd.c',
  'dex-fiber.c',
  'dex-file.c',
  'dex-coroutine.c',
  'dex-future.c',
  'dex-future-weak-object.c',
  'dex-future-list-model.c',
  'dex-future-select.c',
  'dex-gate.c',
  'dex-future-set.c',
  'dex-gdbus.c',
  'dex-gio.c',
  'dex-graph.c',
  'dex-init.c',
  'dex-infinite.c',
  'dex-limiter.c',
  'dex-main-scheduler.c',
  'dex-object.c',
  'dex-platform.c',
  'dex-posix-aio-backend.c',
  'dex-posix-aio-future.c',
  'dex-promise.c',
  'dex-scheduler.c',
  'dex-state-machine.c',
  'dex-task-group.c',
  'dex-semaphore.c',
  'dex-socket-wait.c',
  'dex-stack.c',
  'dex-static-future.c',
  'dex-test.c',
  'dex-thread.c',
  'dex-thread-pool.c',
  'dex-thread-pool-scheduler.c',
  'dex-thread-pool-worker.c',
  'dex-thread-storage.c',
  'dex-timeout.c',
  'dex-version.c',
  'dex-waiter.c',
  'dex-work-queue.c',
  'dex-work-stealing-queue.c',
]

libdex_headers = [
  'dex-aio.h',
  'dex-async-pair.h',
  'dex-async-result.h',
  'dex-block.h',
  'dex-cancellable.h',
  'dex-channel.h',
  'dex-closure.h',
  'dex-deferred.h',
  'dex-generator.h',
  'dex-tuple.h',
  'dex-delayed.h',
  'dex-enums.h',
  'dex-error.h',
  'dex-fiber.h',
  'dex-future.h',
  'dex-coroutine.h',
  'dex-future-list-model.h',
  'dex-future-set.h',
  'dex-gdbus.h',
  'dex-gio.h',
  'dex-graph.h',
  'dex-init.h',
  'dex-limiter.h',
  'dex-main-scheduler.h',
  'dex-object.h',
  'dex-platform.h',
  'dex-promise.h',
  'dex-scheduler.h',
  'dex-state-machine.h',
  'dex-task-group.h',
  'dex-static-future.h',
  'dex-test.h',
  'dex-thread.h',
  'dex-thread-pool.h',
  'dex-thread-pool-scheduler.h',
  'dex-timeout.h',
  'dex-version-macros.h',
  'libdex.h',
]

libdex_deps = [
  glib_dep,
]

features_conf = configuration_data()
features_conf.set10('HAVE_GDBUS_CODEGEN', have_gdbus_codegen)

pkgconfig_vars = []
libdex_dep_variables = {}

if have_gdbus_codegen
  codegen_path = '@0@/libdex-@1@/dex-gdbus-codegen-extension.py'.format(get_option('libexecdir'), api_version)
  pkgconfig_vars += ['gdbus_codegen_extension=${prefix}/@0@'.format(codegen_path)]
  libdex_dep_variables += {'gdbus_codegen_extension': meson.current_source_dir() / 'dex-gdbus-codegen-extension.py'}

  install_data(
          sources: 'dex-gdbus-codegen-extension.py',
          install_dir : get_option('libexecdir') / 'libdex-@0@'.format(api_version)
  )
endif

if host_machine.system() != 'darwin' and cc.get_argument_syntax() != 'msvc'
  libatomic_dep = cc.find_library('atomic')
  if not cc.links('int main(){}', dependencies: [libatomic_dep])
    error('libatomic dependency is missing!')
  endif

  if libatomic_dep.found()
    libdex_deps += [libatomic_dep]
  endif
endif

if liburing_dep.found()
  libdex_sources += [
    'dex-uring-aio-backend.c',
    'dex-uring-future.c',
  ]

  libdex_deps += [liburing_dep]

  liburing_version_split = liburing_dep.version().split('.')
  liburing_version_conf = configuration_data()
  liburing_version_conf.set('DEX_URING_VERSION', meson.project_version())
  liburing_version_conf.set('DEX_URING_MAJOR_VERSION', liburing_version_split[0])
  liburing_version_conf.set('DEX_URING_MINOR_VERSION', liburing_version_split[1])

  configure_file(
            input: 'dex-uring-version.h.in',
           output: 'dex-uring-version.h',
    configuration: liburing_version_conf,
  )
endif

if host_machine.system() != 'windows'
  # Not really used on Windows now, see also
  # https://github.com/mesonbuild/meson/issues/4366
  libdex_sources += [
    'dex-unix-signal.c',
    'dex-ucontext.c',
    'dex-watch.c',
  ]
  if libucontext_dep.found()
    libdex_deps += [libucontext_dep]
  endif

  # If we're on Linux and mips we might still need asm.S.
  # But otherwise linux can do it all without any custom
  # assembler. Failure to do this might result in CET being
  # disabled for the process by GCC.
  if host_machine.system() == 'linux' and host_machine.cpu_family() == 'x86_64'
    libdex_sources += ['asm.S']
  elif ((host_machine.system() != 'linux' or host_machine.cpu_family() == 'mips') and
        host_machine.system() != 'darwin')
    libdex_sources += ['asm.S']
  endif

  libdex_headers += ['dex-unix-signal.h']
endif

version_split = meson.project_version().split('.')
version_conf = configuration_data()
major_version = version_split[0]
minor_version = version_split[1]
micro_version = version_split[2]
if micro_version[0] in ['a', 'b', 'r']
  micro_version = '0'
endif
version_conf.set('VERSION', meson.project_version())
version_conf.set('MAJOR_VERSION', major_version)
version_conf.set('MINOR_VERSION', minor_version)
version_conf.set('MICRO_VERSION', micro_version)

configure_file(
          input: 'dex-version.h.in',
         output: 'dex-version.h',
  configuration: version_conf,
        install: true,
    install_dir: join_paths(get_option('includedir'), 'libdex-@0@'.format(api_version))
)

configure_file(
          input: 'dex-features.h.in',
         output: 'dex-features.h',
  configuration: features_conf,
        install: true,
    install_dir: join_paths(get_option('includedir'), 'libdex-@0@'.format(api_version))
)

if get_option('sysprof')
  libdex_deps += [libsysprof_capture_dep]
endif

libdex_c_args = [
  deprecated_c_args,
  release_args,
  '-DG_DISABLE_CLEANUP',
  '-DG_LOG_DOMAIN="Dex"',
  '-DDEX_COMPILATION',
]

if host_machine.system() == 'darwin'
  libdex_c_args += [
    # needed for setcontext/makecontext/swapcontext
    '-D_XOPEN_SOURCE',
  ]
endif

libdex = library('dex-@0@'.format(api_version), libdex_sources,
           dependencies: libdex_deps,
                 c_args: libdex_c_args,
                install: true,
  gnu_symbol_visibility: 'hidden',
                version: '@0@.0.0'.format(api_version),
        darwin_versions: '1.0',
)

if get_option('default_library') == 'static'
  if get_option('introspection').enabled()
    error('introspection requires building a shared library!')
  endif
  libdex_static = libdex
elif get_option('default_library') == 'shared'
  libdex_static = static_library('dex-internal-@0@'.format(api_version),
                  objects: libdex.extract_all_objects(recursive: false),
             dependencies: libdex_deps,
     gnu_symbol_visibility: 'hidden',
                   c_args: libdex_c_args,
  )
else
  libdex_static = libdex.get_static_lib()
endif

libdex_static_dep = declare_dependency(
           link_whole: libdex_static,
  include_directories: include_directories('.'),
         dependencies: libdex_deps,
)

libdex_dep_sources = []

install_headers(libdex_headers, subdir: 'libdex-@0@'.format(api_version))

pkg_requires = ['gio-2.0']
if host_machine.system() != 'windows'
  pkg_requires += ['gio-unix-2.0']
endif

pkg.generate(
  description: 'Future-based programming for GLib-based applications and libraries',
    libraries: libdex,
         name: 'libdex',
     filebase: 'libdex-' + api_version,
      subdirs: 'libdex-@0@'.format(api_version),
     requires: pkg_requires,
    variables: pkgconfig_vars,
)

if get_option('introspection').enabled()
  libdex_gir_includes = ['Gio-2.0']

  if host_machine.system() != 'windows'
    libdex_gir_includes += ['GioUnix-2.0']
  endif

  libdex_gir = gnome.generate_gir(libdex,
                sources: [libdex_sources, libdex_headers],
              nsversion: api_version,
              namespace: 'Dex',
        export_packages: 'libdex-@0@'.format(api_version),
          symbol_prefix: 'dex',
      identifier_prefix: 'Dex',
        install_dir_gir: girdir,
    install_dir_typelib: typelibdir,
               includes: libdex_gir_includes,
                install: true,
                 header: 'libdex.h',
             extra_args: ['-DDEX_COMPILATION'],
  )

  libdex_dep_sources += [libdex_gir]

  if get_option('vapi')
    libdex_vapi_packages = ['gio-2.0']

    if host_machine.system() != 'windows'
      libdex_vapi_packages += ['gio-unix-2.0']
    endif

    dex_vapi = gnome.generate_vapi('libdex-@0@'.format(api_version),
            sources: libdex_gir.get(0),
            install: true,
        install_dir: join_paths(datadir, 'vala', 'vapi'),
           packages: libdex_vapi_packages,
    )
  endif

  if get_option('pygobject')
    python3 = import('python').find_installation('python3')

    pygobject_override_dir = get_option('pygobject-override-dir')
    pygobject_override_files = files('Dex.py')

    if pygobject_override_dir == ''
      pygobject_override_dir = 'gi/overrides'
    else
      # Emulate install_data behavior
      pygobject_override_dir = join_paths(get_option('prefix'), pygobject_override_dir)
    endif

    python3.install_sources(pygobject_override_files,
          pure: true,
        subdir: pygobject_override_dir)
  endif
endif

libdex_dep = declare_dependency(
            link_with: libdex,
  include_directories: include_directories('.'),
         dependencies: libdex_deps,
              sources: [libdex_dep_sources],
            variables: libdex_dep_variables,
)

meson.override_dependency('libdex-' + api_version, libdex_dep)
