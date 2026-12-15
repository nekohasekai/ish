libmachine = static_library('machine',
    'fdt.c',
    'gic.c',
    'host.c',
    'machine.c',
    'timer.c',
    'virtio.c',
    'virtio_balloon_rng.c',
    'virtio_blk.c',
    dependencies: [emu, threads],
    override_options: ['c_std=gnu2x'])

machine = declare_dependency(
    link_with: libmachine,
    dependencies: [emu, threads])
