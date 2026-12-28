# XnuCpuMetal: a CPU Metal device for the hosted macOS

`XnuCpuMetal.bundle` is a Metal plugin (`/Library/GPUBundles`) whose device runs in the calling process:
Metal API → `XnuCpuMetalDevice` (an `IOGPUMetalDevice` subclass) → metal2vulkan (AIR → SPIR-V, Metal runtime on Vulkan) →
Vulkan loader → Mesa lavapipe (llvmpipe JIT on the CPU). The kernel side is `kexts/XnuCpuMetal` (an `IOAccelerator` naming the plugin).
It gives the hosted macOS a working `MTLCreateSystemDefaultDevice()` with no GPU and no window server: enough for Xcode's
build-time renderers (`ictool`/Icon Composer, `actool`, CoreImage).

## What is here (ours) and what is fetched
- `src/xnu-cpu-metal-bundle/`: the plugin (Objective-C++); `XnuCpuMetalShim.h` adapts UniXNU/AdrenoMetal's shim (BSD-2-Clause-Patent).
- `src/xnu-m2v-bridge/`: the Rust C-ABI bridge over metal2vulkan (`libxnu_m2v.dylib`).
- `scripts/`: builds (arm64 and arm64e), host-side tests.
- `scripts/fetch-sources.sh` fetches, at pinned revisions and **never committed**: metal2vulkan (GPL-2.0-or-later / LGPL-3.0-or-later),
  Vulkan-Loader (Apache-2.0), Mesa 26.3.1 (lavapipe, MIT), LLVM 22.1.8. None of it goes into XNU or the Linux kernel.

## Build (on an Apple silicon Mac with Xcode, Homebrew and rustup)
Once, the tools (what `.github/workflows/metal-plugin.yml` installs):

    brew install meson ninja cmake pkgconf bison flex glslang zstd python3 llvm@22
    brew unlink spirv-tools             # it comes with glslang; Mesa must not link Homebrew's SPIRV-Tools into the bundle
    rustup toolchain install 1.100.0 --profile minimal
    rustup toolchain install nightly-2026-11-03-aarch64-apple-darwin --profile minimal --component rust-src

Then, in this order (each step uses what the ones before it left under `build/` and `dist/`):

    scripts/fetch-sources.sh
    scripts/setup-deps.sh                                           # build/pyvenv, build/vk-deps: Python, bison, flex, Vulkan headers
    scripts/build-vkloader-arm64e.sh                                # the Vulkan loader, arm64 and arm64e
    scripts/build-lavapipe.sh && scripts/build-m2v.sh               # arm64
    scripts/build-llvm-arm64e.sh                                    # LLVM for the arm64e llvmpipe JIT: about 40 minutes
    scripts/build-lavapipe-arm64e.sh && scripts/build-m2v-arm64e.sh # arm64e
    ../venus/build-darwin.sh                                        # optional: the Venus driver, taken into the bundle when built
    scripts/build-bundle-universal.sh                               # -> dist/XnuCpuMetal.bundle
Install: `scripts/mk-macvm-disk.sh` (repo root) puts the bundle on the system disk; the hosted kernel needs the boot-arg `lp-sip0=2`.

## Hosted-system findings (what Metal requires of a plugin, beyond the host tests)
- The accelerator service must not carry `Removable` / `SafeEjectRequested` at all (Metal skips a service on which either exists).
- `/Library/GPUBundles` is trusted only with `CSR_ALLOW_UNRESTRICTED_FS` (boot-arg `lp-sip0=2` in the hosted kernel).
- The device class must conform to `MTLDeviceSPI` (`MTLAddDevice` asserts it).
- `targetDeviceArchitecture` must be an `MTLTargetDeviceArchitecture` (the AIR type here), or binary archives assert.
- A browser's GPU process (Chrome's) may write no file but the system Metal cache's own, by name, so no directory takes
  the shader cache: the device then opens with its shaders kept in memory (`patches/metal2vulkan/0006`), and says so
  once. Its sandbox lets it open the bridge's user client because that hangs off an `IOAccelerator`.
- That process is arm64e (Chrome's "Aperitif" helpers) and draws through ANGLE, Dawn and Skia Graphite, which need what
  CoreAnimation does not: multisample passes that resolve into a texture, store actions set by the encoder, depth bias,
  indirect draws, the copies with `options:`, the device's own answer to `supportsTextureSampleCount:`
  (`scripts/test-render-ci.sh` draws each and reads it back).
- The accelerator's parent must not carry the host GPU's `vendor-id`: ANGLE's Metal backend refuses a Mac whose GPU is
  NVIDIA's ("unsupported due to scarcity of the hardware"), looks for the vendor from the device's parent upwards, and
  Chrome then falls back to software for everything. Without one Dawn logs "Failed to find vendor id" and goes on.
- NVIDIA's shader compiler (580.178.04) ends the host's render worker on one comparison of metal2vulkan's flat-grid
  kernels (ANGLE's index conversion); `patches/metal2vulkan/0007` asks the same question another way.
- `supportsFamily:` answers by who asks. A program is told Apple7: llama.cpp asks for it before it puts matrix products on
  the GPU, and without it runs them on the CPU. The frameworks of the shared cache are told Apple2: with Apple7 SkyLight
  asks a shared event for its `eventPort`, which there is not, and WindowServer aborts. A program that takes Apple4 and later at its word gets tile render pipelines and sparse textures
  with the limits below. A test of the whole device needs a program's own calls (`test/llama_compare.sh`,
  `test/mlx_compare.py`).
- Matrix products (llama.cpp's `kernel_mul_mm`, MLX's `steel_gemm`) work on arrays of matrices in small loops. NVIDIA's
  driver runs those at a quarter of the speed of the same code written out, so `patches/metal2vulkan/0017` unrolls them,
  as far as the kernel stays small enough for the runtime to compile here. Change it with both tests at hand: a kernel
  that comes out too large is refused, which only MLX's showed.
- RenderBox's `uber_vertex` pipeline is refused. RenderBox draws with it until the pipelines for the shapes at hand are
  compiled, and it reads the pixel it writes across overlapping fragments of one draw, which NVIDIA's Vulkan driver does
  not order. Icons and the lock screen's clock came out filled and in blocks, and the icon cache kept them.
- A tile render pipeline is a compute pipeline that runs between two parts of the render pass, over copies of the
  attachments its function reaches (`dispatchThreadsPerTile:`; `test/test_tile.mm`). A pipeline is refused, by name in
  its `NSError` and in the system log, for more than one sample, for a fragment function as `tileFunction`, for an
  attachment format with no integer form of its texel to store (R8, RG11B10Float, RGB9E5), and for an explicit
  imageblock that is not the attachments', whose data would have to stay in tile memory between draws and dispatches.
  Fragment functions with `[[imageblock_data]]` or `[[threadgroup(n)]]` are refused likewise. A dispatch that cannot
  run (a side of 0 or past the tile, an odd side other than 1x1, a layered pass) says so on stderr, and the pass goes on.
- A sparse texture's tile is Vulkan's block of 64 KiB, for the 16 KiB page too (256 KiB for the 256 KiB page), and
  `sparseTileSize...`, `usedSize`, `tailSizeInBytes` and the regions of a mapping all count in it. A program that
  assumes Apple's 16 KiB tile (64x64 for a four-byte format) instead of asking maps the wrong regions. The mappings of an
  indirect buffer, `moveTextureMappingsFromTexture:` and access counters are not there: the command buffer ends with an
  error that names the call. `scripts/test-sparse.sh` checks the rest.
- There is no sparse texture of 4 or 8 samples: its tile size is 0x0x0 and a sparse heap makes none. NVIDIA's driver
  gives its block half as wide and twice as high as the one it binds (64x64 for RGBA8 at 4 samples, where a bind covers
  128x32), on the host and through Venus alike, so that the mapping of one tile would land on parts of two.
- Apple's OpenGL on Metal (`AppleMetalOpenGLRenderer.bundle`) runs on the device: the kext names it in the
  accelerator service's property `IOGLBundleName`, without which OpenGL is Apple's software renderer. Its shaders arrive as GL IR;
  `XnuCpuMetalGL.h` has Apple's `libGLDPlugin32023.dylib` turn them into AIR. Not there: the provoking vertex of flat
  shading, line width, point size, primitive restart switched off, tessellation.
- OpenGL drawn straight into an `NSView` (`NSOpenGLContext.view`, Qt 5's `QQuickWidget`) needs `newGLDrawable` and a kernel
  client for the view's surface, which our accelerator does not have. `XnuCpuMetalGLDrawable.h` keeps the surface in the
  process and points four of SkyLight's imports of IOKit at itself. It finds them by scanning SkyLight's code and relies
  on private interfaces: run `test/test_gl_view.mm` after each macOS update. Where they are not found, the system log
  says so and the view stays empty.
- `presentDrawable:` must give the drawable a handler with `addPresentScheduledHandler:`, as Metal's own command buffer
  does: Parallels' `AsyncDrawable` calls it without a check.
- WindowServer's framebuffers are protected surfaces (`IOSurfaceProtectionOptions`) while protected video plays:
  `IOSurfaceLock` succeeds and `IOSurfaceGetBaseAddress` is NULL. The device draws into such a surface through the
  bridge's user client, which maps its pages into the process (`kexts/XnuDrm`, method 5).
- A texture's swizzle (its descriptor's, or a view's) reaches metal2vulkan: ANGLE reads a depth texture as
  `(d, 0, 0, 1)` through a view swizzled `(red, zero, zero, one)`, where the unswizzled read is Metal's `(d, d, d, 1)`.
- `newTextureViewWithDescriptor:` (macOS 26) ignores the descriptor's `minLOD` (macOS 27) and says so in the system log.
  `test/test_views_samplers.mm` checks views, samplers' border colours and `allocatedSize`; it passes on a Mac too.
- A GLSL sampler array indexed by a loop's variable is, in ANGLE's Metal shader, an array of texture and sampler
  addresses read at a run-time index. `patches/metal2vulkan/0009` keeps the two members' addresses apart there (each
  access is at its member's offset modulo the element's size), so a texture is still one of the textures.
- Blender binds textures at slots and, from sixteen samplers on, puts the samplers in an argument buffer (EEVEE's deferred
  lights). `patches/metal2vulkan/0018` samples the slot's image through such a sampler; without it lit surfaces are black.
  `test/test_slot_argument_sampler.mm` reads the answers back.
- Engines that compile their MSL at run time (3DMark's Steel Nomad) ask for a pipeline's reflection and bind each
  buffer and texture at the index it names; a nil reflection leaves every one at `0xFFFFFFFF`, and every draw empty.
  The plugin answers metal2vulkan's reflection (`xm2v_*_new_reflected`, JSON over the bridge) as `MTLBinding`
  objects. SPIRV-Cross pads argument buffers with `constant void*`, whose reflection metal2vulkan refuses:
  `patches/metal2vulkan/0004` answers its pointee as `MTLDataTypeNone`, and a reflection still refused makes the
  pipeline without one. On this guest arm64 processes load the arm64e slice of `libxnu_m2v.dylib`, so both slices
  must carry the bridge's symbols.
