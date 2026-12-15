<!-- SPDX-License-Identifier: GPL-2.0-only -->
# The hosted display

The hosted system has one display, `kexts/XnuDisplay`. Its framebuffer is memory `xnu.ko` reserves in XNU's boot data;
WindowServer's frames reach the host in one of two ways, and the display's mode can be changed while the system runs.

XnuDisplay is an `IOMobileFramebufferLegacy` of the collection's IOMobileGraphicsFamily and uses fields of it and of its
swap requests that no header has. Their offsets change between macOS builds: XnuDisplay knows those of macOS 27.2 and
27.2.1 and those of 27.3, tells them apart by the family's instance size, and does not start on another build (its log
line gives the size).

## Modes

`xnu.ko` starts the display at `fb_width` x `fb_height` (1280 x 800) and reserves room for modes up to `fb_max_width` x
`fb_max_height`. A mode is asked for by writing it to the module's `fb_mode` parameter, as root:

    echo 1920x1200 > /sys/module/xnu/parameters/fb_mode
    echo 3840x2400@2 > /sys/module/xnu/parameters/fb_mode

`@2` is a display of twice the pixel density: macOS draws at 2x, and System Settings names the mode by its size in
points (1920 x 1200). A mode is at least 640 x 480 and no larger than the room; anything else is ignored.

To WindowServer a new mode is a new display: XnuDisplay unplugs the display, publishes the new timing and plugs it in a
second later. Windows keep their place in points. The display has no scaler, so
System Settings offers the current mode only.

On xnulinux's own branch a mode of 2000 x 1200 or more also publishes larger timings of its aspect that fit the room
(16:10: 2560, 2880, 3072, 3200, 3360 and 3840 wide), and System Settings switches between them in place, without a
replug: more 2x modes ("More Space"). Start with `fb_max_width`/`fb_max_height` of the largest one wanted (3840 x 2400:
37 MB of room). A boot framebuffer 2560 or more wide is taken as a Retina panel (density 2; boot-arg
`xnudisplay-density=1` says otherwise).

## The frames on the host

- **The dump.** With `fb_dump=FILE` and `fb_dump_ms=N`, XnuDisplay copies each frame into the framebuffer and a thread
  of `xnu.ko` writes it to the file every N milliseconds: the raw BGRA rows of the current mode at offset 0, and in the
  file's last 16 bytes a 64-bit counter (odd while the rows are written), the mode's width and its height.
  `tools/hosted/fb2png.py`, `tools/hosted/xnu-stream.py` and `xnu-vt --output kms` read it.
- **The surfaces themselves.** A host program that shows the frames maps the hosted system's memory through fki
  (`/dev/xnu-hostcall`, `XNU_HOSTCALL_FOREIGN`), starting at the control words at `fb_pa` (another parameter of the
  module, root only), and counts its frames there. While it does, XnuDisplay copies nothing: it names the pages of the
  surface WindowServer swapped, and the dump stands still. `FramebufferControl` in `kexts/XnuDisplay/XnuDisplay.cpp` is
  the layout and says when a reader has a whole frame. Surfaces that are not 8-bit BGRA of the mode's size (a deep
  framebuffer) are still copied, and named as the framebuffer.

While protected video plays (Widevine in a browser), WindowServer does not draw the video into the desktop: it swaps
the video's own surface ('420v') as a layer under a desktop surface that is transparent there, and its framebuffers
are protected surfaces. XnuDisplay converts and scales the video into the framebuffer under the desktop's pixels, for
the dump and for a host program alike (about 10 ms a frame for a full-screen video at 3840x2160). A process gets no
address for a protected surface from IOSurface; the Metal device takes its pages from the kernel (`kexts/XnuDrm`).

## On a virtual terminal: `tools/hosted/xnu-vt`

`xnu-vt` gives the hosted system one of the host's virtual terminals: while that VT is the active one, the host's
display shows macOS and its keyboards and pointers go to XnuInput. Ctrl-Alt-F<n> leaves, like from any VT.

    make -C tools/hosted/xnu-vt
    sudo tools/hosted/xnu-vt/xnu-vt --tty /dev/tty8 --card /dev/dri/card1 --output gpu --mode native@2
    sudo chvt 8

- `--output kms` copies the dump into a KMS dumb buffer; any KMS driver will do.
- `--output gpu` shows the surfaces themselves: the output is taken as a Vulkan display (`VK_KHR_display`,
  `VK_EXT_acquire_drm_display`) and each frame is copied on the GPU from the hosted system's pages
  (`VK_EXT_external_memory_host`) at the output's vertical sync.
- `--mode` asks for a display mode each time the VT is entered: `native` is the output's own, `WIDTHxHEIGHT[@2]` any
  other. A mode smaller than the output is shown at the largest whole factor that fits, centred.

With NVIDIA's driver both outputs need `nvidia-drm` loaded with `modeset=1`. The hosted pointer's image is a layer of
its own that is in neither the dump nor the surfaces: `xnu-vt` draws an arrow where it sent the pointer.
A wheel scrolls by pixels through XnuInput's scroll service (40 pixels a notch, in the direction macOS's natural scrolling
setting gives a mouse): macOS scales a HID wheel by how fast its reports come, which a pointer that sends many small steps
turns into scrolling too fast to control.
