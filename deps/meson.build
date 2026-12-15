build_linux = custom_target('linux',
    command: [files('linux-build.sh'), get_option('root'), '@OUTDIR@'],
    output: ['vmlinux', 'asm_host.h'],
    console: true,
    build_always_stale: true)
