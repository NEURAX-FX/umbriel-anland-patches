/* Private legacy Anland consumer. The Wayland peer owns all delivery assertions. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <unistd.h>
#include "libdisplay_consumer/display_consumer.h"

static void fail(const char *what) { perror(what); exit(1); }

static void frame(display_ctx *ctx) {
    while (select_dmabuf(ctx, 0) < 0) {
        if (errno != EAGAIN) fail("select_dmabuf");
        usleep(16000);
    }
    int fd = refresh_done(ctx, 3000);
    if (fd < -1) { fprintf(stderr, "frame completion: %d\n", fd); exit(1); }
    if (fd >= 0) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 3000) != 1 || p.revents != POLLIN) {
            fputs("invalid or stalled frame fence\n", stderr); exit(1);
        }
        close(fd);
    }
    if (release_dmabuf(ctx)) fail("release_dmabuf");
}

static display_ctx *attach(const char *socket) {
    struct buf_info layout = { .width = 472, .height = 320, .stride = 1920, .format = 1 };
    struct dma_heap_allocation_data alloc = { .len = layout.height * layout.stride,
                                              .fd_flags = O_RDWR | O_CLOEXEC };
    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap < 0 || ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc)) fail("system DMA heap");
    close(heap);
    int fd = alloc.fd;
    display_ctx *ctx;
    if (connect_to_deamon(&ctx, socket) ||
        set_screen_info(ctx, layout.width, layout.height, layout.format, 60000) ||
        push_dmabufs(ctx, &fd, &layout, 1)) fail("Anland attach");
    close(fd);
    frame(ctx); /* input APIs can silently skip events before FDS_READY */
    return ctx;
}

static void await_marker(display_ctx *ctx, int dir, const char *name) {
    fprintf(stderr, "waiting for %s\n", name);
    while (faccessat(dir, name, F_OK, 0)) {
        if (errno != ENOENT) fail(name);
        frame(ctx);
        usleep(16000);
    }
}

static void ordinary_a(display_ctx *ctx) {
    struct InputEvent key = { .type = INPUT_TYPE_KEY,
                              .key = { .keycode = KEY_A, .action = INPUT_ACTION_DOWN } };
    if (push_input_event(ctx, &key)) fail("A down");
    key.key.action = INPUT_ACTION_UP;
    if (push_input_event(ctx, &key)) fail("A up");
}

int main(int argc, char **argv) {
    if (argc != 3 || (strcmp(argv[1], "native") && strcmp(argv[1], "fallback"))) {
        fprintf(stderr, "usage: %s native|fallback SYNC_DIR\n", argv[0]); return 2;
    }
    const char *socket = getenv("ANLAND_SOCKET");
    if (!socket || *socket != '/' || strlen(socket) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fputs("set ANLAND_SOCKET to the private absolute socket path\n", stderr); return 2;
    }
    alarm(45);
    int dir = open(argv[2], O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dir < 0) fail("sync directory");
    display_ctx *ctx = attach(socket);
    await_marker(ctx, dir, "ready");
    char text[] = "中文🙂";
    struct InputEvent ev = { .type = INPUT_TYPE_TEXT_INPUT, .text_input.size = sizeof(text) - 1 };
    /* A valid prefix of an invalid record must not be delivered, and the
     * next complete event must still be decoded at the correct boundary. */
    char invalid[] = {'x', (char)0xc0, (char)0xaf};
    char nul[] = {'x', '\0', 'y'};
    ev.text_input.size = sizeof(invalid);
    if (push_input_event_with_length(ctx, &ev, invalid, sizeof(invalid))) fail("invalid UTF-8 fixture");
    ev.text_input.size = sizeof(nul);
    if (push_input_event_with_length(ctx, &ev, nul, sizeof(nul))) fail("embedded NUL fixture");
    ev.text_input.size = sizeof(text) - 1;
    if (push_input_event_with_length(ctx, &ev, text, sizeof(text) - 1)) fail("text input");
    ordinary_a(ctx);
    await_marker(ctx, dir, "first-a");

    /* The extension is intentionally unfinished. Wait for the producer to
     * consume the prefix, so disconnect cannot simply discard queued input. */
    char prefix[] = "LEAK";
    ev.text_input.size = 8;
    if (push_input_event_with_length(ctx, &ev, prefix, sizeof(prefix) - 1)) fail("partial input");
    int queued;
    do {
        if (ioctl(get_data_fd(ctx), TIOCOUTQ, &queued)) fail("partial input queue");
        if (queued) { frame(ctx); usleep(16000); }
    } while (queued);
    disconnect(ctx);

    ctx = attach(socket);
    int marker = openat(dir, "reconnected", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (marker < 0) fail("reconnected");
    close(marker);
    await_marker(ctx, dir, "resumed");
    ordinary_a(ctx);
    await_marker(ctx, dir, "done");
    disconnect(ctx);
    close(dir);
    return 0;
}
