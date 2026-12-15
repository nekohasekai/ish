build_linux = custom_target('linux',
    command: [
        files('linux-build.sh'),
        find_program('gmake'),
        ' '.join(meson.get_compiler('c', native: true).cmd_array()),
        get_option('root'),
        '@OUTDIR@',
    ],
    output: ['vmlinux.a', 'asm_host.h'],
    console: true,
    build_always_stale: true)
