import os.path

top = '.'

# platforms whose CPU has a single-precision FPU we have tested on
FPU_PLATFORMS = ['flint']
out = 'build'

def options(ctx):
    ctx.load('pebble_sdk')

def configure(ctx):
    ctx.load('pebble_sdk')

def build(ctx):
    ctx.load('pebble_sdk')
    build_worker = os.path.exists('worker_src')
    binaries = []
    cached_env = ctx.env
    for platform in ctx.env.TARGET_PLATFORMS:
        ctx.env = ctx.all_envs[platform]
        ctx.set_group(ctx.env.PLATFORM_NAME)
        app_elf = '{}/pebble-app.elf'.format(ctx.env.BUILD_DIR)
        # The fish generator is float-heavy. The SDK builds apps soft-float
        # for Cortex-M3; on flint (nRF52840, Cortex-M4F) this file is built
        # for the hardware FPU instead (softfp ABI, so it links with the rest)
        # which makes it ~20x faster.
        gen = platform + '_fishgen'
        gen_flags = ['-Os', '-fno-math-errno']
        if platform in FPU_PLATFORMS:
            gen_flags += ['-mcpu=cortex-m4', '-mfpu=fpv4-sp-d16',
                          '-mfloat-abi=softfp']
        ctx(features='c', source=ctx.path.ant_glob('src/c/fishgen/*.c'),
            target=gen, cflags=gen_flags)
        ctx.pbl_build(source=ctx.path.ant_glob('src/c/*.c'),
                      target=app_elf, bin_type='app', use=[gen])
        if build_worker:
            worker_elf = '{}/pebble-worker.elf'.format(ctx.env.BUILD_DIR)
            binaries.append({'platform': platform, 'app_elf': app_elf,
                             'worker_elf': worker_elf})
            ctx.pbl_build(source=ctx.path.ant_glob('worker_src/c/**/*.c'),
                          target=worker_elf, bin_type='worker')
        else:
            binaries.append({'platform': platform, 'app_elf': app_elf})
    ctx.env = cached_env
    ctx.set_group('bundle')
    ctx.pbl_bundle(binaries=binaries,
                   js=ctx.path.ant_glob(['src/pkjs/**/*.js',
                                         'src/pkjs/**/*.json']),
                   js_entry_file='src/pkjs/index.js')
