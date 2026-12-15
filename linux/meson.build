if host_machine.cpu_family() != 'aarch64'
    error('The Linux kernel only runs on ARM64 hosts')
endif

root_include = include_directories('.')
root_libarchive = dependency('libarchive', required: false)
if not root_libarchive.found()
    root_libarchive = declare_dependency(
        dependencies: cc.find_library('archive', required: false),
        include_directories: include_directories('../deps/libarchive/libarchive'))
endif

subdir('emu')
subdir('machine')
subdir('kernel')
subdir(get_option('root'))

libresolv = cc.find_library('resolv')

liblinux_host = static_library('linux_host', ['linux.c', 'host_net.c'],
    dependencies: [root, kernel, machine, emu])
linux = declare_dependency(
    link_with: liblinux_host,
    dependencies: [root, kernel, machine, emu, libresolv],
    include_directories: include_directories('.'))

custom_target('liblinux',
    command: ['xcrun', 'libtool', '-static', '-o', '@OUTPUT@', '@INPUT@'],
    input: [liblinux_host, libkernel, build_linux[0], libmachine, libemu] + root_libraries,
    output: 'liblinux.a')

if not meson.is_cross_build()
    executable('ish', 'main.c', dependencies: linux)
endif
