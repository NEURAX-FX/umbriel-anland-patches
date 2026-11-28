/* Private Anland legacy socket only. No DRM master or display discovery. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/un.h>
#include <unistd.h>
#include "libdisplay_consumer/display_consumer.h"

enum { W = 472, H = 320, PITCH = 1920, SIZE = H * PITCH, N = 3 };
static int active;
static void ready(void *arg) { (void)arg; active = 1; }
static void lost(void *arg) { (void)arg; active = 0; }
static void fail(const char *msg) { perror(msg); exit(1); }
static void cpu(int fd, uint64_t flags) {
    struct dma_buf_sync sync = { .flags = flags };
    while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0)
        if (errno != EINTR && errno != EAGAIN) fail("DMA_BUF_IOCTL_SYNC");
}

/* Inspect interiors away from the initial cursor, corners and quadrant seams.
 * Compare RGBA bytes (not native-endian wl_shm words). */
static int matches(const uint8_t *map, int phase) {
    const unsigned colors[] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffff00 };
    for (int q = 0; q < 4; ++q) {
        unsigned c = colors[(q + phase) % 4];
        int x = (q & 1 ? 3 : 1) * W / 4, y = (q & 2 ? 3 : 1) * H / 4;
        for (int dy = -4; dy <= 4; ++dy) for (int dx = -4; dx <= 4; ++dx) {
            const uint8_t *p = map + (y + dy) * PITCH + (x + dx) * 4;
            if (p[0] != (c >> 16) || p[1] != ((c >> 8) & 255) || p[2] != (c & 255)) return 0;
        }
    }
    return 1;
}
static void key(display_ctx *ctx, int code) {
    struct InputEvent ev = { .type = INPUT_TYPE_KEY, .key = { .keycode = code, .action = INPUT_ACTION_DOWN } };
    if (push_input_event(ctx, &ev)) fail("key down");
    ev.key.action = INPUT_ACTION_UP;
    if (push_input_event(ctx, &ev)) fail("key up");
}
int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] != '/' || strlen(argv[1]) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr, "usage: consumer /absolute/private/anland.sock\n"); return 2;
    }
    signal(SIGALRM, SIG_DFL); alarm(60); /* also bounds blocking legacy library calls */
    setvbuf(stdout, NULL, _IOLBF, 0);
    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC), fds[N];
    if (heap < 0) fail("system heap");
    struct buf_info layout[N]; uint8_t *map[N];
    for (int i = 0; i < N; ++i) {
        struct dma_heap_allocation_data a = { .len = SIZE, .fd_flags = O_RDWR | O_CLOEXEC };
        if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a) < 0) fail("DMA_HEAP_IOCTL_ALLOC");
        fds[i] = a.fd;
        map[i] = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
        if (map[i] == MAP_FAILED) fail("mmap");
        cpu(fds[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        memset(map[i], 0x55, SIZE);
        cpu(fds[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        layout[i] = (struct buf_info){ .width = W, .height = H, .stride = PITCH, .format = 1 };
    }
    close(heap);
    display_ctx *ctx;
    if (connect_to_deamon(&ctx, argv[1]) || set_screen_info(ctx, W, H, 1, 60000) ||
        set_fallback_callback(ctx, lost, NULL) || set_exit_fallback_callback(ctx, ready, NULL) ||
        push_dmabufs(ctx, fds, layout, N)) fail("Anland setup");
    puts("CONSUMER_READY");
    unsigned seen = 0; int phase = 0;
    for (int i = 0;; i = (i + 1) % N) {
        usleep(16000);
        if (select_dmabuf(ctx, i)) fail("select_dmabuf");
        if (!active) continue;
        int fence = refresh_done(ctx);
        if (!active) { fprintf(stderr, "producer lost\n"); return 1; }
        if (fence >= 0) {
            struct pollfd p = { .fd = fence, .events = POLLIN };
            if (poll(&p, 1, 3000) != 1 || p.revents != POLLIN) { fprintf(stderr, "invalid or stalled render fence\n"); return 1; }
            close(fence);
        } /* The legacy protocol also permits synchronous completion without an fd. */
        cpu(fds[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        int match = matches(map[i], phase);
        cpu(fds[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        if (!match) continue;
        if (!phase) { printf("INITIAL slot=%d; injecting KEY_A\n", i); key(ctx, KEY_A); phase = 1; }
        else if (phase == 1 && (seen |= 1u << i) == (1u << N) - 1) { key(ctx, KEY_B); phase = 2; }
        else if (phase == 2) break;
    }
    puts("PASS changed pattern verified on all three slots");
    disconnect(ctx);
    return 0;
}
