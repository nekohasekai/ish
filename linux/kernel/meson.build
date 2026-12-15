libkernel = static_library('kernel',
    [
        'runtime/runtime.c',
        'runtime/stack.S',
        build_linux[1],
    ],
    override_options: ['c_std=gnu2x'])

kernel = declare_dependency(link_with: [libkernel, build_linux[0]])
