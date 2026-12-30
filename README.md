# c5-2d-module

A driver for the 2D graphics engine in the FlashForge Creator 5 / Creator 5 Pro, as
a module for FlashForge's stock kernel. Neither the kernel nor the read-only root
filesystem changes.

The printer's Ingenic X2600 has a Vivante GC200 that nothing in the firmware uses:
everything on the screen is drawn by the processor. With `c5_2d.ko` loaded, programs
can hand it fills, copies, quarter turns, see-through pictures, masks (letters, icons),
pictures to make larger or smaller, light and shadow, lines, pictures of 256 colours, and
video through `/dev/c5_2d`.

| A whole 800x480 screen | Processor (both have 32 bit colour) | 2D engine |
|---|---|---|
| Picture with alpha | 9.2 ms | 3.2 ms |
| Mask in one colour | 5.9 ms | 2.1 ms |
| Quarter turn | 2.0 ms | 2.1 ms |
| 320x200 enlarged to it | not measured | 1.7 ms |
| 320x200 enlarged smoothly | not measured | 6.0 ms |
| Video of 640x360 (YUYV) to it | not measured | 7.6 ms |
| Video of 1280x720 (YUYV) to it | not measured | 13.2 ms |

The processor's times are HappyScreen's own SIMD code. The engine's are from handing
a job over to its end, of which about 0.1 ms is the processor's, so it can do
something else meanwhile. Hand over small jobs together, up to 32 at a time: they share
one system call and one interrupt. 320 fills of 16x16 take 1.1 ms that way.

## Loading

```sh
insmod c5_2d.ko
c5_2d_test
```

`c5_2d_test` compares every kind of job with the same done by the processor, in a few
seconds, without touching the screen. `--quick` tries one of each, `--speed` measures.

The module can't be unloaded, and a new version needs a restart of the printer. The
engine reads an endless list of commands. Once that ends it can't be started again
before the next restart, so the driver never ends it, and its memory has to stay.

## Using it

See [`c5_2d.h`](c5_2d.h). A program gets buffers from `/dev/c5_2d`, maps them, and
submits jobs that name a part of a buffer to read and one to write. The framebuffer
is a buffer too. A buffer's memory goes back with `munmap()`.
One program at a time can have the framebuffer's second, unseen picture as a buffer
(1.5 MB that is set aside anyway). Programs never give addresses or commands, and a job that reaches
outside of its buffers is refused. `/dev/c5_2d` is for root only.

- Rows have to be a multiple of 16 bytes, and a surface has to start at a multiple of
  64 bytes in its buffer.
- `C5_2D_IOC_SCALE` makes a part of a picture larger or smaller. The quick way takes the
  nearest pixel, and can blend, mask and turn at once. `C5_2D_SMOOTH` mixes pixels. That
  is only for copies that aren't turned, and the one way to read video. Drivers from
  before it say `ENOTTY`.
- What else a job can do: `C5_2D_ADD`, `_SOFT_ADD` and `_MULTIPLY` mix with light instead of
  covering, `C5_2D_KEYED` leaves out one colour, `C5_2D_TINT` and `C5_2D_INVERT` need no
  source, and `C5_2D_LINE` draws one. `C5_2D_MIRROR_X` and `_Y` go with any turn. Drivers from
  before them say `EINVAL`.
- `C5_2D_INDEX8` pictures have a byte a pixel, each a number in the 256 colours of
  `C5_2D_IOC_PALETTE`. New colours need no new picture. Every job can read them, other than
  smooth ones.
- Video is YUYV or UYVY, as BT.601 has it, with black at 16 and white at 235. Pictures
  from a JPEG use 0 to 255, so they get a bit more contrast than they should.
- The processor reads ahead in its cache, so after a job it could show old pixels at the
  edge of it, about once in 500 jobs when it drew right beside them. `C5_2D_IOC_WAIT` now
  makes it forget those. Read a job's pixels only after a wait for it.
- Mixed colours are a few steps of 255 off from exact ones. Fills, copies and turns
  are exact.
- `C5_2D_IOC_WAIT` fails with `EIO` when the engine hangs. Draw with the processor
  then: it works again after a restart.

## Demo

[`demo/gpu_demo.c`](demo/gpu_demo.c) shows on the whole screen what the engine can do: a
scene for each kind of job, and one with everything. Each is a short function to copy
from. It needs nothing but this driver and the framebuffer.

```sh
./gpu_demo.sh             # tap for the next scene, x to leave
./gpu_demo.sh 3           # only the third
./gpu_demo.sh --compare   # times, also with the processor
```

The button at the top right has the processor draw the same, in plain C. One picture of
800x480, turned onto the panel, on FlashForge's kernel:

| Scene | 2D engine | of it the processor's | Processor alone |
|---|---|---|---|
| Fills | 4.9 ms | 1.9 ms | 17.8 ms |
| Lines | 7.4 ms | 3.8 ms | 17.5 ms |
| See-through pictures | 9.7 ms | 0.6 ms | 50.7 ms |
| Light | 10.5 ms | 4.2 ms | 63.0 ms |
| Zoom | 6.6 ms | 1.3 ms | 28.2 ms |
| Turning | 6.0 ms | 2.8 ms | 20.1 ms |
| Mirrors | 5.5 ms | 1.1 ms | 22.2 ms |
| Masks | 6.1 ms | 2.3 ms | 24.2 ms |
| 256 colours | 4.8 ms | 0.8 ms | 21.6 ms |
| Sprites | 8.1 ms | 3.7 ms | 42.9 ms |
| Camera video | 8.5 ms | 0.5 ms | 40.9 ms |
| Feedback | 11.4 ms | 1.0 ms | 45.2 ms |
| Everything | 10.4 ms | 6.0 ms | 47.2 ms |

`gpu_demo.sh` holds the touchscreen's program meanwhile and brings it back, and doesn't
run during a print.

## Building

On Linux (WSL2 works), with Ingenic's X2600 SDK (Linux 5.10.186) and the toolchain
`mips-xburst2-linux-toolchain-r6.0.0` unpacked:

```sh
./build.sh /path/to/kernel/kernel-5.10 /path/to/mips-xburst2-linux-toolchain-r6.0.0
```

It writes `dist/c5_2d.ko` and `dist/c5_2d_test`, and stops if the vermagic isn't the
stock kernel's, `5.10.186+ SMP preempt mod_unload MIPS32_R5 32BIT`. See
[c5-usb-serial-modules](https://github.com/FlashForge-C5-Modding-Group/c5-usb-serial-modules)
for why that is enough for it to load. This one was built with SDK
`ingenic-linux-kernel5.10-x2600-v5.0-20251115`.

## What is known of the engine

- GC200, revision 0x4510, 2D only, at `0x13100000`, interrupt 28 (36 in Linux), clocks
  `mux_g2d`, `div_g2d` and `gate_g2d`. 600 MHz from the MPLL, as Ingenic's own driver
  sets it.
- After an `END` it repeats the last commands instead of reading new ones, and its soft
  reset doesn't change that. The list has to wait in a `WAIT` and a `LINK`.
- Its clock must not be cut off while it reads.
- It draws about 230 million pixels a second, in 16 and in 32 bit colour. That goes with
  its clock, not with the memory.
- Rectangles can follow each other without waiting, also on top of each other. Before a
  job with another `DE_ROT_ANGLE` it has to finish: it takes the new angle for what it is
  still drawing. The same before a job that reads its target, in a line of 64 bytes that a
  fill or a copy has only written a part of: it takes the rest of that line for read.
- Quarter turns are faster in upright stripes of 16 pixels.
- Quarter turns need only `DE_ROT_ANGLE`. With the rotation flag of
  `DE_DEST_ROTATION_CONFIG` set as well it writes outside of its target.
- Masks (`A8`) take their colour from `DE_GLOBAL_SRC_COLOR`.
- `STRETCH_BLT` works out how much to enlarge from `DE_SRC_SIZE`, which has to be the size
  of the part to read, and the rectangle to draw. Only to make something smaller it goes
  by `DE_STRETCH_FACTOR_LOW` and `_HIGH`.
- The filter (`DE_VR_CONFIG`) mixes 9 pixels, across or down. The mode for both at once only
  goes across, so the driver goes twice, by way of 256 kB of its own. It doesn't blend.
- Mirroring is `DE_CONFIG`, 0x11 and 0x21. The mirror bits of `DE_ROT_ANGLE` do nothing.
- A line is a `DE_DEST_CONFIG_LINE` from the first to the second corner of a rectangle,
  without its last pixel, in `DE_SRC_COLOR_BG` with a monochrome source.
- The palette is at 0x3400, 0xAARRGGBB. `DE_SRC_COLOR_BG` to `DE_SRC_COLOR_KEY_HIGH` is what
  is left out, with a palette the pixel's number in the highest byte. `DE_ROP` has to be
  0x30aacc for that, or it is drawn anyway.
- Tiled pictures and dithering to 16 bits do nothing here. 8x8 patterns and 1 bit pictures
  did not come out right yet.
- Only the filter reads YUYV and UYVY, anything else makes black of them. Video with its
  colours in a plane of their own (NV12, NV16, YV12) comes out wrong: the colours aren't
  read.

## License

GPL-2.0, see [LICENSE](LICENSE). `gc200.h` is MIT: its register names and values are
from the [etnaviv](https://github.com/etnaviv) project.
