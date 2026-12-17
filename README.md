# raytracer3ds

A software ray tracer for the Nintendo 3DS. No GPU, no PICA200 — every pixel on
the top screen is traced on the ARM11 and written straight into the linear
framebuffer.

Quality is the target, not speed. It runs at seconds per frame and that is the
intended trade.

![placeholder](meta/icon.png)

## What it renders

A gold checkered cube, a chrome sphere, two glossy plastic spheres and a jade
slab on an infinite polished checkerboard, lit by a low sun.

- **400×240**, built up progressively (see below), with adaptive 4× anti-aliasing
  on edges
- **Ray/box** intersection by the slab method — the entry face normal falls out
  of the test itself, so normals are exact rather than reconstructed
- **Ray/sphere** and **ray/plane** intersection
- **Recursive reflections**, up to 3 bounces, cut short once a bounce could
  change the pixel by less than 3%
- **Phong shading** — ambient + Lambert diffuse + specular — from one
  directional light
- **Hard shadows** via a shadow ray per hit
- **Per-material** colour, checker, reflectivity and reflection tint; **Schlick
  Fresnel** on the floor and the plastic, so they reflect more at grazing angles
- **Distance fade** of the floor into the sky, which kills horizon moiré
- **Gamma correction** through a lookup table

### Progressive rendering

A frame is built in five passes, each sharper than the last:

| Pass | Rays | Shows as |
| --- | --- | --- |
| 0 | one per 8×8 block | blocky preview |
| 1 | one per 4×4 block | |
| 2 | one per 2×2 block | |
| 3 | one per pixel | full resolution |
| 4 | 4 more on each edge pixel | anti-aliased |

The controls are read every 60 ms or so between strips of rows. Moving the
camera restarts at pass 0, so the preview follows the Circle Pad and the image
sharpens once you let go. The bottom screen shows the pass in progress and how
long the frame has taken.

### Speed

- **Second core on a New 3DS.** Each strip of rows is split between core 0 and
  core 2 by alternating columns. Columns, not rows: the framebuffer is stored
  column by column, so two cores writing alternate rows would fight over the
  same cache lines. On an Old 3DS everything runs on one core.
- **804 MHz and L2 cache** on a New 3DS (`osSetSpeedupEnable`, and the same
  settings in the CIA's `.rsf`).
- **Bounding sphere** around the objects: sky and distant floor rays skip every
  object test.
- **Shadow rays never test the floor**, which can't sit between the sun and
  anything above it.
- **Far floor skips shading** once it has faded fully into the sky.
- **Adaptive anti-aliasing**: only pixels that differ sharply from a neighbour
  get the extra rays (about a fifth of the screen in the default view).
- `-ffast-math`, so `sqrtf` is the VFP instruction rather than a library call.

## Controls

| Button | Action |
| --- | --- |
| Circle Pad / D-Pad | Orbit the camera |
| L / R | Zoom out / in |
| SELECT | Reset the view |
| Y | Check GitHub for a newer release, and install it |
| START | Exit |

## Updating

Pressing **Y** asks GitHub for the latest release, compares it against
`APP_VERSION` in [`source/main.c`](source/main.c), and if there is a newer one,
offers to download and install it — A to confirm, B to cancel. The new CIA is
streamed straight into an AM install handle in 16 KB chunks, so it is never
buffered whole. Relaunch afterwards to run the new version.

Two things worth knowing about how it works:

- It reads the version out of the **302 redirect** on `/releases/latest` rather
  than calling the GitHub REST API. The API allows 60 requests per hour per IP
  and that budget is shared, so a self-updater built on it fails for reasons the
  user cannot see. The redirect has no such limit.
- **SSL verification is disabled** (`SSLCOPT_DisableVerify`). The 3DS
  certificate store predates GitHub's current CA chain, so the console's
  built-in check rejects the connection outright. That means the downloaded CIA
  is unauthenticated — it is trusted purely on the basis of coming from the
  expected URL.

Installing needs the `am:net` / `am:u` service access granted in
[`raytracer3ds.rsf`](raytracer3ds.rsf), so it only works from the installed CIA,
not from a `.3dsx` under the Homebrew Launcher.

## Building

Needs devkitPro with devkitARM and libctru.

```bash
make
```

That produces `raytracer3ds.3dsx` and `raytracer3ds.elf`.

### Checking it on a PC

The renderer (`source/render.c`) has no 3DS dependencies, so it also builds on
a PC and writes the frame to a PPM image:

```bash
make -f Makefile.host
./host_render out.ppm                 # default view
./host_render out.ppm 0.6 0.3 5.0     # yaw, pitch (radians), distance
./host_render out.ppm 1.85 0.32 5 0   # stop after pass 0, to see the preview
```

It prints how long each pass took. That is a PC's time, not a 3DS's.

### Build gotcha: no spaces in the path

The stock devkitPro template Makefile **cannot build from a directory whose path
contains a space**. Its self-recursion switch compares `$(BUILD)` against
`$(notdir $(CURDIR))`, and GNU Make word-splits the result, so the check never
matches and the Makefile recurses into itself instead of compiling:

```
make[1]: *** /c/Users/steve/Documents/fuck: Is a directory.  Stop.
make: *** [Makefile:168: all] Error 2
```

`arm-none-eabi-gcc` is never invoked. Clone to a path with no spaces.

## Tunables

At the top of [`source/render.c`](source/render.c):

| Define | Default | Effect |
| --- | --- | --- |
| `MAX_DEPTH` | `3` | Most reflection bounces after the primary ray. |
| `MIN_WEIGHT` | `0.03` | Stop reflecting once a bounce could add less than this to a pixel. |
| `AA_THRESHOLD` | `14` | How different (0–255) neighbouring pixels must be to get anti-aliased. Lower is smoother and slower. |
| `FOV_DEG` | `55.0` | Vertical field of view. |
| `FADE_START` / `FADE_END` | `18` / `55` | Distance over which the floor blends into the sky. |
| `RAY_EPS` | `1e-3` | Surface offset that prevents shadow acne. |

The scene itself is the `SCENE[]` table and the `MAT_*` materials just above
it. The default camera is `orbit_default()`.

In [`source/main.c`](source/main.c): `FRAME_BUDGET_MS` (how long to render
before updating the screen and reading the controls) and the orbit and zoom
speeds.

## Installing the CIA

Grab the `.cia` from [Releases](../../releases), copy it to your SD card, and
install it with FBI. Requires custom firmware.

## Install on your 3DS

![QR](meta/qr-latest.png)

Scan this in FBI's "Scan QR Code" to download and install the latest release
directly on the console.

## Art

The icon and banner in `meta/` are **placeholder art**, generated to make the
CIA build. Replace them and rebuild if you want something better.

## Verification status

- **Renderer, checked on a PC** (v1.1.0): every pass and the default view were
  rendered and looked at, from several camera angles. Splitting each strip
  between two cores gives a byte-identical image to one core.
- **3DS front end** (`main.c`): written against libctru and type-checked
  against stand-in declarations of the libctru calls it uses. **Not yet built
  with devkitARM**, and not run on hardware or in an emulator.
- **Not verified:** real frame times on a 3DS, and that core 2 starts from the
  CIA with `CanAccessCore2` set (if it doesn't, the app falls back to one core,
  and the bottom screen says `cores: 1`).
- **Not verified:** the entire updater. The HTTP request, the redirect parsing,
  the download, and the AM install have never been executed — only compiled.

## Licence

None specified.
