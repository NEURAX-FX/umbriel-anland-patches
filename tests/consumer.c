/* Private Anland socket; the GPU test uses only a private BO on vgem. */
#define _GNU_SOURCE
#include <drm/vgem_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/input-event-codes.h>
#include <linux/sync_file.h>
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

enum { N = 3 };
static int width = 472, height = 320, pitch;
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
        int x = (q & 1 ? 3 : 1) * width / 4, y = (q & 2 ? 3 : 1) * height / 4;
        for (int dy = -4; dy <= 4; ++dy) for (int dx = -4; dx <= 4; ++dx) {
            const uint8_t *p = map + (y + dy) * pitch + (x + dx) * 4;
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
static int fence_state(int fd, int ms, int ready) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    struct sync_file_info info = {0};
    return fd >= 0 && poll(&p, 1, ms) == ready && p.revents == (ready ? POLLIN : 0) &&
        !ioctl(fd, SYNC_IOC_FILE_INFO, &info) && info.status == ready;
}
static int pixels(int fd, const uint8_t *map, int phase) {
    cpu(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    int match = matches(map, phase);
    cpu(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    return match;
}
static int gated_frame(display_ctx *ctx, int fd, const uint8_t *map, int phase, int *forwarded) {
    int drm = open("/dev/dri/card1", O_RDWR | O_CLOEXEC);
    char name[16] = {0};
    struct drm_version version = { .name = name, .name_len = sizeof(name) - 1 };
    if (drm < 0 || ioctl(drm, DRM_IOCTL_VERSION, &version)) fail("vgem card1");
    if (strcmp(name, "vgem")) { fputs("card1 is not vgem\n", stderr); exit(1); }
    struct drm_mode_create_dumb bo = { .width = 1, .height = 1, .bpp = 32 };
    if (ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &bo)) fail("CREATE_DUMB");
    struct drm_prime_handle prime = { .handle = bo.handle, .flags = DRM_CLOEXEC };
    if (ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime)) fail("PRIME_HANDLE_TO_FD");
    struct drm_vgem_fence_attach attach = { .handle = bo.handle, .flags = VGEM_FENCE_WRITE };
    if (ioctl(drm, DRM_IOCTL_VGEM_FENCE_ATTACH, &attach)) fail("VGEM_FENCE_ATTACH");
    struct dma_buf_export_sync_file gate = { .flags = DMA_BUF_SYNC_RW, .fd = -1 };
    if (ioctl(prime.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &gate)) fail("EXPORT_SYNC_FILE");
    close(prime.fd);
    if (!fence_state(gate.fd, 0, 0)) { fputs("release gate not pending\n", stderr); exit(1); }
    if (select_dmabuf_fenced(ctx, 0, gate.fd)) fail("select gated slot");
    close(gate.fd);
    int done = refresh_done(ctx, 3000); /* Must get the fd BEFORE opening the gate. */
    int held = fence_state(done, 100, 0);
    struct drm_vgem_fence_signal signal = { .fence = attach.out_fence };
    if (ioctl(drm, DRM_IOCTL_VGEM_FENCE_SIGNAL, &signal)) fail("VGEM_FENCE_SIGNAL");
    close(drm); /* also drops the dumb handle; process exit closes it on errors */
    if (!held || !fence_state(done, 3000, 1) || !pixels(fd, map, phase)) {
        fprintf(stderr, "gated phase %d failed: completion fd=%d, held=%d\n", phase, done, held); exit(1);
    }
    /* An unchanged handoff passes the original vgem sync_file through. A
     * redraw, even one with identical pixels, is not evidence of this path. */
    struct sync_file_info info = {0};
    if (ioctl(done, SYNC_IOC_FILE_INFO, &info)) fail("sync_file count");
    *forwarded = 0;
    if (info.num_fences == 1) {
        struct sync_fence_info detail = {0};
        info.sync_fence_info = (uintptr_t)&detail;
        if (ioctl(done, SYNC_IOC_FILE_INFO, &info)) fail("sync_file detail");
        *forwarded = !strcmp(detail.driver_name, "vgem");
    }
    return done;
}
static void staging(display_ctx *ctx, int fd, const uint8_t *map) {
    int ack = 1;
    for (int n = 0; n < 50 && ack; ++n) {
        ack = wait_for_gpu_staging(ctx, 100);
        if (ack < 0 && errno != EAGAIN) fail("GPU staging ACK");
    }
    if (ack) { fputs("GPU staging ACK timed out; refusing legacy fallback\n", stderr); exit(1); }
    int release = -1, phase = 0, stable = 0, returned = 0;
    for (;;) {
        if (select_dmabuf_fenced(ctx, 0, release)) fail("select staging slot");
        /* Even if a completion packet is already queued, the outstanding
         * slot must not be selected again until refresh_done consumes it. */
        if (release < 0 && !returned &&
            (select_dmabuf_fenced(ctx, 0, -1) != -1 || errno != EBUSY)) {
            fputs("double handoff of in-flight staging slot was not rejected\n", stderr); exit(1);
        }
        if (release >= 0) { close(release); returned = 1; }
        release = refresh_done(ctx, 3000);
        if (release < -1) { fprintf(stderr, "staging completion failed or timed out: %d\n", release); exit(1); }
        if (release >= 0 && !fence_state(release, 3000, 1)) {
            fputs("staging render did not return a successfully signaled sync_file\n", stderr); exit(1);
        }
        int match = pixels(fd, map, phase);
        if (!match && stable) { fputs("unchanged staging frame corrupted\n", stderr); exit(1); }
        if (match && ++stable == 4) {
            if (phase) break;
            if (release >= 0) close(release); /* already waited and finished reading */
            int forwarded;
            close(gated_frame(ctx, fd, map, 0, &forwarded));
            if (!forwarded) { release = -1; stable = 3; continue; } /* alarm bounds redraws */
            key(ctx, KEY_A); /* force different pixels in the very same allocation */
            /* No outstanding slot: wait for the post-commit Wayland roundtrip. */
            const char *path = getenv("ANLAND_TEST_KEY_ACK");
            int ackfd = path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
            char byte;
            if (ackfd < 0 || read(ackfd, &byte, 1) != 1 || byte != 'A') {
                fputs("missing pattern commit ACK\n", stderr); exit(1);
            }
            close(ackfd);
            release = gated_frame(ctx, fd, map, 1, &forwarded);
            if (forwarded) { fputs("changed frame returned the release gate\n", stderr); exit(1); }
            phase = 1; stable = 1;
        }
        usleep(16000);
    }
    if (release >= 0) close(release);
    if (!returned) { fputs("no real staging fence returned as a release dependency\n", stderr); exit(1); }
    puts("PASS: pending GPU staging release gated unchanged and changed pixels on slot 0");
}
int main(int argc, char **argv) {
    enum { INITIAL, RESUME, RESIZE, GPU } session = INITIAL;
    if (argc == 3 && !strcmp(argv[2], "resume")) session = RESUME;
    else if (argc == 3 && !strcmp(argv[2], "resize")) session = RESIZE;
    else if (argc == 3 && !strcmp(argv[2], "gpu")) session = GPU;
    if ((argc != 2 && session == INITIAL) || argv[1][0] != '/' || strlen(argv[1]) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr, "usage: consumer /absolute/private/anland.sock [resume|resize|gpu]\n"); return 2;
    }
    signal(SIGALRM, SIG_DFL); alarm(20); /* also bounds blocking legacy library calls */
    if (session == RESIZE) { width = 320; height = 472; }
    pitch = (width * 4 + (session == GPU ? 63 : 64)) & ~63;
    int count = session == GPU ? 1 : N; /* negotiated protocol has only slot zero */
    size_t bytes = (size_t)height * pitch;
    uint32_t refresh = session == RESIZE ? 90000 : session == RESUME ? 120000 : 60000;
    setvbuf(stdout, NULL, _IOLBF, 0);
    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC), fds[N];
    if (heap < 0) fail("system heap");
    struct buf_info layout[N]; uint8_t *map[N];
    for (int i = 0; i < count; ++i) {
        struct dma_heap_allocation_data a = { .len = bytes, .fd_flags = O_RDWR | O_CLOEXEC };
        if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a) < 0) fail("DMA_HEAP_IOCTL_ALLOC");
        fds[i] = a.fd;
        map[i] = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
        if (map[i] == MAP_FAILED) fail("mmap");
        cpu(fds[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        memset(map[i], 0x55, bytes);
        cpu(fds[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        layout[i] = (struct buf_info){ .width = width, .height = height, .stride = pitch, .format = 1 };
    }
    close(heap);
    display_ctx *ctx;
    int connected = session == GPU ? connect_to_deamon_gpu(&ctx, argv[1]) : connect_to_deamon(&ctx, argv[1]);
    if (connected || set_screen_info(ctx, width, height, 1, refresh) ||
        push_dmabufs(ctx, fds, layout, count)) fail("Anland setup");
    if (session == GPU) {
        staging(ctx, fds[0], map[0]);
        disconnect(ctx);
        return 0;
    }
    puts("CONSUMER_READY");
    unsigned seen = 0; int phase = session == RESIZE ? 1 : 0, first = 1;
    for (int i = 0;; i = (i + 1) % N) {
        usleep(16000);
        if (select_dmabuf(ctx, i)) {
            if (errno == EAGAIN) { i = N - 1; continue; }
            fail("select_dmabuf");
        }
        int fence = refresh_done(ctx, 3000);
        if (fence < -1) { fputs("legacy completion failed or timed out\n", stderr); return 1; }
        if (fence >= 0) {
            struct pollfd p = { .fd = fence, .events = POLLIN };
            if (poll(&p, 1, 3000) != 1 || p.revents != POLLIN) { fprintf(stderr, "invalid or stalled render fence\n"); return 1; }
            close(fence);
        } /* The legacy protocol also permits synchronous completion without an fd. */
        cpu(fds[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        int match = matches(map[i], phase);
        cpu(fds[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        if (release_dmabuf(ctx)) fail("release_dmabuf");
        if (first && session != INITIAL) {
            if (session == RESUME && !match) { fputs("first resumed frame is stale or blank\n", stderr); return 1; }
            struct InputEvent ev = { .type = INPUT_TYPE_DISPLAY_REFRESH, .display.refresh_mhz = refresh };
            if (push_input_event(ctx, &ev)) fail("refresh update");
        }
        first = 0;
        if (!match || (seen |= 1u << i) != (1u << N) - 1) continue;
        seen = 0;
        if (phase == 0) key(ctx, KEY_A);
        else if (phase == 1 && session != RESUME) key(ctx, KEY_B);
        else if (phase == 2 && session == INITIAL) {
            /* Leave C down at disconnect. Its synthesized release changes the
             * client's image while there is no consumer to present it. */
            struct InputEvent ev = { .type = INPUT_TYPE_KEY, .key = { .keycode = KEY_C, .action = INPUT_ACTION_DOWN } };
            if (push_input_event(ctx, &ev)) fail("held C");
        } else break;
        ++phase;
    }
    printf("PASS %dx%d @ %u mHz: client pixels verified on all three slots\n", width, height, refresh);
    disconnect(ctx);
    return 0;
}
