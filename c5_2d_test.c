// SPDX-License-Identifier: GPL-2.0-only
// Tests /dev/c5_2d on the printer: every kind of job against the same done by the
// processor, and that jobs reaching outside of their buffers are refused.
//   c5_2d_test          a few seconds, nothing on the screen changes
//   c5_2d_test --quick  one job of each kind, for the start of the printer
//   c5_2d_test --speed  how long a whole screen takes
#define _GNU_SOURCE
#include "c5_2d.h"

#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define W 800
#define H 480
#define SIZE (W * H * 4 + 4096)

static int device, tolerance_seen;
static uint8_t *pixels[3], *wanted;

static uint32_t rng(void) {
  static uint32_t state = 2463534242u;
  state ^= state << 13;
  state ^= state >> 17;
  return state ^= state << 5;
}
static int number(int from, int to) { return from + rng() % (to - from + 1); }
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static int run(struct c5_2d_job *jobs, int count) {
  struct c5_2d_submit submit = {.jobs = (uintptr_t)jobs, .count = count};
  if (ioctl(device, C5_2D_IOC_SUBMIT, &submit)) return -errno;
  return ioctl(device, C5_2D_IOC_WAIT, &submit.fence) ? -errno : 0;
}
static uint32_t palette[256];
static int new_palette(void) {
  for (int i = 0; i < 256; i++) palette[i] = rng();
  return ioctl(device, C5_2D_IOC_PALETTE, palette);
}
static int has_source(const struct c5_2d_job *j) { return j->op != C5_2D_FILL && j->op <= C5_2D_XOR; }
static int pixel_size(uint32_t format) { return format == C5_2D_A8 || format == C5_2D_INDEX8 ? 1 : format <= C5_2D_ARGB8888 ? 4 : 2; }

static uint32_t read_pixel(const struct c5_2d_surface *s, const uint8_t *base, int x, int y) {
  const uint8_t *at = base + s->offset + y * s->stride + x * pixel_size(s->format);
  if (s->format == C5_2D_A8) return *at << 24;
  if (s->format == C5_2D_INDEX8) return palette[*at];
  if (s->format == C5_2D_RGB565) {
    const uint32_t v = *(const uint16_t *)at, r = v >> 11, g = v >> 5 & 63, b = v & 31;
    return 0xff000000 | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
  }
  return *(const uint32_t *)at | (s->format == C5_2D_XRGB8888 ? 0xff000000 : 0);
}
static void write_pixel(const struct c5_2d_surface *s, uint8_t *base, int x, int y, uint32_t c) {
  uint8_t *at = base + s->offset + y * s->stride + x * pixel_size(s->format);
  if (s->format == C5_2D_RGB565) *(uint16_t *)at = (c >> 19 & 31) << 11 | (c >> 10 & 63) << 5 | (c >> 3 & 31);
  else *(uint32_t *)at = c;
}
// the nearest of so many, corners on corners. The chip counts another way to make smaller
static int nearest(int at, int from, int to) {
  if (to == 1) return from / 2;
  if (from <= to) return (at * (from - 1) + (to - 2) / 2) / (to - 1);
  return (int)(((int64_t)at * (((int64_t)(from - 1) << 16) / (to - 1)) + 32767) >> 16);
}
// whether one lies between two as good as exactly: the chip takes either
static int has_ties(int from, int to) {
  for (int i = 1; i < to - 1; i++) {
    const double at = (double)i * (from - 1) / (to - 1);
    if (fabs(at - floor(at) - 0.5) < 0.01) return 1;
  }
  return 0;
}
static void by_hand_from(const struct c5_2d_job *j, uint8_t *base, int src_w, int src_h) {
  const int across = j->turn & 1, w = across ? src_h : src_w, h = across ? src_w : src_h;  // once turned
  for (int y = 0; y < j->h; y++) {
    for (int x = 0; x < j->w; x++) {
      const int tx = nearest(j->turn & C5_2D_MIRROR_X ? j->w - 1 - x : x, w, j->w), ty = nearest(j->turn & C5_2D_MIRROR_Y ? j->h - 1 - y : y, h, j->h);
      const uint32_t to = read_pixel(&j->dst, base, j->x + x, j->y + y);
      int sx = tx, sy = ty;
      if ((j->turn & 3) == C5_2D_TURN_90) sx = ty, sy = w - 1 - tx;
      if ((j->turn & 3) == C5_2D_TURN_180) sx = w - 1 - tx, sy = h - 1 - ty;
      if ((j->turn & 3) == C5_2D_TURN_270) sx = h - 1 - ty, sy = tx;
      uint32_t c = 0xff000000 | j->colour;
      if (j->op == C5_2D_INVERT) c = ~to;
      if (has_source(j) || j->op == C5_2D_TINT) {
        const uint32_t s = has_source(j) ? read_pixel(&j->src, pixels[j->src.buffer], j->src_x + sx, j->src_y + sy) : c;
        const int opaque = j->op == C5_2D_TINT || j->src.format == C5_2D_XRGB8888 || j->src.format == C5_2D_RGB565;
        if (j->op == C5_2D_COPY) c = s;
        else if (j->op == C5_2D_XOR) c = s ^ to;
        else if (j->op == C5_2D_KEYED) {
          if (j->src.format == C5_2D_INDEX8 ? pixels[j->src.buffer][j->src.offset + (j->src_y + sy) * j->src.stride + j->src_x + sx] == j->colour : (s & 0xffffff) == j->colour) continue;
          c = s;
        } else {
          const uint32_t from = has_source(j) && j->src.format == C5_2D_A8 ? j->colour : s;
          const double a = (opaque ? 255 : s >> 24) * j->alpha / 65025.;
          c = 0xff000000;
          for (int i = 0; i < 24; i += 8) {
            const double f = (from >> i & 255) * a, t = to >> i & 255;
            double v = f + t * (1 - a);
            if (j->op == C5_2D_ADD) v = f + t > 255 ? 255 : f + t;
            if (j->op == C5_2D_SOFT_ADD) v = f + t * (1 - f / 255);
            if (j->op == C5_2D_MULTIPLY) v = f * t / 255 + t * (1 - a);
            c |= (uint32_t)(v + 0.5) << i;
          }
        }
      }
      write_pixel(&j->dst, base, j->x + x, j->y + y, c);
    }
  }
}
static void by_hand(const struct c5_2d_job *j, uint8_t *base) {
  const int across = j->turn & 1;
  by_hand_from(j, base, across ? j->h : j->w, across ? j->w : j->h);
}
// C5_2D_SMOOTH: across, then down, each pixel a mix of up to 9
static void mix(const double *from, int step, int count, double ratio, int at, double *to) {
  const double middle = (at + 0.5) * ratio - 0.5, reach = ratio > 1 ? ratio : 1;
  double sum = 0;
  to[0] = to[1] = to[2] = to[3] = 0;
  // the 9 around it, the farther half of a pixel counted from where the chip starts
  for (int i = (int)floor(middle + 0.5) - 4; i <= (int)floor(middle + 0.5) + 4; i++) {
    const double weight = reach - fabs(i - middle);
    if (weight <= 0) continue;
    const double *pixel = from + (i < 0 ? 0 : i >= count ? count - 1 : i) * step;
    sum += weight;
    for (int c = 0; c < 4; c++) to[c] += weight * pixel[c];
  }
  for (int c = 0; c < 4; c++) to[c] /= sum;
}
static double within(double v, double from, double to) { return v < from ? from : v > to ? to : v; }
// a pixel of video, already limited to its range, to blue, green and red
static void colours(double *p) {
  const double l = 298 * (p[0] - 16), u = p[1] - 128, v = p[2] - 128;
  p[0] = within((l + 519 * u) / 256, 0, 255), p[1] = within((l - 101 * u - 209 * v) / 256, 0, 255);
  p[2] = within((l + 410 * v) / 256, 0, 255);
}
static void smooth_by_hand(const struct c5_2d_scale *s, uint8_t *base) {
  const struct c5_2d_job *j = &s->job;
  const int video = j->src.format >= C5_2D_YUYV;
  double *from = malloc(s->src_w * s->src_h * 32), *between = malloc(j->w * s->src_h * 32), out[4];
  for (int y = 0; y < s->src_h; y++) {
    for (int x = 0; x < s->src_w; x++) {
      double *to = from + (y * s->src_w + x) * 4;
      if (video) {
        const uint8_t *two = pixels[j->src.buffer] + j->src.offset + (j->src_y + y) * j->src.stride + (j->src_x + x) / 2 * 4;
        const int uyvy = j->src.format == C5_2D_UYVY;
        to[0] = within(two[(x & 1) * 2 + uyvy], 16, 235), to[3] = 255;
        to[1] = within(two[1 - uyvy], 16, 240), to[2] = within(two[3 - uyvy], 16, 240);
        colours(to);
      } else {
        const uint32_t p = read_pixel(&j->src, pixels[j->src.buffer], j->src_x + x, j->src_y + y);
        for (int c = 0; c < 4; c++) to[c] = p >> c * 8 & 255;
      }
    }
  }
  for (int y = 0; y < s->src_h; y++)
    for (int x = 0; x < j->w; x++) mix(from + y * s->src_w * 4, 4, s->src_w, (double)s->src_w / j->w, x, between + (y * j->w + x) * 4);
  for (int y = 0; y < j->h; y++) {
    for (int x = 0; x < j->w; x++) {
      uint32_t p = 0;
      mix(between + x * 4, j->w * 4, s->src_h, (double)s->src_h / j->h, y, out);
      for (int c = 0; c < 4; c++) p |= (uint32_t)(within(out[c], 0, 255) + 0.5) << c * 8;
      write_pixel(&j->dst, base, j->x + x, j->y + y, p);
    }
  }
  free(from);
  free(between);
}
// 0 when all of the buffer is as wanted: exact, or within a few steps where colours were mixed
static int compare_within(const struct c5_2d_job *j, const char *name, int allowed);
static int compare(const struct c5_2d_job *j, const char *name) {
  const int exact = j->op < C5_2D_BLEND || (j->op >= C5_2D_KEYED && j->op <= C5_2D_INVERT);
  return compare_within(j, name, exact ? 0 : j->dst.format == C5_2D_RGB565 ? 9 : 4);
}
static int compare_within(const struct c5_2d_job *j, const char *name, int allowed) {
  const uint8_t *got = pixels[j->dst.buffer];
  const int mixed = allowed > 0, small = j->dst.format == C5_2D_RGB565;
  for (int i = 0; i < SIZE; i += 4) {
    if (*(const uint32_t *)(got + i) == *(const uint32_t *)(wanted + i)) continue;
    const long rel = (long)i - j->dst.offset;
    int worst = 256;
    if (rel >= 0) {
      const int y = rel / j->dst.stride, x = rel % j->dst.stride / pixel_size(j->dst.format);
      worst = 0;
      for (int k = 0; k <= small; k++) {
        const int inside = x + k >= j->x && x + k < j->x + j->w && y >= j->y && y < j->y + j->h;
        const uint32_t a = read_pixel(&j->dst, got, x + k, y), b = read_pixel(&j->dst, wanted, x + k, y);
        for (int c = 0; c < 24; c += 8) {
          const int d = abs((int)(a >> c & 255) - (int)(b >> c & 255));
          if (d > worst) worst = d;
          if (d && !inside) worst = 256;
        }
      }
      if (worst <= 255 && worst > tolerance_seen && mixed) tolerance_seen = worst;
      if (worst <= allowed) continue;
    }
    printf("%s: op %u turn %u alpha %u formats %u to %u, %ux%u from %u,%u to %u,%u: at byte %d %08x for %08x (%s)\n", name, j->op, j->turn, j->alpha,
           j->src.format, j->dst.format, j->w, j->h, j->src_x, j->src_y, j->x, j->y, i, *(const uint32_t *)(got + i),
           *(const uint32_t *)(wanted + i), worst > 255 ? "outside of the job" : "inside");
    return 1;
  }
  return 0;
}
static struct c5_2d_surface surface(int buffer, uint32_t format, int w, int h) {
  const int row = w * pixel_size(format);
  return (struct c5_2d_surface){.buffer = buffer, .offset = 64 * number(0, 8), .stride = row + (-row & 15) + 16 * number(0, 3), .width = w, .height = h, .format = format};
}
static struct c5_2d_job any_job(int op, int most) {
  struct c5_2d_job j = {.op = op, .colour = rng() & 0xffffff, .alpha = number(0, 2) ? 255 : number(0, 255)};
  j.w = number(1, most), j.h = number(1, most);
  if (has_source(&j)) j.turn = number(0, 15);
  const int across = j.turn & 1, from_w = across ? j.h : j.w, from_h = across ? j.w : j.h;
  const int dw = j.w + number(0, 40), dh = j.h + number(0, 40), sw = from_w + number(0, 40), sh = from_h + number(0, 40);
  j.dst = surface(1, number(0, 3) ? C5_2D_XRGB8888 : C5_2D_RGB565, dw, dh);
  j.x = number(0, dw - j.w), j.y = number(0, dh - j.h);
  if (has_source(&j)) {
    const int light = op == C5_2D_ADD || op == C5_2D_SOFT_ADD || op == C5_2D_MULTIPLY, kind = number(0, 5);
    uint32_t format = op == C5_2D_MASK || (light && !kind) ? C5_2D_A8 : op == C5_2D_BLEND || (light && kind < 4) ? C5_2D_ARGB8888 : j.dst.format;
    if (format != C5_2D_A8 && kind == 5) format = C5_2D_INDEX8;
    if (op == C5_2D_KEYED && format == C5_2D_RGB565) format = C5_2D_XRGB8888;
    j.src = surface(2, format, sw, sh);
    j.src_x = number(0, sw - from_w), j.src_y = number(0, sh - from_h);
  }
  return j;
}
static int try_all(int times, int most) {
  static const char *names[] = {"fill", "copy", "blend", "mask", "add", "soft add", "multiply", "keyed", "xor", "invert", "tint"};
  int bad = 0;
  for (int op = 0; op < C5_2D_LINE; op++) {
    int done = 0;
    tolerance_seen = 0;
    for (int i = 0; i < times; i++) {
      struct c5_2d_job j = any_job(op, most);
      // written on one core, sent off from the other: neither's cache may keep any of it back
      cpu_set_t core;
      CPU_ZERO(&core);
      CPU_SET(i & 1, &core);
      sched_setaffinity(0, sizeof(core), &core);
      for (int k = 0; k < SIZE / 4; k += 1 + 7 * (i > 4)) {
        ((uint32_t *)pixels[1])[k] = rng();
        ((uint32_t *)pixels[2])[k] = rng();
      }
      if (i % 3 == 0 && new_palette()) return perror("palette"), 1;
      if (op == C5_2D_KEYED) {  // a third of it is see-through
        uint8_t *from = pixels[2] + j.src.offset;
        if (j.src.format == C5_2D_INDEX8) j.colour = 7;
        for (int k = 0; k < SIZE - 4096; k += pixel_size(j.src.format)) {
          if (rng() % 3) continue;
          if (j.src.format == C5_2D_INDEX8) from[k] = 7;
          else *(uint32_t *)(from + k) = j.colour | (rng() & 0xff000000);
        }
      }
      memcpy(wanted, pixels[1], SIZE);
      by_hand(&j, wanted);
      CPU_ZERO(&core);
      CPU_SET(!(i & 1), &core);
      sched_setaffinity(0, sizeof(core), &core);
      const int error = run(&j, 1);
      if (error) return printf("%s: %s\n", names[op], strerror(-error)), 1;
      if (compare(&j, names[op])) {
        bad = 1;
        break;
      }
      done++;
    }
    if (times > 1 && done == times) printf("%s: %d jobs as wanted, at most %d of 255 off\n", names[op], times, tolerance_seen);
  }
  return bad;
}
static void fill_random(int plain, int video) {
  for (int k = 0; k < SIZE / 4; k++) {
    ((uint32_t *)pixels[1])[k] = rng();
    ((uint32_t *)pixels[2])[k] = rng();
  }
  // one colour has to stay that, whatever is mixed
  const uint32_t half = rng() & 0xffff, colour = video ? half * 0x10001 : rng();  // of video two pixels
  if (plain) for (int k = 0; k < SIZE / 4; k++) ((uint32_t *)pixels[2])[k] = colour;
}
static int run_scale(struct c5_2d_scale *s) {
  if (ioctl(device, C5_2D_IOC_SCALE, s)) return -errno;
  return ioctl(device, C5_2D_IOC_WAIT, &s->fence) ? -errno : 0;
}
static int try_scaling(int times, int most) {
  static const char *names[] = {"scaled copy", "scaled blend", "scaled mask", "scaled add", "scaled soft add", "scaled multiply", "scaled keyed", "scaled xor", "smooth", "smooth video"};
  int bad = 0;
  for (int kind = 0; kind < 10; kind++) {
    const int smooth = kind >= 8, video = kind == 9;
    int done = 0;
    tolerance_seen = 0;
    for (int i = 0; i < times; i++) {
      struct c5_2d_scale s = {.job = any_job(smooth ? C5_2D_COPY : C5_2D_COPY + kind, most), .flags = smooth ? C5_2D_SMOOTH : 0};
      struct c5_2d_job *j = &s.job;
      if (i % 8 == 3) j->w = 1;
      if (i % 8 == 5) j->h = 1;
      if (smooth) j->turn = 0;
      if (smooth && j->src.format == C5_2D_INDEX8) j->src.format = C5_2D_XRGB8888;
      const int along_w = j->turn & 1 ? j->h : j->w, along_h = j->turn & 1 ? j->w : j->h;
      do s.src_w = i % 8 == 1 ? along_w : number(1, i % 3 ? 100 : 380); while (has_ties(s.src_w, along_w));
      do s.src_h = i % 8 == 2 ? along_h : number(1, i % 3 ? 100 : 380); while (has_ties(s.src_h, along_h));
      j->src = surface(2, video ? (i & 1 ? C5_2D_YUYV : C5_2D_UYVY) : j->src.format, (s.src_w + number(0, 40) + video) & ~video, s.src_h + number(0, 40));
      j->src_x = number(0, j->src.width - s.src_w) & ~video, j->src_y = number(0, j->src.height - s.src_h);
      if (kind == 6 && j->src.format == C5_2D_INDEX8) j->colour = rng() & 255;
      const int plain = smooth && i % 4 == 0;
      fill_random(plain, video);
      memcpy(wanted, pixels[1], SIZE);
      smooth ? smooth_by_hand(&s, wanted) : by_hand_from(j, wanted, s.src_w, s.src_h);
      const int error = run_scale(&s);
      if (error) return printf("%s: %s\n", names[kind], strerror(-error)), 1;
      // it places them in steps of 1/32, which between black and white is 8 each way.
      // Much smaller, one of its 9 pixels may be the next one instead
      const int much = s.src_w > 4 * j->w || s.src_h > 4 * j->h, allowed = (plain ? 3 : much ? 50 : 20) + (j->dst.format == C5_2D_RGB565 ? 9 : 0);
      if (smooth ? compare_within(j, names[kind], allowed) : compare(j, names[kind])) {
        printf("  from %ux%u\n", s.src_w, s.src_h);
        bad = 1;
        break;
      }
      done++;
    }
    if (times > 1 && done == times) printf("%s: %d jobs as wanted, at most %d of 255 off\n", names[kind], times, tolerance_seen);
  }
  return bad;
}
static int refused_scale(const char *what, struct c5_2d_scale s) {
  if (run_scale(&s) == -EINVAL) return 0;
  printf("not refused, scaled: %s\n", what);
  return 1;
}
static int refused(const char *what, struct c5_2d_job j) {
  if (run(&j, 1) == -EINVAL) return 0;
  printf("not refused: %s\n", what);
  return 1;
}
static int try_wrong_ones(void) {
  const struct c5_2d_surface good = {.buffer = 1, .stride = W * 4, .width = W, .height = H}, from = {.buffer = 2, .stride = W * 4, .width = W, .height = H};
  const struct c5_2d_job ok = {.op = C5_2D_COPY, .alpha = 255, .dst = good, .src = from, .w = 10, .h = 20};
  struct c5_2d_job j;
  int bad = 0;
#define WRONG(change) (j = ok, change, bad |= refused(#change, j))
  WRONG(j.x = W - 9);
  WRONG(j.y = H - 19);
  WRONG(j.src_x = W - 9);
  WRONG(j.src_y = H - 19);
  WRONG((j.turn = C5_2D_TURN_90, j.src_x = W - 19));
  WRONG((j.turn = C5_2D_TURN_270, j.src_y = H - 9));
  WRONG(j.w = 0);
  WRONG(j.dst.height = 60000);
  WRONG(j.dst.offset = 0xffffffc0);
  WRONG(j.dst.offset = 3);
  WRONG(j.src.stride = W * 4 - 16);
  WRONG(j.src.stride = W * 4 + 8);
  WRONG(j.src.stride = 0x10000);
  WRONG(j.dst.buffer = 4);
  WRONG(j.src.buffer = 0xffffffff);
  WRONG(j.dst.format = C5_2D_A8);
  WRONG(j.src.format = C5_2D_A8);
  WRONG(j.op = C5_2D_MASK);
  WRONG(j.op = 12);
  WRONG(j.turn = 16);
  WRONG((j.op = C5_2D_FILL, j.turn = C5_2D_MIRROR_X));
  WRONG((j.op = C5_2D_LINE, j.turn = C5_2D_MIRROR_Y));
  WRONG((j.op = C5_2D_LINE, j.x = W - 9));
  WRONG((j.op = C5_2D_KEYED, j.src.format = C5_2D_RGB565));
  WRONG((j.op = C5_2D_KEYED, j.src.format = C5_2D_A8));
  WRONG(j.src.format = C5_2D_INDEX8);  // no palette yet
  if (new_palette()) bad = printf("no palette: %s\n", strerror(errno));
  WRONG((j.op = C5_2D_KEYED, j.src.format = C5_2D_INDEX8, j.colour = 256));
  WRONG(j.alpha = 256);
  WRONG((j.src.format = C5_2D_YUYV, j.src.stride = W * 2));
  WRONG(j.src.format = 7);
  const struct c5_2d_scale fine = {.job = ok, .src_w = 30, .src_h = 40};
  struct c5_2d_scale s;
#define WRONG_SCALE(change) (s = fine, change, bad |= refused_scale(#change, s))
  WRONG_SCALE(s.job.src_x = W - 29);
  WRONG_SCALE(s.job.src_y = H - 39);
  WRONG_SCALE((s.job.turn = C5_2D_TURN_90, s.job.src_y = H - 39));
  WRONG_SCALE(s.job.x = W - 9);
  WRONG_SCALE(s.src_w = 0);
  WRONG_SCALE(s.src_h = 0);
  WRONG_SCALE(s.src_w = 65535);
  WRONG_SCALE(s.flags = 2);
  WRONG_SCALE(s.job.op = C5_2D_FILL);
  WRONG_SCALE(s.job.op = C5_2D_LINE);
  WRONG_SCALE(s.job.op = C5_2D_TINT);
  WRONG_SCALE((s.job.src.format = C5_2D_YUYV, s.job.src.stride = W * 2));
  WRONG_SCALE((s.flags = C5_2D_SMOOTH, s.job.turn = C5_2D_TURN_180));
  WRONG_SCALE((s.flags = C5_2D_SMOOTH, s.job.op = C5_2D_BLEND, s.job.src.format = C5_2D_ARGB8888));
  WRONG_SCALE((s.flags = C5_2D_SMOOTH, s.job.src.format = C5_2D_YUYV, s.job.src.stride = W * 2, s.job.src_x = 1));
  WRONG_SCALE((s.flags = C5_2D_SMOOTH, s.src_h = 60000));
  struct c5_2d_submit submit = {.jobs = 16, .count = 1};
  if (!ioctl(device, C5_2D_IOC_SUBMIT, &submit) || errno != EFAULT) bad = printf("not refused: jobs from nowhere\n");
  submit.count = 33;
  if (!ioctl(device, C5_2D_IOC_SUBMIT, &submit) || errno != EINVAL) bad = printf("not refused: too many jobs\n");
  if (!bad) printf("jobs outside of their buffers: refused\n");
  return bad;
}
// many at once, each on top of the last: they have to run in order
static int try_order(void) {
  struct c5_2d_job jobs[32];
  for (int round = 0; round < 40; round++) {
    memset(pixels[1], 0, SIZE);
    memset(wanted, 0, SIZE);
    __u32 fence = 0;
    for (int group = 0; group < 12; group++) {
      const int count = number(1, 32);
      for (int i = 0; i < count; i++) {
        jobs[i] = (struct c5_2d_job){.op = i & 1 ? C5_2D_COPY : C5_2D_FILL, .colour = rng() & 0xffffff, .alpha = 255, .w = number(1, 60), .h = number(1, 60),
                                     .dst = {.buffer = 1, .stride = W * 4, .width = W, .height = H}, .src = {.buffer = 1, .stride = W * 4, .width = W, .height = H}};
        jobs[i].x = number(0, 60), jobs[i].y = number(0, 60);
        jobs[i].src_x = number(200, 300), jobs[i].src_y = number(0, 60);
        if (i % 4 == 2) jobs[i].x += 200;
      }
      uint8_t *kept = pixels[1];
      pixels[1] = wanted;
      for (int i = 0; i < count; i++) by_hand(&jobs[i], wanted);
      pixels[1] = kept;
      struct c5_2d_submit submit = {.jobs = (uintptr_t)jobs, .count = count};
      if (ioctl(device, C5_2D_IOC_SUBMIT, &submit)) return perror("submit"), 1;
      fence = submit.fence;
    }
    if (ioctl(device, C5_2D_IOC_WAIT, &fence)) return perror("wait"), 1;
    for (int i = 0; i < SIZE; i += 4)
      if ((*(uint32_t *)(pixels[1] + i) ^ *(uint32_t *)(wanted + i)) & 0xffffff) return printf("order: wrong at byte %d in round %d\n", i, round), 1;
  }
  printf("order: 40 rounds of 12 groups as wanted\n");
  return 0;
}
// all kinds in one go, on two surfaces and with turns: what one leaves set must not reach the next
static int try_mixed(void) {
  struct c5_2d_job jobs[32];
  for (int round = 0; round < 600; round++) {
    const int count = number(2, 32);
    fill_random(0, 0);
    memcpy(wanted, pixels[1], SIZE);
    if (new_palette()) return perror("palette"), 1;
    for (int k = 0; k < 256; k++) palette[k] = rng() & 1 ? palette[k] | 0xff000000 : 0;
    if (ioctl(device, C5_2D_IOC_PALETTE, palette)) return perror("palette"), 1;
    // see-through or not at all, or what is a step off would add up
    for (int k = 0; k < W * 200; k++) pixels[2][W * 200 * 4 + k] = rng() & 1 ? 255 : 0;
    for (int k = 0; k < W * 200; k++) ((uint32_t *)pixels[2])[k] = rng() & 1 ? rng() | 0xff000000 : 0;
    for (int i = 0; i < count; i++) {
      static const int ops[] = {C5_2D_FILL, C5_2D_COPY, C5_2D_BLEND, C5_2D_MASK, C5_2D_ADD, C5_2D_KEYED, C5_2D_XOR, C5_2D_INVERT, C5_2D_TINT};
      const int second = rng() % 4 == 0, op = ops[rng() % 9];
      struct c5_2d_job *j = &jobs[i];
      *j = (struct c5_2d_job){.op = op, .colour = rng() & 0xffffff, .alpha = 255, .w = number(1, 180), .h = number(1, 180),
                              .dst = {.buffer = 1, .offset = second ? 240 * W * 4 : 0, .stride = W * 4, .width = second ? 400 : W, .height = 240},
                              .src = {.buffer = 2, .stride = W * 4, .width = W, .height = 200, .format = op == C5_2D_BLEND || op == C5_2D_ADD ? C5_2D_ARGB8888 : 0}};
      if (op == C5_2D_KEYED) j->colour = 0;
      if (op == C5_2D_MASK || rng() % 4 == 0) j->src.offset = W * 200 * 4, j->src.stride = W, j->src.format = op == C5_2D_MASK ? C5_2D_A8 : C5_2D_INDEX8;
      if (has_source(j) && rng() % 3 == 0) j->turn = rng() % 16;
      j->x = number(0, j->dst.width - j->w), j->y = number(0, 240 - j->h);
      if (round & 1) {  // small ones side by side: they share the engine's cache lines
        j->w = number(1, 40), j->h = number(1, 12);
        j->x = number(0, 60), j->y = number(0, 30);
      }
      j->src_x = number(0, W - 180), j->src_y = number(0, 20);
      by_hand(j, wanted);
    }
    if (run(jobs, count)) return perror("mixed"), 1;
    for (int i = 0; i < SIZE; i += 4) {
      if ((*(uint32_t *)(pixels[1] + i) ^ *(uint32_t *)(wanted + i)) & 0xffffff)
        return printf("mixed: %08x for %08x at %d,%d in round %d of %d jobs\n", *(uint32_t *)(pixels[1] + i), *(uint32_t *)(wanted + i), i / 4 % W, i / 4 / W, round, count), 1;
    }
  }
  printf("mixed: 600 groups of all kinds as wanted\n");
  return 0;
}
// a pixel for each step along the longer side, never more than half a pixel from the ideal line
static int try_lines(void) {
  for (int i = 0; i < 300; i++) {
    const int small = i % 4 == 3;
    struct c5_2d_job j = {.op = C5_2D_LINE, .colour = 0xffffff, .alpha = 255, .w = i % 9 == 1 ? 1 : number(1, 300), .h = i % 9 == 2 ? 1 : number(1, 300), .turn = i & 1 ? C5_2D_MIRROR_X : 0,
                          .dst = {.buffer = 1, .stride = W * 4, .width = W, .height = H, .format = small ? C5_2D_RGB565 : 0}};
    if (i == 0) j.w = j.h = 1;
    j.x = number(0, W - j.w), j.y = number(0, H - j.h);
    if (i % 5 == 0) j.x = W - j.w, j.y = H - j.h;
    memset(pixels[1], 0, SIZE);
    const int error = run(&j, 1);
    if (error) return printf("line: %s\n", strerror(-error)), 1;
    const int longer = j.w > j.h ? j.w : j.h;
    int seen = 0, bad = 0;
    for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
        const uint32_t c = read_pixel(&j.dst, pixels[1], x, y) & 0xffffff;
        if (!c) continue;
        const int along = j.w >= j.h ? x - j.x : j.turn ? j.y + j.h - 1 - y : y - j.y;
        const double t = longer == 1 ? 0 : (double)along / (longer - 1);
        const double wx = j.x + t * (j.w - 1), wy = j.turn ? j.y + j.h - 1 - t * (j.h - 1) : j.y + t * (j.h - 1);
        if (c != 0xffffff || fabs(wx - x) > 0.51 || fabs(wy - y) > 0.51) {
          if (!bad++) printf("line %d: %ux%u at %u,%u turn %u format %u: %06x at %d,%d, wanted %.2f,%.2f\n", i, j.w, j.h, j.x, j.y, j.turn, j.dst.format, c, x, y, wx, wy);
        }
        seen++;
      }
    }
    if (bad || seen != longer) return printf("line %d: %d pixels, not %d, %d of them wrong\n", i, seen, longer, bad), 1;
  }
  printf("lines: 300 as wanted\n");
  return 0;
}
// the processor may go on right beside a job, in other 64 bytes: neither gets in the way of the other
static int try_beside(int rounds) {
  uint32_t *to = (uint32_t *)pixels[1], *from = (uint32_t *)pixels[2];
  uint32_t sum = 0;
  int wrong = 0;
  for (int round = 0; round < rounds; round++) {
    int stale = 0;
    const int x1 = 16 * number(1, 20), x2 = x1 + 16 * number(1, 28), y1 = number(1, 100), y2 = y1 + number(1, 300);
    for (int k = 0; k < W * H; k++) from[k] = rng() & 0xffffff, to[k] = round;
    struct c5_2d_job j = {.op = C5_2D_COPY, .alpha = 255, .x = x1, .y = y1, .w = x2 - x1, .h = y2 - y1, .src_x = x1, .src_y = y1,
                          .dst = {.buffer = 1, .stride = W * 4, .width = W, .height = H}, .src = {.buffer = 2, .stride = W * 4, .width = W, .height = H}};
    struct c5_2d_submit submit = {.jobs = (uintptr_t)&j, .count = 1};
    if (ioctl(device, C5_2D_IOC_SUBMIT, &submit)) return perror("submit"), 1;
    for (int y = 0; y < H; y++) {
      const int beside = y >= y1 && y < y2;
      for (int x = beside ? x1 - 16 : 0; x < (beside ? x1 : W); x++) sum += to[y * W + x], to[y * W + x] = y;
      for (int x = x2; beside && x < x2 + 16; x++) sum += to[y * W + x], to[y * W + x] = y;
    }
    if (ioctl(device, C5_2D_IOC_WAIT, &submit.fence)) return perror("wait"), 1;
    for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
        const int beside = y >= y1 && y < y2, inside = beside && x >= x1 && x < x2, mine = !beside || (x >= x1 - 16 && x < x2 + 16);
        const uint32_t want = inside ? from[y * W + x] : mine ? (uint32_t)y : (uint32_t)round;
        if (((to[y * W + x] ^ want) & 0xffffff) && !stale++)
          printf("beside: %08x for %08x at %d,%d of %d to %d,%d to %d in round %d\n", to[y * W + x], want, x, y, x1, x2, y1, y2, round);
      }
    }
    wrong += stale > 0;
  }
  // the sum is there for the reading not to be left out
  printf("beside a job: %d of %d rounds as wanted (%08x)\n", rounds - wrong, rounds, sum);
  return wrong > 0;
}
static long free_pages(void) {
  char line[200];
  long n = -1;
  FILE *f = fopen("/proc/meminfo", "r");
  while (f && fgets(line, sizeof(line), f)) if (sscanf(line, "MemFree: %ld", &n) == 1) break;
  if (f) fclose(f);
  return n;
}
// buffers that come and go, also with a job still under way, give all of it back
static int try_memory(void) {
  const long page = sysconf(_SC_PAGESIZE), before = free_pages();
  for (int round = 0; round < 400; round++) {
    uint8_t *maps[8];
    for (int i = 0; i < 8; i++) {
      struct c5_2d_alloc alloc = {.size = 65536};
      if (ioctl(device, C5_2D_IOC_ALLOC, &alloc)) return perror("alloc again"), 1;
      maps[i] = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, device, alloc.buffer * page);
      if (maps[i] == MAP_FAILED) return perror("map again"), 1;
      struct c5_2d_job j = {.op = C5_2D_FILL, .colour = round, .alpha = 255, .w = 64, .h = 256, .dst = {.buffer = alloc.buffer, .stride = 256, .width = 64, .height = 256}};
      struct c5_2d_submit submit = {.jobs = (uintptr_t)&j, .count = 1};
      if (maps[i][65535] || ioctl(device, C5_2D_IOC_SUBMIT, &submit)) return printf("a new buffer is not empty, or takes no job\n"), 1;
    }
    for (int i = 0; i < 8; i++) munmap(maps[i], 65536);
  }
  const long lost = before - free_pages();
  printf("memory: 3200 buffers came and went, %ld kB less free\n", lost);
  return lost > 8192;  // of the 200 MB they were
}
// the screen's second picture: all kinds of jobs in it as well, and for one at a time
static int try_spare(const struct c5_2d_info *info) {
  struct c5_2d_alloc alloc = {.size = 2 * SIZE, .flags = C5_2D_SPARE_PICTURE}, second = alloc;
  if (info->spare_size == 0) return printf("spare picture: there is none\n"), 0;
  if (alloc.size > info->spare_size) alloc.size = second.size = info->spare_size;
  if (ioctl(device, C5_2D_IOC_ALLOC, &alloc)) {
    if (errno == EBUSY) return printf("spare picture: in use, not tested\n"), 0;
    return perror("spare picture"), 1;
  }
  uint8_t *map = mmap(NULL, alloc.size, PROT_READ | PROT_WRITE, MAP_SHARED, device, alloc.buffer * sysconf(_SC_PAGESIZE));
  if (map == MAP_FAILED) return perror("map spare picture"), 1;
  if (!ioctl(device, C5_2D_IOC_ALLOC, &second) || errno != EBUSY) return printf("spare picture: given away twice\n"), 1;
  int bad = 0;
  for (int i = 0; i < 100 && !bad; i++) {
    const int w = 16 * number(1, 12), h = number(1, 150), at = 64 * number(0, 8000), shift = number(0, 3);
    if (at + w * h * 4 > (int)alloc.size) continue;
    for (int k = 0; k < w * h; k++) ((uint32_t *)(map + at))[k] = rng(), ((uint32_t *)pixels[2])[k] = rng();
    struct c5_2d_job j = {.op = C5_2D_COPY, .alpha = 255, .x = shift, .w = w - shift, .h = h, .dst = {.buffer = alloc.buffer, .offset = at, .stride = w * 4, .width = w, .height = h},
                          .src = {.buffer = 2, .stride = w * 4, .width = w, .height = h}};
    uint32_t *kept = malloc(w * h * 4);
    memcpy(kept, map + at, w * h * 4);
    if (run(&j, 1)) return perror("job in spare picture"), 1;
    for (int k = 0; k < w * h; k++) {
      const uint32_t want = k % w < shift ? kept[k] : ((uint32_t *)pixels[2])[k - shift];
      bad |= (((uint32_t *)(map + at))[k] ^ want) & 0xffffff;
    }
    free(kept);
  }
  munmap(map, alloc.size);
  if (ioctl(device, C5_2D_IOC_ALLOC, &second)) return perror("spare picture again"), 1;
  printf("spare picture: %s, %u bytes\n", bad ? "WRONG" : "as wanted", info->spare_size);
  return bad != 0;
}
static void speed(void) {
  static const char *names[] = {"fill", "copy", "blend", "mask", "quarter turn", "quarter turn of 60 rows"};
  for (int k = 0; k < 6; k++) {
    struct c5_2d_job j = {.op = k > 3 ? C5_2D_COPY : k, .alpha = 255, .w = W, .h = H,
                          .dst = {.buffer = 1, .stride = W * 4, .width = W, .height = H}, .src = {.buffer = 2, .stride = W * 4, .width = W, .height = H}};
    if (k == C5_2D_BLEND) j.src.format = C5_2D_ARGB8888;
    if (k == C5_2D_MASK) j.src.format = C5_2D_A8, j.src.stride = W;
    if (k > 3) j.turn = C5_2D_TURN_90, j.w = j.dst.width = H, j.h = j.dst.height = W, j.dst.stride = H * 4;
    if (k == 5) j.src.height = j.w = 60;
    double start = now(), submitting = 0;
    for (int i = 0; i < 50; i++) {
      struct c5_2d_submit submit = {.jobs = (uintptr_t)&j, .count = 1};
      const double a = now();
      ioctl(device, C5_2D_IOC_SUBMIT, &submit);
      submitting += now() - a;
      ioctl(device, C5_2D_IOC_WAIT, &submit.fence);
    }
    printf("%-24s %6.2f ms, %.2f of them the processor's\n", names[k], (now() - start) / 50, submitting / 50);
  }
  for (int k = 0; k < 3; k++) {
    static const char *many[] = {"320 fills of 16x16", "320 fills of 8x120", "320 letters of 12x26"};
    static const int size[][2] = {{16, 16}, {8, 120}, {12, 26}};
    static struct c5_2d_job jobs[320];
    for (int i = 0; i < 320; i++) {
      jobs[i] = (struct c5_2d_job){.op = k == 2 ? C5_2D_MASK : C5_2D_FILL, .colour = k == 2 ? 0xffffff : i, .alpha = 255, .x = i % 40 * 20, .y = i / 40 * 40, .w = size[k][0], .h = size[k][1],
                                   .dst = {.buffer = 1, .stride = W * 4, .width = W, .height = H}, .src = {.buffer = 2, .stride = W, .width = W, .height = H, .format = C5_2D_A8}, .src_x = i % 60 * 12};
    }
    double start = now(), submitting = 0;
    for (int n = 0; n < 50; n++) {
      struct c5_2d_submit submit = {0};
      const double a = now();
      for (int i = 0; i < 320; i += 32) {
        submit = (struct c5_2d_submit){.jobs = (uintptr_t)&jobs[i], .count = 32};
        if (ioctl(device, C5_2D_IOC_SUBMIT, &submit)) return perror(many[k]);
      }
      submitting += now() - a;
      ioctl(device, C5_2D_IOC_WAIT, &submit.fence);
    }
    printf("%-24s %6.2f ms, %.2f of them the processor's\n", many[k], (now() - start) / 50, submitting / 50);
  }
  for (int k = 0; k < 4; k++) {
    static const char *scaled[] = {"320x200 enlarged", "320x200 smoothly", "video 640x360", "video 1280x720"};
    static const int from[][2] = {{320, 200}, {320, 200}, {640, 360}, {1280, 720}};
    struct c5_2d_scale s = {.src_w = from[k][0], .src_h = from[k][1], .flags = k ? C5_2D_SMOOTH : 0};
    s.job = (struct c5_2d_job){.op = C5_2D_COPY, .alpha = 255, .w = W, .h = H, .dst = {.buffer = 1, .stride = W * 4, .width = W, .height = H},
                               .src = {.buffer = 2, .stride = from[k][0] * (k > 1 ? 2 : 4), .width = from[k][0], .height = from[k][1], .format = k > 1 ? C5_2D_YUYV : 0}};
    if (k == 3) s.job.src.buffer = 3;
    double start = now(), submitting = 0;
    for (int i = 0; i < 50; i++) {
      const double a = now();
      if (ioctl(device, C5_2D_IOC_SCALE, &s)) return perror(scaled[k]);
      submitting += now() - a;
      ioctl(device, C5_2D_IOC_WAIT, &s.fence);
    }
    printf("%-24s %6.2f ms, %.2f of them the processor's\n", scaled[k], (now() - start) / 50, submitting / 50);
  }
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const int quick = argc > 1 && !strcmp(argv[1], "--quick");
  struct c5_2d_info info;
  // the node comes a moment after the module
  for (int i = 0; i < 50 && (device = open("/dev/c5_2d", O_RDWR | O_CLOEXEC)) < 0; i++) usleep(20000);
  if (device < 0 || ioctl(device, C5_2D_IOC_INFO, &info)) return perror("/dev/c5_2d"), 1;
  if (info.version != C5_2D_VERSION) return printf("driver version %u, not %u\n", info.version, C5_2D_VERSION), 1;
  wanted = malloc(SIZE);
  for (int i = 1; i < 3; i++) {
    struct c5_2d_alloc alloc = {.size = SIZE};
    if (ioctl(device, C5_2D_IOC_ALLOC, &alloc) || alloc.buffer != (unsigned)i) return perror("alloc"), 1;
    pixels[i] = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, device, alloc.buffer * sysconf(_SC_PAGESIZE));
    if (pixels[i] == MAP_FAILED) return perror("mmap"), 1;
  }
  if (argc > 1 && !strcmp(argv[1], "--speed")) {
    struct c5_2d_alloc alloc = {.size = 1280 * 720 * 2};  // number 3, for a video
    if (ioctl(device, C5_2D_IOC_ALLOC, &alloc)) return perror("alloc"), 1;
    return speed(), 0;
  }
  if (argc > 1 && !strcmp(argv[1], "--beside")) return try_beside(1500);
  if (quick) return try_all(1, 100) || try_scaling(1, 100);
  if (try_wrong_ones() | try_all(60, 300)) return 1;
  printf("the screen's memory is %u bytes\n", info.screen_size);
  if (try_scaling(80, 300) || try_order() || try_mixed() || try_lines() || try_beside(300) || try_memory() || try_spare(&info)) return 1;
  return 0;
}
