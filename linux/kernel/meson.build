elf2macho = meson.project_source_root() / 'tools/elf2macho'
kernel_elf2macho = custom_target('elf2macho',
    command: [
        'env', '-u', 'GOOS', '-u', 'GOARCH', 'CGO_ENABLED=0',
        find_program('go'), '-C', elf2macho,
        'build', '-o', meson.current_build_dir() / 'elf2macho', '.',
    ],
    depend_files: files(
        '../../tools/elf2macho/go.mod',
        '../../tools/elf2macho/image.go',
        '../../tools/elf2macho/macho.go',
        '../../tools/elf2macho/main.go',
        '../../tools/elf2macho/relocate.go'),
    output: 'elf2macho')

libkernel_runtime = static_library('kernel_runtime',
    [
        'runtime/runtime.c',
        'runtime/stack.S',
        build_linux[1],
    ],
    override_options: ['c_std=gnu2x'])

kernel_object = custom_target('vmlinux.o',
    command: [kernel_elf2macho, '@INPUT0@', '@INPUT1@', '@OUTPUT@'],
    input: [build_linux[0], libkernel_runtime.extract_objects('runtime/runtime.c')],
    output: 'vmlinux.o')

libkernel = static_library('kernel',
    objects: [kernel_object, libkernel_runtime.extract_all_objects(recursive: false)])

kernel = declare_dependency(link_with: libkernel)
