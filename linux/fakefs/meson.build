libroot = static_library('root',
    ['archive.c', 'host.c', 'metadata.c', 'log.c', 'trampoline.S', '../../tools/fakefs.c', '../../util/fchdir.c'],
    include_directories: [includes, root_include],
    dependencies: [root_libarchive, sqlite3, threads])
root_libraries = [libroot, libfakefs]

root = declare_dependency(
    link_with: root_libraries,
    dependencies: [root_libarchive, sqlite3, threads],
    include_directories: root_include)
