// SPDX-License-Identifier: GPL-2.0-only
// What the Creator 5's graphics chip can do, a scene for each, on the whole screen and with
// nothing but /dev/c5_2d and the framebuffer. Start it with gpu_demo.sh.
//
//   gpu_demo             the show. Tap: the next scene. Top right: let the processor draw the same.
//   gpu_demo 3           only that scene
//   gpu_demo --compare   how long each scene takes the chip and the processor
//
// The scenes are what to read: search for "the scenes". They only use draw(), further down
// from here, which makes a job for the chip out of its arguments.
#define _GNU_SOURCE
#include "../c5_2d.h"
#include "letters.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define W 800  // as one looks at it. The panel is 480x800, on its side
#define H 480
#define SCENE_TIME 9.0

static int chip, by_hand;  // by_hand: the processor draws
static volatile sig_atomic_t stop;

static void die(const char *what) {
  perror(what);
  exit(1);
}

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

// --- pictures ----------------------------------------------------------------------------

typedef struct {
  struct c5_2d_surface surface;  // what the chip is told
  uint8_t *pixels;               // where the processor sees the same
} picture;

static int bytes(uint32_t format) { return format == C5_2D_A8 || format == C5_2D_INDEX8 ? 1 : format >= C5_2D_YUYV || format == C5_2D_RGB565 ? 2 : 4; }

// In memory that the chip reaches: the driver gives it out
static picture new_picture(int w, int h, uint32_t format) {
  picture p = {.surface = {.width = w, .height = h, .format = format, .stride = (w * bytes(format) + 63) & ~63}};
  struct c5_2d_alloc alloc = {.size = p.surface.stride * h};
  if (ioctl(chip, C5_2D_IOC_ALLOC, &alloc)) die("memory for a picture");
  p.surface.buffer = alloc.buffer;
  p.pixels = mmap(NULL, alloc.size, PROT_READ | PROT_WRITE, MAP_SHARED, chip, alloc.buffer * sysconf(_SC_PAGESIZE));
  if (p.pixels == MAP_FAILED) die("mmap");
  return p;
}

static uint32_t *pixel(const picture *p, int x, int y) { return (uint32_t *)(p->pixels + y * p->surface.stride) + x; }

// --- drawing -----------------------------------------------------------------------------

typedef struct {
  int x, y, w, h;
} area;

typedef struct {
  uint32_t op;      // C5_2D_FILL, _COPY, _BLEND and so on: see c5_2d.h
  uint32_t colour;  // of a fill or a mask, 0xRRGGBB, or the see-through one
  int alpha;        // 0 to 255
  int turn;         // C5_2D_TURN_90 and so on, and C5_2D_MIRROR_X
  int smooth;       // mix pixels when the size changes
} how;

static void processor_draws(const struct c5_2d_scale *request, uint8_t *to, const uint8_t *from);

static struct c5_2d_job jobs[32];
static int waiting;
static uint32_t last_fence;
static int jobs_done;

// Hands over what draw() has collected: one call for up to 32 jobs
static void hand_over(void) {
  struct c5_2d_submit submit = {.jobs = (uintptr_t)jobs, .count = waiting};
  if (waiting == 0) return;
  if (ioctl(chip, C5_2D_IOC_SUBMIT, &submit)) die("jobs");
  last_fence = submit.fence;
  waiting = 0;
}

// Until the chip has done all of it. Meanwhile the processor could do something else.
static void finish(void) {
  hand_over();
  if (last_fence && ioctl(chip, C5_2D_IOC_WAIT, &last_fence)) die("wait");
}

// The part of one picture to a place in another. When the sizes differ it is made larger or smaller.
static void draw(const picture *to, area at, const picture *from, area part, how h) {
  struct c5_2d_scale scale = {
    .job = {.op = h.op, .turn = h.turn, .colour = h.colour, .alpha = h.alpha, .dst = to->surface,
            .x = at.x, .y = at.y, .w = at.w, .h = at.h, .src_x = part.x, .src_y = part.y},
    .src_w = part.w, .src_h = part.h, .flags = h.smooth ? C5_2D_SMOOTH : 0};
  const int across = h.turn & 1;
  if (from) scale.job.src = from->surface;
  jobs_done++;
  if (by_hand) {
    processor_draws(&scale, to->pixels, from ? from->pixels : NULL);
    return;
  }
  if (from == NULL || (!h.smooth && part.w == (across ? at.h : at.w) && part.h == (across ? at.w : at.h))) {
    jobs[waiting++] = scale.job;
    if (waiting == 32) hand_over();
    return;
  }
  hand_over();  // they are done in order
  if (ioctl(chip, C5_2D_IOC_SCALE, &scale)) die("scaling");
  last_fence = scale.fence;
}

static area all_of(const picture *p) { return (area){0, 0, p->surface.width, p->surface.height}; }

static void fill(const picture *to, area at, uint32_t colour) {
  draw(to, at, NULL, (area){0}, (how){.op = C5_2D_FILL, .colour = colour, .alpha = 255});
}

// A colour over what is there
static void tint(const picture *to, area at, uint32_t colour, int alpha) {
  draw(to, at, NULL, (area){0}, (how){.op = C5_2D_TINT, .colour = colour, .alpha = alpha});
}

// A line is from corner to corner of an area, down to the right or, mirrored, up to the right
static void line(const picture *to, int x1, int y1, int x2, int y2, uint32_t colour) {
  const int up = (x2 < x1) != (y2 < y1);
  draw(to, (area){x1 < x2 ? x1 : x2, y1 < y2 ? y1 : y2, abs(x2 - x1) + 1, abs(y2 - y1) + 1}, NULL, (area){0},
       (how){.op = C5_2D_LINE, .colour = colour, .alpha = 255, .turn = up ? C5_2D_MIRROR_X : 0});
}

// The colours of pictures that are C5_2D_INDEX8, for what is drawn from here on
static struct c5_2d_palette palette;
static void take_palette(void) {
  hand_over();  // what was drawn has the ones before
  if (!by_hand && ioctl(chip, C5_2D_IOC_PALETTE, &palette)) die("palette");
}

// --- what the scenes are made of, drawn once at the start by the processor --------------

static picture page;                // W x H, turned onto the panel when it is done
static picture world;               // a landscape
static picture balls[4], tile;      // with alpha
static picture shapes[3], glow;     // masks
static picture video[8];            // YUYV, as cameras give it
static picture echo[2], piece;
static picture pattern, fish;       // each pixel the number of a colour

static uint32_t rgb(double r, double g, double b) {
  const int R = (int)(fmin(fmax(r, 0), 1) * 255), G = (int)(fmin(fmax(g, 0), 1) * 255), B = (int)(fmin(fmax(b, 0), 1) * 255);
  return (uint32_t)(R << 16 | G << 8 | B);
}

static uint32_t rainbow(double at) {
  return rgb(.5 + .5 * cos(6.283 * at), .5 + .5 * cos(6.283 * (at - .33)), .5 + .5 * cos(6.283 * (at - .67)));
}

static void paint_world(void) {
  for (int y = 0; y < 600; y++) {
    for (int x = 0; x < 1000; x++) {
      const double sun = hypot(x - 500, y - 230), hill = 330 - 60 * sin(x / 90.) - 25 * sin(x / 31. + 2) - 8 * sin(x / 9.);
      uint32_t c = rgb(.10 + y / 600., .05 + y / 1500., .30 + y / 1400.);
      if (sun < 130 && (y < 230 || (y - 230) % 26 > (y - 230) / 7)) c = rgb(1, .95 - (y - 100) / 330., .35 + (y - 100) / 900.);
      if (y > hill) c = rgb(.10 + (y - hill) / 900, .04, .22 + (y - hill) / 700);
      if (y > 400) {  // a floor of lines that run to the horizon
        const double far = 60. / (y - 399), across = fabs(fmod((x - 500) * far / 12 + 1000, 1) - .5), along = fmod(far * 14, 1);
        const double near = fmin((y - 400) / 90., 1);  // the lines get too thin to see far away
        c = across > .5 - far * .05 - .02 || along < .12 ? rgb(.05 + .05 * near, .1 + .8 * near, .3 + .7 * near) : rgb(.05, .02, .14);
      }
      *pixel(&world, x, y) = c;
    }
  }
}

static void paint_ball(const picture *to, double red, double green, double blue) {
  for (int y = 0; y < 128; y++) {
    for (int x = 0; x < 128; x++) {
      const double dx = (x - 63.5) / 63, dy = (y - 63.5) / 63, r = hypot(dx, dy);
      const double light = pow(fmax(0, 1 - hypot(dx + .35, dy + .4) / 1.5), 1.5), shine = pow(fmax(0, 1 - hypot(dx + .38, dy + .42) * 2.2), 2);
      const double alpha = fmin(fmax((1 - r) * 63, 0), 1) * (.45 + .5 * r * r);  // glass: thinner in the middle
      *pixel(to, x, y) = (uint32_t)(fmin(alpha + shine, r < 1 ? 1 : 0) * 255) << 24 |
                         rgb(red * (.25 + light) + shine, green * (.25 + light) + shine, blue * (.25 + light) + shine);
    }
  }
}

static void paint_tile(void) {
  for (int y = 0; y < 128; y++) {
    for (int x = 0; x < 128; x++) {
      const int edge = x < 6 || y < 6 || x > 121 || y > 121;
      const int arrow = (y > 22 && y < 64 && abs(x - 64) < y - 22) || (y >= 64 && y < 106 && abs(x - 64) < 15);
      *pixel(&tile, x, y) = 0xff000000 | (edge || arrow ? 0xffffff : rgb(.1 + x / 300., .35, .95 - y / 250.));
    }
  }
}

static double cover(double inside) { return fmin(fmax(inside + .5, 0), 1) * 255; }

static void paint_shapes(void) {
  for (int y = 0; y < 256; y++) {
    for (int x = 0; x < 256; x++) {
      const double dx = x - 127.5, dy = y - 127.5, r = hypot(dx, dy);
      // a star: ten times the same edge, from a tip at 120 to a corner at 50
      const double corner = fabs(fmod(atan2(dx, -dy) + 6.2832 + .6283, 1.2566) - .6283), along = r * cos(corner), up = r * sin(corner);
      const double edge_x = 50 * cos(.6283) - 120, edge_y = 50 * sin(.6283);
      const double star = (edge_y * (120 - along) + edge_x * up) / hypot(edge_x, edge_y);
      // a heart: a square on its corner, and two circles
      const double heart = fmax((84 - fabs(dx) - fabs(dy - 16)) / 1.4142, 84 / 1.4142 - hypot(fabs(dx) - 42, dy + 26));
      shapes[0].pixels[y * 256 + x] = (uint8_t)cover(star);
      shapes[1].pixels[y * 256 + x] = (uint8_t)cover(24 - fabs(r - 98));
      shapes[2].pixels[y * 256 + x] = (uint8_t)cover(heart);
    }
  }
  for (int i = 0; i < 128 * 128; i++) {
    const double light = fmax(0, 1 - hypot(i % 128 - 63.5, i / 128 - 63.5) / 63);
    glow.pixels[i] = (uint8_t)(255 * light * light);
  }
}

static void paint_pattern(void) {
  for (int y = 0; y < 192; y++) {
    for (int x = 0; x < 320; x++) {
      const double r = hypot(x - 160, y - 96), v = sin(x / 24.) + sin(y / 15. + sin(x / 40.) * 2) + sin((x + y) / 33.) + sin(r / 13.);
      pattern.pixels[y * pattern.surface.stride + x] = (uint8_t)(int)(v * 48 + r + 256);
    }
  }
}

// Four of them, one colouring each. The space is colour 0, which is left out when they are drawn
static void paint_fish(void) {
  static const char *const rows[10] = {"      ooo       ", "     oooooo     ", "oo  obbbbbboo   ", "ooo bbbbbbbbbb  ", " oobbwwwbbbbkbb ",
                                       " oobbbbbbbbbbbbb", "oobbwwwwbbbbbbo ", "ooo wwwwwwbbbb  ", "oo   wwwwwww    ", "     oo  oo     "};
  for (int kind = 0; kind < 4; kind++) {
    for (int i = 0; i < 160; i++) {
      const char c = rows[i / 16][i % 16];
      fish.pixels[(kind * 10 + i / 16) * fish.surface.stride + i % 16] = (uint8_t)(c == ' ' ? 0 : kind * 4 + (c == 'o' ? 1 : c == 'b' ? 2 : c == 'w' ? 3 : 4));
    }
  }
}

static void paint_video(void) {
  for (int k = 0; k < 8; k++) {
    for (int y = 0; y < 180; y++) {
      uint8_t *to = video[k].pixels + y * video[k].surface.stride;
      for (int x = 0; x < 320; x++) {
        const double t = 6.2832 * k / 8, v = sin(x / 23. + t) + sin(y / 17. - t) + sin((x + y) / 31. + t) + sin(hypot(x - 160, y - 90) / 14. - t);
        to[x * 2] = (uint8_t)(126 + 26 * v);                                                             // how bright, each
        to[x * 2 + 1] = (uint8_t)(128 + 90 * (x & 1 ? cos(v * 1.4 + 1) : sin(v * 1.4)));  // the colour, for two of them
      }
    }
  }
}

static void prepare(void) {
  static const double colours[4][3] = {{1, .3, .25}, {.3, .9, .4}, {.3, .55, 1}, {1, .8, .2}};
  page = new_picture(W, H, C5_2D_XRGB8888);
  world = new_picture(1000, 600, C5_2D_XRGB8888);
  tile = new_picture(128, 128, C5_2D_ARGB8888);
  glow = new_picture(128, 128, C5_2D_A8);
  piece = new_picture(200, 240, C5_2D_XRGB8888);
  pattern = new_picture(320, 192, C5_2D_INDEX8);
  fish = new_picture(16, 40, C5_2D_INDEX8), memset(fish.pixels, 0, fish.surface.stride * 40);
  for (int k = 0; k < 2; k++) echo[k] = new_picture(400, 240, C5_2D_XRGB8888), memset(echo[k].pixels, 0, echo[k].surface.stride * 240);
  for (int k = 0; k < 3; k++) shapes[k] = new_picture(256, 256, C5_2D_A8);
  for (int k = 0; k < 4; k++) balls[k] = new_picture(128, 128, C5_2D_ARGB8888), paint_ball(&balls[k], colours[k][0], colours[k][1], colours[k][2]);
  for (int k = 0; k < 8; k++) video[k] = new_picture(320, 180, C5_2D_YUYV);
  paint_world(), paint_tile(), paint_shapes(), paint_video(), paint_pattern(), paint_fish();
}

// --- the scenes --------------------------------------------------------------------------
// Each draws a whole page. t is how long it has been there, in seconds.

// From 0 to most and back, as something that bounces
static int bounce(double at, int most) {
  at = fmod(fabs(at), 2. * most);
  return (int)(at < most ? at : 2 * most - at);
}

static void fills(double t) {
  fill(&page, all_of(&page), 0x0a0c14);
  for (int k = 0; k < 100; k++) {
    const double wave = sin(k / 7. + t * 2) + sin(k / 14. - t * 3) + sin(k / 3. + t);
    const int high = 90 + (int)(28 * wave);
    fill(&page, (area){k * 8, 240 - high, 7, high}, rainbow(k / 100. + t / 6));
    fill(&page, (area){k * 8, 242, 7, high}, rainbow(k / 100. + t / 6 + .5) >> 1 & 0x7f7f7f);
    fill(&page, (area){k * 8, 236 - high - (int)(14 + 13 * sin(t * 5 + k)), 7, 4}, 0xffffff);
  }
}

// A ring of lines, turned in space. Every step-th of them
static void ring(double t, int middle_x, int middle_y, int size, int step) {
  enum { ROUND = 32, TUBE = 14 };
  static int x[ROUND][TUBE], y[ROUND][TUBE];
  static double depth[ROUND][TUBE];
  for (int i = 0; i < ROUND; i++) {
    for (int k = 0; k < TUBE; k++) {
      const double a = i * 6.2832 / ROUND + t * .3, b = k * 6.2832 / TUBE - t, wide = 2 + .8 * cos(b);
      const double px = wide * cos(a), py = wide * sin(a), pz = .8 * sin(b), s = sin(t * .5), c = cos(t * .5), s2 = sin(t * .31), c2 = cos(t * .31);
      const double qy = py * c - pz * s, qz = py * s + pz * c, qx = px * c2 - qz * s2, far = px * s2 + qz * c2 + 6.5;
      x[i][k] = middle_x + (int)(size * qx / far), y[i][k] = middle_y + (int)(size * qy / far), depth[i][k] = far;
    }
  }
  for (int i = 0; i < ROUND; i += step) {
    for (int k = 0; k < TUBE; k += step) {
      const int next = (i + step) % ROUND, up = (k + step) % TUBE;
      const double near = fmin(fmax((9.5 - depth[i][k]) / 5, .15), 1);
      const uint32_t c = rainbow(i / (double)ROUND + t / 10), shaded = rgb((c >> 16) / 255. * near, (c >> 8 & 255) / 255. * near, (c & 255) / 255. * near);
      line(&page, x[i][k], y[i][k], x[next][k], y[next][k], shaded);
      line(&page, x[i][k], y[i][k], x[i][up], y[i][up], shaded);
    }
  }
}

static void wires(double t) {
  fill(&page, all_of(&page), 0x05060e);
  ring(t, W / 2, H / 2, 480, 1);
}

static void see_through(double t) {
  draw(&page, all_of(&page), &world, (area){100 + (int)(100 * sin(t / 3)), 60 + (int)(60 * cos(t / 4)), W, H}, (how){.op = C5_2D_COPY, .alpha = 255});
  for (int k = 0; k < 48; k++) {
    const area at = {bounce(k * 97 + t * (60 + k * 5), W - 128), bounce(k * 53 + t * (90 + k * 3), H - 128), 128, 128};
    draw(&page, at, &balls[k % 4], all_of(&balls[0]), (how){.op = C5_2D_BLEND, .alpha = 255});
  }
}

static void light(double t) {
  static const uint32_t glass[3] = {0xffb050, 0x50ffc0, 0xa080ff};
  draw(&page, all_of(&page), &world, (area){100, 60, W, H}, (how){.op = C5_2D_COPY, .alpha = 255});
  tint(&page, all_of(&page), 0x000008, 190);
  for (int k = 0; k < 3; k++) {  // red, green and blue: together white
    const double angle = t * .7 + k * 2.0944, away = 70 + 40 * sin(t * .9);
    draw(&page, (area){W / 2 - 170 + (int)(away * 1.4 * cos(angle)), H / 2 - 170 + (int)(away * .5 * sin(angle)), 340, 340}, &glow, all_of(&glow),
         (how){.op = C5_2D_ADD, .colour = 0xff0000 >> k * 8, .alpha = 255});
  }
  for (int k = 0; k < 40; k++) {
    const int size = 40 + k % 4 * 20;
    draw(&page, (area){bounce(k * 83 + t * (40 + k * 3), W - size), bounce(k * 59 + t * (30 + k * 4), H - size), size, size}, &glow, all_of(&glow),
         (how){.op = C5_2D_ADD, .colour = rainbow(k / 10.), .alpha = 130 + (int)(120 * sin(t * 4 + k * 2))});
  }
  for (int k = 0; k < 3; k++) {  // coloured glass takes light away
    draw(&page, (area){bounce(k * 260 + t * 70, W - 200), 110 + k * 50, 200, 200}, &shapes[k], all_of(&shapes[k]),
         (how){.op = C5_2D_MULTIPLY, .colour = glass[k], .alpha = 255});
  }
}

static void zooming(double t) {
  // left the nearest pixel, right mixed ones, both from the same place
  const int w = 20 + (int)(480 * pow(.5 + .5 * cos(t * .9), 2)), h = w * H / (W / 2);
  const area part = {376 - w / 2 + (int)(w / 8 * sin(t)), 270 - h / 3, w, h > 330 ? 330 : h};
  draw(&page, (area){0, 0, W / 2, H}, &world, part, (how){.op = C5_2D_COPY, .alpha = 255});
  draw(&page, (area){W / 2, 0, W / 2, H}, &world, part, (how){.op = C5_2D_COPY, .alpha = 255, .smooth = 1});
  fill(&page, (area){W / 2 - 1, 0, 2, H}, 0xffffff);
}

static void turning(double t) {
  fill(&page, all_of(&page), 0x101828);
  for (int k = 0; k < 40; k++) {
    const int size = 48 + (int)(48 * (.5 + .5 * sin(t * 2 + k % 8 * .5 + k / 8 * .7)));
    const area at = {k % 8 * 100 + 50 - size / 2, k / 8 * 96 + 48 - size / 2, size, size};
    draw(&page, at, &tile, all_of(&tile), (how){.op = C5_2D_COPY, .alpha = 255, .turn = (k + k / 8 + (int)(t * 2)) % 4});
  }
}

static void mirrors(double t) {
  // a piece of 200x240, then eight times that, each beside its mirror image
  const int w = 260 + (int)(120 * sin(t * .4)), h = w * 6 / 5;
  draw(&piece, all_of(&piece), &world, (area){(int)(300 + 280 * sin(t * .23)), (int)(70 + 65 * cos(t * .31)), w, h}, (how){.op = C5_2D_COPY, .alpha = 255});
  for (int k = 0; k < 9; k++) {
    const int size = 40 + k * 7;
    draw(&piece, (area){bounce(k * 47 + t * (25 + k * 6), 200 - size), bounce(k * 71 + t * (35 + k * 5), 240 - size), size, size}, &shapes[k % 3], all_of(&shapes[0]),
         (how){.op = C5_2D_ADD, .colour = rainbow(k / 9. + t / 6), .alpha = 150, .turn = (k + (int)t) % 4});
  }
  for (int k = 0; k < 8; k++) {
    draw(&page, (area){k % 4 * 200, k / 4 * 240, 200, 240}, &piece, all_of(&piece),
         (how){.op = C5_2D_COPY, .alpha = 255, .turn = (k & 1 ? C5_2D_MIRROR_X : 0) | (k / 4 ? C5_2D_MIRROR_Y : 0)});
  }
}

static void masks(double t) {
  fill(&page, all_of(&page), 0x0c0a18);
  for (int k = 0; k < 36; k++) {
    const double life = fmod(t / 4 + k / 36., 1);  // each comes nearer, and goes
    const int size = 16 + (int)(340 * life * life);
    const double angle = k * 2.4 + t / 5, away = 30 + 260 * life;
    const int x = W / 2 + (int)(away * 1.3 * cos(angle)) - size / 2, y = H / 2 + (int)(away * .8 * sin(angle)) - size / 2;
    if (x < 0 || y < 0 || x + size > W || y + size > H) continue;
    draw(&page, (area){x, y, size, size}, &shapes[k % 3], all_of(&shapes[0]),
         (how){.op = C5_2D_MASK, .colour = rainbow(k / 12. + t / 8), .alpha = (int)(230 * sin(3.1416 * life))});
  }
}

static void cycle_colours(double t) {
  for (int k = 0; k < 256; k++) {
    const uint32_t c = rainbow(k / 256. + t / 5);
    const double bright = .25 + .75 * pow(.5 + .5 * cos(6.2832 * (k / 64. - t)), 2);
    palette.colours[k] = 0xff000000 | rgb((c >> 16) / 255. * bright, (c >> 8 & 255) / 255. * bright, (c & 255) / 255. * bright);
  }
  take_palette();
}

static void few_colours(double t) {
  cycle_colours(t);
  draw(&page, all_of(&page), &pattern, all_of(&pattern), (how){.op = C5_2D_COPY, .alpha = 255});
}

static void fish_colours(void) {
  static const uint32_t looks[17] = {0,        0xff7a2a00, 0xffff8c1a, 0xffffffff, 0xff101010, 0xff123a7a, 0xff2f8cf0, 0xfff7e04a, 0xff101010,
                                     0xff6a1040, 0xfff04a8c, 0xffffd0e0, 0xff101010, 0xff1c5a2a, 0xff5ad05a, 0xffe8ffd0, 0xff101010};
  memcpy(palette.colours, looks, sizeof(looks));
  take_palette();
}

// The far ones first. One that swims back is mirrored
static void swim(double t, int from, int to, int top, int high) {
  for (int k = from; k < to; k++) {
    const int size = 2 + k / 8, w = 16 * size, h = 10 * size, most = W - w;
    const double at = k * 173 + t * (20 + size * 14 + k % 7 * 6);
    const int back = fmod(at, 2. * most) >= most;
    draw(&page, (area){bounce(at, most), top + (k * 97) % (high - h) + (int)(8 * sin(t * 2 + k)), w, h}, &fish, (area){0, k % 4 * 10, 16, 10},
         (how){.op = C5_2D_KEYED, .colour = 0, .alpha = 255, .turn = back ? C5_2D_MIRROR_X : 0});
  }
}

static void sprites(double t) {
  fish_colours();
  for (int k = 0; k < 24; k++) fill(&page, (area){0, k * 20, W, 20}, rgb(.02, .38 - k * .012, .62 - k * .015));
  for (int k = 0; k < 5; k++) {
    draw(&page, (area){40 + k * 130 + (int)(40 * sin(t * .4 + k)), 0, 200, 400}, &glow, (area){0, 64, 128, 64},
         (how){.op = C5_2D_SOFT_ADD, .colour = 0x60c0e0, .alpha = 60 + (int)(40 * sin(t + k * 1.7))});
  }
  swim(t, 0, 40, 20, H - 90);
  for (int k = 0; k < 24; k++) {
    const int size = 8 + k % 5 * 5;
    draw(&page, (area){20 + (k * 131) % 740 + (int)(8 * sin(t * 3 + k)), H - size - (int)fmod(k * 67 + t * (50 + k % 5 * 12), H - size), size, size}, &balls[2], all_of(&balls[2]),
         (how){.op = C5_2D_ADD, .alpha = 200});
  }
}

static void camera_video(double t) {
  draw(&page, all_of(&page), &video[(int)(t * 12) % 8], all_of(&video[0]), (how){.op = C5_2D_COPY, .alpha = 255, .smooth = 1});
}

static void feedback(double t) {
  static int last;
  const picture *before = &echo[last], *next = &echo[last ^= 1];
  // what was there, a bit larger and darker, under what is new
  draw(next, all_of(next), before, (area){8 + (int)(6 * sin(t * .7)), 5 + (int)(3 * cos(t * .9)), 384, 230}, (how){.op = C5_2D_COPY, .alpha = 255, .smooth = 1});
  tint(next, all_of(next), 0x000010, 10);
  for (int k = 0; k < 6; k++) {
    const double angle = t * 1.3 + k * 1.0472;
    draw(next, (area){200 + (int)(70 * cos(angle) + 40 * cos(t)) - 14, 120 + (int)(60 * sin(angle * 1.5)) - 14, 28, 28}, &shapes[k % 3], all_of(&shapes[0]),
         (how){.op = C5_2D_MASK, .colour = rainbow(k / 6. + t / 5), .alpha = 255});
  }
  draw(&page, all_of(&page), next, all_of(next), (how){.op = C5_2D_COPY, .alpha = 255, .smooth = 1});
}

static void everything(double t) {
  const how copy = {.op = C5_2D_COPY, .alpha = 255}, mixed = {.op = C5_2D_COPY, .alpha = 255, .smooth = 1};
  draw(&page, all_of(&page), &world, (area){100 + (int)(100 * sin(t / 2)), 60, W, H}, copy);
  ring(t, W / 2, 200, 330, 2);
  for (int k = 0; k < 2; k++) {  // two windows with a shadow: only the colours change, and video
    const area window = {50 + k * 460 + (int)(30 * sin(t + k)), 62 + (int)(24 * cos(t * 1.3 + k * 2)), 240, 136};
    tint(&page, (area){window.x + 10, window.y + 10, 240, 136}, 0, 110);
    fill(&page, (area){window.x - 3, window.y - 3, 246, 142}, 0xffffff);
    if (k == 0) cycle_colours(t);
    if (k == 0) draw(&page, window, &pattern, all_of(&pattern), copy);
    else draw(&page, window, &video[(int)(t * 12) % 8], all_of(&video[0]), mixed);
  }
  for (int k = 0; k < 7; k++) {
    const int size = 60 + (int)(24 * sin(t * 3 + k));
    draw(&page, (area){62 + k * 112 - size / 2, 290 - size / 2, size, size}, &tile, all_of(&tile),
         (how){.op = C5_2D_BLEND, .alpha = 200, .turn = (k + (int)(t * 2)) % 4 | (k & 1 ? C5_2D_MIRROR_Y : 0)});
  }
  fish_colours();
  swim(t, 12, 30, 300, 150);
  for (int k = 0; k < 6; k++) {
    draw(&page, (area){bounce(k * 131 + t * 90, W - 90), bounce(k * 77 + t * 130, H - 90), 90, 90}, &shapes[k % 3], all_of(&shapes[0]),
         (how){.op = C5_2D_MASK, .colour = rainbow(k / 6. + t / 4), .alpha = 170});
  }
  for (int k = 0; k < 10; k++) {
    draw(&page, (area){bounce(k * 61 + t * (120 + k * 9), W - 128), bounce(k * 47 + t * (80 + k * 7), H - 128), 128, 128}, &balls[k % 4], all_of(&balls[0]),
         (how){.op = C5_2D_BLEND, .alpha = 255});
  }
  for (int k = 0; k < 8; k++) {
    draw(&page, (area){bounce(k * 97 + t * (60 + k * 8), W - 160), bounce(k * 67 + t * (45 + k * 6), H - 160), 160, 160}, &glow, all_of(&glow),
         (how){.op = C5_2D_ADD, .colour = rainbow(k / 8.), .alpha = 220});
  }
  draw(&page, (area){bounce(t * 75, W - 180), 150, 180, 180}, &shapes[2], all_of(&shapes[2]), (how){.op = C5_2D_MULTIPLY, .colour = 0xff5070, .alpha = 255});
  draw(&page, (area){bounce(t * 160, W - 36), 0, 36, H}, NULL, (area){0}, (how){.op = C5_2D_INVERT, .alpha = 255});
}

static const struct {
  void (*draw)(double t);
  const char *name, *about;
} scenes[] = {
  {fills, "Fills", "300 rectangles, each one a job"},
  {wires, "Lines", "896 of them, each one a job"},
  {see_through, "See-through pictures", "48 glass balls over a landscape"},
  {light, "Light", "Glows add up, coloured glass takes away"},
  {zooming, "Zoom", "Left: the nearest pixel. Right: mixed"},
  {turning, "Turning", "40 pictures turned and resized at once"},
  {mirrors, "Mirrors", "One picture, eight times, back to back"},
  {masks, "Masks", "One grey shape, any colour and size"},
  {few_colours, "256 colours", "A still picture: only its colours change"},
  {sprites, "Sprites", "One colour is see-through, 4 kinds of fish"},
  {camera_video, "Camera video", "320x180 in YUYV, to the whole screen"},
  {feedback, "Feedback", "Each picture is made of the last one"},
  {everything, "Everything", "All of it together"},
};
#define SCENES (int)(sizeof(scenes) / sizeof(scenes[0]))

// --- the same by the processor: plain C, to compare with ---------------------------------

static int limit(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static uint32_t mix(uint32_t over, uint32_t under, uint32_t alpha) {
  const uint32_t a = alpha + (alpha >> 7), rb = (over & 0xff00ff) * a + (under & 0xff00ff) * (256 - a), g = (over & 0xff00) * a + (under & 0xff00) * (256 - a);
  return (rb >> 8 & 0xff00ff) | (g >> 8 & 0xff00);
}

static uint32_t lit(uint32_t op, uint32_t over, uint32_t under, uint32_t alpha) {
  uint32_t c = 0;
  for (int k = 0; k < 24; k += 8) {
    const uint32_t f = (over >> k & 255) * alpha / 255, t = under >> k & 255;
    const uint32_t v = op == C5_2D_ADD ? f + t : op == C5_2D_SOFT_ADD ? f + t * (255 - f) / 255 : t * (f + 255 - alpha) / 255;
    c |= (v > 255 ? 255 : v) << k;
  }
  return c;
}

static uint32_t read_smooth(const struct c5_2d_scale *r, const uint8_t *from, int fx, int fy) {
  const struct c5_2d_surface *s = &r->job.src;
  const int right = r->job.src_x + r->src_w - 1, bottom = r->job.src_y + r->src_h - 1;
  const int x = fx >> 8, y = fy >> 8, x2 = x < right ? x + 1 : x, y2 = y < bottom ? y + 1 : y, ax = fx & 255, ay = fy & 255;
  const uint8_t *top = from + y * s->stride, *low = from + y2 * s->stride;
  if (s->format == C5_2D_YUYV) {
    const int light = ((top[x * 2] * (256 - ax) + top[x2 * 2] * ax) * (256 - ay) + (low[x * 2] * (256 - ax) + low[x2 * 2] * ax) * ay) >> 16;
    const int l = 298 * (light - 16), u = top[(x & ~1) * 2 + 1] - 128, v = top[(x & ~1) * 2 + 3] - 128;
    return (uint32_t)(limit((l + 410 * v) >> 8) << 16 | limit((l - 101 * u - 209 * v) >> 8) << 8 | limit((l + 519 * u) >> 8));
  }
  const uint32_t *a = (const uint32_t *)top, *b = (const uint32_t *)low;
  return mix(mix(b[x2], b[x], ax), mix(a[x2], a[x], ax), ay);
}

static void processor_draws(const struct c5_2d_scale *r, uint8_t *to, const uint8_t *from) {
  const struct c5_2d_job *j = &r->job;
  const int w = j->w, h = j->h, across = j->turn & 1, turn = j->turn & 3;
  static int column[W];  // how far each of a row's pixels is from its first in the source
  const int size = bytes(j->src.format), step_x = across ? (int)j->src.stride : size, step_y = across ? size : (int)j->src.stride;
  const int from_w = across ? r->src_h : r->src_w, from_h = across ? r->src_w : r->src_h;
  const int back_x = (turn == C5_2D_TURN_90 || turn == C5_2D_TURN_180) != !!(j->turn & C5_2D_MIRROR_X);
  const int back_y = (turn == C5_2D_TURN_180 || turn == C5_2D_TURN_270) != !!(j->turn & C5_2D_MIRROR_Y);
  if (j->op == C5_2D_LINE) {
    const int longer = w > h ? w : h;
    for (int k = 0; k < longer; k++) {
      const int along = longer > 1 ? (k * (h - 1) + (longer - 1) / 2) / (longer - 1) : 0;
      const int x = longer > 1 ? (k * (w - 1) + (longer - 1) / 2) / (longer - 1) : 0, y = j->turn ? h - 1 - along : along;
      *((uint32_t *)(to + j->dst.offset + (j->y + y) * j->dst.stride) + j->x + x) = j->colour;
    }
    return;
  }
  for (int x = 0; from && x < w; x++) column[x] = (back_x ? w - 1 - x : x) * from_w / w * step_x;
  for (int y = 0; y < h; y++) {
    uint32_t *out = (uint32_t *)(to + j->dst.offset + (j->y + y) * j->dst.stride) + j->x;
    if (j->op == C5_2D_FILL) {
      for (int x = 0; x < w; x++) out[x] = j->colour;
      continue;
    }
    if (j->op == C5_2D_INVERT) {
      for (int x = 0; x < w; x++) out[x] = ~out[x];
      continue;
    }
    if (j->op == C5_2D_TINT) {
      for (int x = 0; x < w; x++) out[x] = mix(j->colour, out[x], j->alpha);
      continue;
    }
    if (r->flags & C5_2D_SMOOTH) {
      const int fy = (j->src_y << 8) + y * (r->src_h << 8) / h, step = (r->src_w << 16) / w;
      for (int x = 0; x < w; x++) out[x] = read_smooth(r, from, (j->src_x << 8) + (x * step >> 8), fy);
      continue;
    }
    const uint8_t *in = from + j->src_y * j->src.stride + j->src_x * size + (back_y ? h - 1 - y : y) * from_h / h * step_y;
    if (j->op == C5_2D_KEYED) {
      for (int x = 0; x < w; x++) {
        if (in[column[x]] != j->colour) out[x] = palette.colours[in[column[x]]];
      }
    } else if (j->src.format == C5_2D_INDEX8) {
      for (int x = 0; x < w; x++) out[x] = palette.colours[in[column[x]]];
    } else if (j->op == C5_2D_ADD || j->op == C5_2D_SOFT_ADD || j->op == C5_2D_MULTIPLY) {
      for (int x = 0; x < w; x++) {
        const uint32_t c = size == 1 ? j->colour : *(const uint32_t *)(in + column[x]), a = (size == 1 ? in[column[x]] : c >> 24) * j->alpha / 255;
        if (a) out[x] = lit(j->op, c, out[x], a);
      }
    } else if (j->op == C5_2D_COPY) {
      for (int x = 0; x < w; x++) out[x] = *(const uint32_t *)(in + column[x]);
    } else if (j->op == C5_2D_BLEND) {
      for (int x = 0; x < w; x++) {
        const uint32_t c = *(const uint32_t *)(in + column[x]), a = (c >> 24) * j->alpha / 255;
        if (a) out[x] = mix(c, out[x], a);
      }
    } else {
      for (int x = 0; x < w; x++) {
        const uint32_t a = in[column[x]] * j->alpha / 255;
        if (a) out[x] = mix(j->colour, out[x], a);
      }
    }
  }
}

// --- the screen, and the finger on it ----------------------------------------------------

static int panel, touch = -1, shown;
static struct fb_var_screeninfo mode;
static picture screens[2];  // the panel shows one while the other is drawn

static void open_screen(void) {
  struct fb_fix_screeninfo memory;
  if ((panel = open("/dev/fb0", O_RDWR)) < 0 || ioctl(panel, FBIOGET_VSCREENINFO, &mode) || ioctl(panel, FBIOGET_FSCREENINFO, &memory)) die("/dev/fb0");
  // the screen's second picture is for one program at a time
  struct c5_2d_alloc spare = {.size = H * W * 4, .flags = C5_2D_SPARE_PICTURE};
  if (ioctl(chip, C5_2D_IOC_ALLOC, &spare)) {
    fprintf(stderr, errno == EBUSY ? "Another program has the screen: start it with gpu_demo.sh\n" : "The screen has no second picture\n");
    exit(1);
  }
  uint8_t *at = mmap(NULL, memory.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, panel, 0);
  if (at == MAP_FAILED) die("mmap of the screen");
  for (int k = 0; k < 2; k++) {
    screens[k] = (picture){.pixels = at, .surface = {.buffer = C5_2D_SCREEN, .offset = k * memory.line_length * W, .stride = memory.line_length, .width = H, .height = W}};
  }
  for (int k = 0; k < 8 && touch < 0; k++) {
    char name[32];
    unsigned long can[ABS_CNT / 32 + 1] = {0};
    snprintf(name, sizeof(name), "/dev/input/event%d", k);
    touch = open(name, O_RDONLY | O_NONBLOCK);
    if (touch >= 0 && (ioctl(touch, EVIOCGBIT(EV_ABS, sizeof(can)), can) < 0 || !(can[ABS_MT_POSITION_X / 32] >> ABS_MT_POSITION_X % 32 & 1))) close(touch), touch = -1;
  }
}

// The page is done: a quarter turn onto the picture that is not shown, and then that one is
static void show_page(void) {
  draw(&screens[!shown], all_of(&screens[0]), &page, all_of(&page), (how){.op = C5_2D_COPY, .alpha = 255, .turn = C5_2D_TURN_270});
  finish();
}

static void flip(void) {
  shown = !shown;
  mode.yoffset = shown * W;
  if (ioctl(panel, FBIOPAN_DISPLAY, &mode)) die("showing the picture");
}

// 1 when a finger has just come down, and where
static int tapped(int *x, int *y) {
  static int at_x, at_y, down;
  struct input_event e;
  int came = 0;
  while (touch >= 0 && read(touch, &e, sizeof(e)) == sizeof(e)) {
    if (e.type == EV_ABS && e.code == ABS_MT_POSITION_X) at_x = e.value;
    if (e.type == EV_ABS && e.code == ABS_MT_POSITION_Y) at_y = e.value;
    if (e.type == EV_KEY && e.code == BTN_TOUCH) came |= e.value && !down, down = e.value;
  }
  *x = W - 1 - at_y, *y = at_x;  // the panel is on its side
  return came;
}

// --- texts -------------------------------------------------------------------------------

#define LINE_LONG 60
static picture lines[5];

// The processor writes the letters into a mask, the chip draws that in a colour
static void write_line(int line, int x, int y, uint32_t colour, const char *text) {
  static char before[5][LINE_LONG + 1];
  picture *p = &lines[line];
  const int length = (int)strnlen(text, LINE_LONG), w = length * LETTER_W;
  if (p->pixels == NULL) *p = new_picture(LINE_LONG * LETTER_W, LETTER_H, C5_2D_A8);
  if (strncmp(before[line], text, LINE_LONG)) {
    strncpy(before[line], text, LINE_LONG);
    for (int k = 0; k < length; k++) {
      const char *letter = letters[text[k] < 32 || text[k] > 126 ? 0 : text[k] - 32];
      for (int i = 0; i < LETTER_W * LETTER_H; i++) {
        const char c = letter[i];
        p->pixels[i / LETTER_W * p->surface.stride + k * LETTER_W + i % LETTER_W] = (uint8_t)((c > '9' ? c - 'a' + 10 : c - '0') * 17);
      }
    }
  }
  if (w) draw(&page, (area){x, y, w, LETTER_H}, p, (area){0, 0, w, LETTER_H}, (how){.op = C5_2D_MASK, .colour = colour, .alpha = 255});
}

static void write_texts(int scene, const char *speed) {
  char title[LINE_LONG];
  snprintf(title, sizeof(title), "%d/%d  %s", scene + 1, SCENES, scenes[scene].name);
  tint(&page, (area){0, H - 68, W, 68}, 0, 150);
  write_line(0, 16, H - 62, 0xffffff, title);
  write_line(1, 16, H - 34, 0xb8c4d8, scenes[scene].about);
  write_line(2, W - 16 - (int)strlen(speed) * LETTER_W, H - 62, by_hand ? 0xffb060 : 0x70f0a0, speed);
  tint(&page, (area){0, 0, 56, 48}, 0, 150);
  write_line(3, 28 - LETTER_W / 2, 24 - LETTER_H / 2, 0xffffff, "x");
  tint(&page, (area){W - 212, 0, 212, 48}, by_hand ? 0x803000 : 0x006030, 200);
  write_line(4, W - 106 - 8 * LETTER_W, 24 - LETTER_H / 2, 0xffffff, by_hand ? "By the processor" : "   By the chip  ");
}

// --- the show ----------------------------------------------------------------------------

static double processor_time(void) {
  struct rusage used;
  getrusage(RUSAGE_SELF, &used);
  return (double)(used.ru_utime.tv_sec + used.ru_stime.tv_sec) + (double)(used.ru_utime.tv_usec + used.ru_stime.tv_usec) / 1e6;
}

static void compare(void) {
  printf("%-22s %8s %16s %16s\n", "One picture of", "chip", "processor meanw.", "processor alone");
  for (int k = 0; k < SCENES && !stop; k++) {
    double took[2] = {0}, busy[2] = {0};
    for (by_hand = 0; by_hand < 2 && !stop; by_hand++) {
      int pictures = 0;
      for (const double start = now(); now() - start < 3 && !stop; pictures++) {
        const double before = now(), used = processor_time();
        scenes[k].draw(pictures / 10.);
        write_texts(k, by_hand ? "the processor" : "the chip");
        show_page();
        took[by_hand] += now() - before;
        busy[by_hand] += processor_time() - used;
        flip();
      }
      took[by_hand] /= pictures, busy[by_hand] /= pictures;
    }
    if (!stop) printf("%-22s %5.1f ms %13.1f ms %13.1f ms\n", scenes[k].name, took[0] * 1e3, busy[0] * 1e3, took[1] * 1e3);
  }
}

static void show(int only) {
  char speed[LINE_LONG] = "";
  int scene = only < 0 ? 0 : only, pictures = 0, x, y;
  double start = now(), since = start, used = processor_time(), drawing = 0;
  while (!stop) {
    const double before = now();
    scenes[scene].draw(before - start);
    write_texts(scene, speed);
    show_page();
    drawing += now() - before;
    flip();
    pictures++;
    if (now() - since > 1) {
      const double time = now() - since;
      snprintf(speed, sizeof(speed), "%.0f fps  %.1f ms  processor %.0f%%", pictures / time, drawing / pictures * 1e3, (processor_time() - used) / time * 100);
      since = now(), used = processor_time(), pictures = 0, drawing = 0;
    }
    const int tap = tapped(&x, &y);
    if (tap && y < 60 && x < 80) break;
    if (tap && y < 60 && x > W - 220) {
      by_hand = !by_hand;
    } else if (tap || (only < 0 && now() - start > SCENE_TIME)) {
      scene = (scene + 1) % SCENES;
      start = now();
    } else {
      continue;
    }
    since = now(), used = processor_time(), pictures = 0, drawing = 0, speed[0] = 0;
  }
}

static void on_signal(int number) {
  (void)number;
  stop = 1;
}

int main(int argc, char **argv) {
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  if ((chip = open("/dev/c5_2d", O_RDWR | O_CLOEXEC)) < 0) die("/dev/c5_2d");
  if (ioctl(chip, C5_2D_IOC_PALETTE, NULL) && errno == ENOTTY) return fprintf(stderr, "The driver is too old for this demo: update OpenCreator and restart\n"), 1;
  open_screen();
  prepare();
  if (argc > 1 && !strcmp(argv[1], "--compare")) {
    compare();
  } else {
    show(argc > 1 ? (atoi(argv[1]) + SCENES - 1) % SCENES : -1);
  }
  finish();
  if (shown) flip();  // others start with the first
  return 0;
}
