libroot = static_library('root',
    ['import.c', 'export.c', 'open.c', 'ext4_writer.c', 'ext4_reader.c'],
    include_directories: root_include,
    dependencies: root_libarchive,
    override_options: ['c_std=gnu2x'])

root_libraries = [libroot]

root = declare_dependency(link_with: libroot, include_directories: root_include)
