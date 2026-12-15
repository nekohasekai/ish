emu_cc = meson.get_compiler('c')

emu_tables = custom_target('emu_a64_tables',
    input: ['gen_a64/generate.py', 'gen_a64/passthrough.py'],
    output: [
        'a64_decode.inc',
        'a64_passthrough.inc',
        'a64_passthrough_code.inc',
        'a64_passthrough_offsets.inc',
        'a64_sysreg_gen.inc',
    ],
    command: ['env', '-u', 'SDKROOT', 'PYTHONDONTWRITEBYTECODE=1', find_program('python3'), '@INPUT0@', '@OUTDIR@'])

emu_c_args = []
if get_option('buildtype') == 'debug'
    emu_c_args += '-DDEBUG=1'
endif
emu_target_conditionals = '#include <TargetConditionals.h>'
if emu_cc.get_define('TARGET_OS_IPHONE', prefix: emu_target_conditionals) == '1' and \
        emu_cc.get_define('TARGET_OS_SIMULATOR', prefix: emu_target_conditionals) != '1'
    emu_c_args += '-mcpu=apple-a7'
else
    emu_c_args += '-mcpu=apple-m1'
endif

libemu = static_library('emu',
    [
        'emu.c',
        'cpu_exec.c',
        'cpu_fp_simd.c',
        'cpu_jit_memory.c',
        'cpu_ldst.c',
        'cpu_pool.c',
        'cpu_sysreg.c',
        'cpu_fast_arm64.S',
        'mmu.c',
        emu_tables,
    ],
    c_args: emu_c_args,
    override_options: ['c_std=gnu2x', 'optimization=3', 'b_sanitize=none'],
    dependencies: threads)

emu = declare_dependency(
    link_with: libemu,
    dependencies: threads)
