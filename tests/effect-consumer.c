/* Independent observer: only the Anland socket and selected output DMA-BUFs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "libdisplay_consumer/display_consumer.h"
#include "effect-scene.h"

enum { SLOTS = 3, PITCH = (EFFECT_WIDTH * 4 + 64) & ~63, BYTES = PITCH * EFFECT_HEIGHT };
static void die(const char *s) { fprintf(stderr, "effect-consumer: %s\n", s); exit(1); }
static void syserr(const char *s) { perror(s); exit(1); }
static int64_t now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) syserr("clock_gettime");
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void cpu_sync(int fd, uint64_t flags) {
    struct dma_buf_sync sync = { .flags = flags };
    while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0)
        if (errno != EINTR && errno != EAGAIN) syserr("DMA_BUF_IOCTL_SYNC");
}
static void wait_fence(int fd) {
    if (fd == -1) return; /* Valid synchronous legacy completion. */
    if (fd < -1) die("Anland completion failed or timed out");
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int n;
    do n = poll(&p, 1, 3000); while (n < 0 && errno == EINTR);
    if (n != 1 || p.revents != POLLIN) die("invalid or stalled Anland render fence");
    close(fd);
}

/* Consume exactly one line. A partial command cannot stop the idle frame pump,
 * and a second buffered line is not consumed until the first has been served. */
static bool command(char *line, size_t size) {
    static size_t pos;
    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    int delay = 16;
    for (;;) {
        int n = poll(&p, 1, delay);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) syserr("poll stdin");
        if (!n) return false;
        char c;
        ssize_t count = read(p.fd, &c, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) syserr("read stdin");
        if (!count) die("unexpected EOF before quit");
        if (c == '\n') { line[pos] = '\0'; pos = 0; return true; }
        if (!c || pos + 1 >= size) die("malformed command");
        line[pos++] = c;
        delay = 0;
    }
}

struct mismatch { const char *part; int x, y, channel, got, low, high; };
static bool gray(const uint8_t *map, int x, int y, int low, int high,
                 const char *part, struct mismatch *why) {
    /* Anland format 1 is RGBA bytes, not a native-endian SHM word. */
    const uint8_t *p = map + y * PITCH + x * 4;
    for (int c = 0; c < 3; c++) {
        if (p[c] < low || p[c] > high) {
            *why = (struct mismatch){ part, x, y, c, p[c], low, high };
            return false;
        }
    }
    return true;
}

static bool stamped(const uint8_t *map, int epoch, struct mismatch *why) {
    int stamp = effect_stamp(epoch) & 255;
    for (int y = 4; y < STAMP_SIZE - 4; y++) for (int x = 4; x < STAMP_SIZE - 4; x++)
        if (!gray(map, STAMP_X + x, STAMP_Y + y, stamp - 3, stamp + 3, "stamp", why)) return false;
    return true;
}

enum popup_phase { NO_POPUP, RULE_ONLY, RULE_CLIENT, RESTORED };
/* Two scanlines cross the checker mean step, one in the client region and
 * one outside. Keep the gradient itself, not merely a blurred/not-blurred bit. */
static bool popup_matches(const uint8_t *map, enum popup_phase phase, struct mismatch *why) {
    static uint8_t reference[2][CHILD_W - 64][3];
    for (int row = 0; row < 2; row++) {
        int y = CHILD_Y + (row ? 3 : 1) * CHILD_H / 4;
        for (int i = 0; i < CHILD_W - 64; i++) {
            int x = CHILD_X + 32 + i;
            bool right = x >= CHILD_X + CHILD_W / 2;
            int v = effect_pixel(x, y) & 255;
            if (phase == RESTORED) {
                /* Away from the step: top smooth even where the rule skipped
                 * it, bottom sharp even where the rule used to blur it. */
                if (abs(x - (CHILD_X + CHILD_W / 2)) < 32) continue;
                int low = row ? v - 5 : right ? 140 : 50;
                int high = row ? v + 5 : right ? 214 : 124;
                if (!gray(map, x, y, low, high, "restored client region", why)) return false;
                continue;
            }
            if (phase == RULE_ONLY) {
                /* Prove the rule is active AND its mask is selective. */
                if (!right && !gray(map, x, y, v - 4, v + 4, "rule mask hole", why)) return false;
                if (x >= CHILD_X + 160 && !gray(map, x, y, 140, 214, "rule blur", why)) return false;
                memcpy(reference[row][i], map + y * PITCH + x * 4, 3);
            } else for (int c = 0; c < 3; c++) {
                int want = reference[row][i][c], got = map[y * PITCH + x * 4 + c];
                if (abs(got - want) > 1) {
                    *why = (struct mismatch){ "rule-only reference", x, y, c, got, want - 1, want + 1 };
                    return false;
                }
            }
        }
    }
    return true;
}

static bool matches(const uint8_t *map, bool blur, struct mismatch *why) {

    /* Oracle in child-local coordinates, independent of the client's region
     * operations. Walk a grid across both lobes AND their surroundings. Each
     * 8x8 tile contributes a full 4x4 checker period away from raster edges. */
    for (int ty = -16; ty < 224; ty += 8) for (int tx = -32; tx < 304; tx += 8) {
        bool first = tx >= 0 && tx < 96 && ty >= 16 && ty < 160;
        bool hole = tx >= 24 && tx < 64 && ty >= 48 && ty < 96;
        bool second = tx >= 160 && tx < CHILD_W && ty >= 80 && ty < CHILD_H;
        bool smooth = blur && ((first && !hole) || second);
        const char *part = hole ? "hole" : first ? "first lobe" : second ? "second lobe" :
            tx < 0 || tx >= CHILD_W || ty < 0 || ty >= CHILD_H ? "outside child" : "gap/exterior";
        for (int dy = 2; dy < 6; dy++) for (int dx = 2; dx < 6; dx++) {
            int x = CHILD_X + tx + dx, y = CHILD_Y + ty + dy;
            int expected = effect_pixel(x, y) & 255;
            /* Left and right checker means are 80 and 172 (roughly 111
             * and 190 for averaging in linear light). Require EVERY sampled
             * pixel to be intermediate, with non-overlapping luminance bands:
             * neither an untouched checker nor a uniform fill can pass. */
            int low = smooth ? (first ? 50 : 142) : expected - 4;
            int high = smooth ? (first ? 124 : 214) : expected + 4;
            if (!gray(map, x, y, low, high, part, why)) return false;
        }
    }
    return true;
}

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] != '/' || strlen(argv[1]) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr, "usage: effect-consumer /absolute/private/anland.sock\n"); return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap < 0) syserr("/dev/dma_heap/system");
    int fds[SLOTS]; uint8_t *map[SLOTS]; struct buf_info info[SLOTS];
    for (int i = 0; i < SLOTS; i++) {
        struct dma_heap_allocation_data a = { .len = BYTES, .fd_flags = O_RDWR | O_CLOEXEC };
        if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a)) syserr("DMA_HEAP_IOCTL_ALLOC");
        fds[i] = a.fd;
        map[i] = mmap(NULL, BYTES, PROT_READ, MAP_SHARED, fds[i], 0);
        if (map[i] == MAP_FAILED) syserr("mmap");
        info[i] = (struct buf_info){ .width = EFFECT_WIDTH, .height = EFFECT_HEIGHT, .stride = PITCH, .format = 1 };
    }
    close(heap);
    display_ctx *ctx;
    if (connect_to_deamon(&ctx, argv[1]) || set_screen_info(ctx, EFFECT_WIDTH, EFFECT_HEIGHT, 1, 60000) ||
        push_dmabufs(ctx, fds, info, SLOTS)) die("Anland registration failed");

    bool ready = false, pending = false, blur = false, last_blur = false;
    enum popup_phase popup = NO_POPUP;
    int epoch = 0, last_epoch = 0, streak = 0;
    int64_t deadline = now_ms() + 10000;
    struct mismatch why = { .part = "none" };
    char line[40];
    for (int i = 0;; i = (i + 1) % SLOTS) {
        if (ready && !pending) {
            if (command(line, sizeof(line))) {
                if (!strcmp(line, "quit")) break;
                char *num;
                if (!strncmp(line, "sharp ", 6)) { blur = false; num = line + 6; }
                else if (!strncmp(line, "blur ", 5)) { blur = true; num = line + 5; }
                else if (!strncmp(line, "rule-only ", 10)) { popup = RULE_ONLY; num = line + 10; }
                else if (!strncmp(line, "rule-client ", 12)) { popup = RULE_CLIENT; num = line + 12; }
                else if (!strncmp(line, "restored ", 9)) { popup = RESTORED; num = line + 9; }
                else die("unknown pixel command");
                if (!*num || strlen(num) > 2 || num[strspn(num, "0123456789")]) die("invalid epoch");
                epoch = atoi(num);
                if (epoch < 1 || epoch > 31 || epoch < last_epoch || (epoch == last_epoch && blur == last_blur))
                    die("expected fresh epoch, or opposite geometry at the same reload epoch");
                pending = true; streak = 0; deadline = now_ms() + 8000;
                fprintf(stderr, "awaiting %s\n", line);
            }
        } else usleep(16000);

        if (select_dmabuf(ctx, i)) {
            if (ready || errno != EAGAIN) syserr("select_dmabuf");
            if (now_ms() >= deadline) die("timed out waiting for Anland producer");
            continue;
        }
        wait_fence(refresh_done(ctx, 3000));
        if (!ready) {
            /* Keep the pointer away from the stamp and pixel samples. */
            struct InputEvent ev = { .type = INPUT_TYPE_POINTER_MOTION,
                .pointer_motion = { .x = EFFECT_WIDTH - 2, .y = EFFECT_HEIGHT - 2 } };
            if (push_input_event(ctx, &ev)) die("cannot position pointer");
            ready = true; puts("READY");
        }
        if (!pending) {
            if (release_dmabuf(ctx)) syserr("release_dmabuf");
            continue;
        }
        cpu_sync(fds[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        bool match = stamped(map[i], epoch, &why) &&
            (popup ? popup_matches(map[i], popup, &why) : matches(map[i], blur, &why));
        cpu_sync(fds[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        if (release_dmabuf(ctx)) syserr("release_dmabuf");
        /* A complete round trip of slots after the command must show its
         * stamp and geometry, even if no new scene damage arrived. For an unstamped
         * reload the previous assertion proved the opposite on every slot. */
        streak = match ? streak + 1 : 0;
        if (streak == SLOTS) {
            last_epoch = epoch; last_blur = blur; pending = false; puts("OK");
        } else if (now_ms() >= deadline) {
            fprintf(stderr, "%s: only %d consecutive matches; last mismatch: %s (%d,%d) channel %d = %d, expected [%d,%d]\n",
                    line, streak, why.part, why.x, why.y, why.channel, why.got, why.low, why.high);
            return 1;
        }
    }
    disconnect(ctx);
    for (int i = 0; i < SLOTS; i++) { munmap(map[i], BYTES); close(fds[i]); }
    puts("OK");
    return 0;
}
