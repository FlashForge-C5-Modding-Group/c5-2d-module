// SPDX-License-Identifier: GPL-2.0-only
// Tests /dev/c5_2d on the printer: every kind of job against the same done by the
// processor, and that jobs reaching outside of their buffers are refused.
//   c5_2d_test          a few seconds, nothing on the screen changes
//   c5_2d_test --quick  one job of each kind, for the start of the printer
//   c5_2d_test --speed  how long a whole screen takes
#define _GNU_SOURCE
#include "c5_2d.h"

#include <errno.h>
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
static int pixel_size(uint32_t format) { return format == C5_2D_A8 ? 1 : format == C5_2D_RGB565 ? 2 : 4; }

static uint32_t read_pixel(const struct c5_2d_surface *s, const uint8_t *base, int x, int y) {
  const uint8_t *at = base + s->offset + y * s->stride + x * pixel_size(s->format);
  if (s->format == C5_2D_A8) return *at << 24;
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
static void by_hand(const struct c5_2d_job *j, uint8_t *base) {
  for (int y = 0; y < j->h; y++) {
    for (int x = 0; x < j->w; x++) {
      int sx = x, sy = y;
      if (j->turn == C5_2D_TURN_90) sx = y, sy = j->w - 1 - x;
      if (j->turn == C5_2D_TURN_180) sx = j->w - 1 - x, sy = j->h - 1 - y;
      if (j->turn == C5_2D_TURN_270) sx = j->h - 1 - y, sy = x;
      uint32_t c = 0xff000000 | j->colour;
      if (j->op != C5_2D_FILL) {
        const uint32_t s = read_pixel(&j->src, pixels[j->src.buffer], j->src_x + sx, j->src_y + sy);
        if (j->op == C5_2D_COPY) c = s;
        else {
          const uint32_t from = j->op == C5_2D_MASK ? j->colour : s, to = read_pixel(&j->dst, base, j->x + x, j->y + y);
          const int a = ((s >> 24) * j->alpha + 127) / 255;
          c = 0xff000000;
          for (int i = 0; i < 24; i += 8) c |= (uint32_t)(((from >> i & 255) * a + (to >> i & 255) * (255 - a) + 127) / 255) << i;
        }
      }
      write_pixel(&j->dst, base, j->x + x, j->y + y, c);
    }
  }
}
// 0 when all of the buffer is as wanted: exact, or within a few steps where colours were mixed
static int compare(const struct c5_2d_job *j, const char *name) {
  const uint8_t *got = pixels[j->dst.buffer];
  const int mixed = j->op >= C5_2D_BLEND, small = j->dst.format == C5_2D_RGB565, allowed = mixed ? (small ? 9 : 4) : 0;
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
  if (op != C5_2D_FILL) j.turn = number(0, 3);
  const int across = j.turn & 1, from_w = across ? j.h : j.w, from_h = across ? j.w : j.h;
  const int dw = j.w + number(0, 40), dh = j.h + number(0, 40), sw = from_w + number(0, 40), sh = from_h + number(0, 40);
  j.dst = surface(1, number(0, 3) ? C5_2D_XRGB8888 : C5_2D_RGB565, dw, dh);
  j.x = number(0, dw - j.w), j.y = number(0, dh - j.h);
  if (op != C5_2D_FILL) {
    j.src = surface(2, op == C5_2D_MASK ? C5_2D_A8 : op == C5_2D_BLEND ? C5_2D_ARGB8888 : j.dst.format, sw, sh);
    j.src_x = number(0, sw - from_w), j.src_y = number(0, sh - from_h);
  }
  return j;
}
static int try_all(int times, int most) {
  static const char *names[] = {"fill", "copy", "blend", "mask"};
  for (int op = 0; op < 4; op++) {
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
      memcpy(wanted, pixels[1], SIZE);
      by_hand(&j, wanted);
      CPU_ZERO(&core);
      CPU_SET(!(i & 1), &core);
      sched_setaffinity(0, sizeof(core), &core);
      const int error = run(&j, 1);
      if (error) return printf("%s: %s\n", names[op], strerror(-error)), 1;
      if (compare(&j, names[op])) return 1;
    }
    if (times > 1) printf("%s: %d jobs as wanted\n", names[op], times);
  }
  return 0;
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
  WRONG(j.op = 9);
  WRONG(j.turn = 4);
  WRONG(j.alpha = 256);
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
  if (argc > 1 && !strcmp(argv[1], "--speed")) return speed(), 0;
  if (quick) return try_all(1, 100);
  if (try_wrong_ones() || try_all(60, 300) || try_order() || try_memory() || try_spare(&info)) return 1;
  printf("mixed colours are at most %d of 255 off, the screen's memory is %u bytes\n", tolerance_seen, info.screen_size);
  return 0;
}
