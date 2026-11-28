/* One fullscreen client across all consumer lifetimes; each key changes its pixels. */
#define _GNU_SOURCE
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include <linux/input-event-codes.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int width = 472, height = 320;
static uint32_t output_id;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct wl_surface *surface;
static struct wl_buffer *images[4];
static int configured, phase, pressed, released, done;
static void draw(void) {
    wl_surface_attach(surface, images[phase], 0, 0);
    wl_surface_damage(surface, 0, 0, width, height);
    wl_surface_commit(surface);
}
static void make_images(void) {
    const uint32_t rgb[] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00 };
    int bytes = 4 * width * height;
    int fd = memfd_create("anland-smoke", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 4 * bytes)) { perror("shm file"); exit(1); }
    uint32_t *p = mmap(NULL, 4 * bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 4 * bytes);
    for (int i = 0; i < 4; ++i) {
        if (images[i]) wl_buffer_destroy(images[i]);
        for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
            int q = 2 * (y >= height / 2) + (x >= width / 2);
            p[i * width * height + y * width + x] = rgb[(q + i) % 4];
        }
        images[i] = wl_shm_pool_create_buffer(pool, i * bytes, width, height, 4 * width, WL_SHM_FORMAT_XRGB8888);
    }
    wl_shm_pool_destroy(pool); munmap(p, 4 * bytes); close(fd);
}
static void configure(void *d, struct xdg_surface *s, uint32_t serial) {
    (void)d; xdg_surface_ack_configure(s, serial); configured = 1; draw();
}
static void size(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    (void)d; (void)t; (void)states;
    if (!w || !h || (w == width && h == height)) return;
    if (w != 320 || h != 472) { fprintf(stderr, "unexpected fullscreen size %dx%d\n", w,h); exit(1); }
    width = w; height = h; make_images();
}
static void closed(void *d, struct xdg_toplevel *t) { (void)d; (void)t; exit(1); }
static void ping(void *d, struct xdg_wm_base *w, uint32_t n) { (void)d; xdg_wm_base_pong(w,n); }
static void map(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t len) {
    (void)d; (void)k; (void)fmt; (void)len; close(fd);
}
static void enter(void *d, struct wl_keyboard *k, uint32_t n, struct wl_surface *s, struct wl_array *keys) {
    (void)d; (void)k; (void)n; (void)s; (void)keys;
}
static void leave(void *d, struct wl_keyboard *k, uint32_t n, struct wl_surface *s) {
    (void)d; (void)k; (void)n; (void)s; pressed = 0;
}
static void mods(void *d, struct wl_keyboard *k, uint32_t n, uint32_t a, uint32_t b, uint32_t c, uint32_t g) {
    (void)d; (void)k; (void)n; (void)a; (void)b; (void)c; (void)g;
}
static void key(void *d, struct wl_keyboard *k, uint32_t n, uint32_t time, uint32_t code, uint32_t state) {
    (void)d; (void)k; (void)n; (void)time;
    if (!configured || done) return;
    if (code == KEY_C) {
        if (phase == 2 && state == WL_KEYBOARD_KEY_STATE_PRESSED) { phase = 3; draw(); }
        else if (phase == 3 && state == WL_KEYBOARD_KEY_STATE_RELEASED) {
            phase = 0; released = 1; draw(); puts("held key released during disconnect");
        }
        return;
    }
    if (code != (phase == 0 ? KEY_A : KEY_B)) return;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) { pressed = 1; return; }
    if (!pressed) return;
    pressed = 0;
    if (!phase) { puts("KEY_A tap received"); phase = 1; draw(); }
    else if (phase == 1) { puts("KEY_B acknowledgement received"); phase = 2; draw(); done = released; }
}
static const struct wl_keyboard_listener kl = { .keymap=map,.enter=enter,.leave=leave,.key=key,.modifiers=mods };
static void caps(void *d, struct wl_seat *s, uint32_t c) {
    (void)d;
    if ((c & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s); wl_keyboard_add_listener(keyboard,&kl,NULL);
    } else if (!(c & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) {
        wl_keyboard_destroy(keyboard); keyboard = NULL; pressed = 0;
    }
}
static const struct wl_seat_listener sl = { .capabilities=caps };
static const struct xdg_wm_base_listener wm_l = { .ping=ping };
static void global(void *d, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version) {
    (void)d; (void)version;
    if (!strcmp(iface,"wl_output")) {
        if (output_id) { fputs("replacement wl_output advertised\n", stderr); exit(1); }
        output_id = id;
    }
    if (!strcmp(iface,"wl_compositor")) compositor = wl_registry_bind(r,id,&wl_compositor_interface,1);
    if (!strcmp(iface,"wl_shm")) shm = wl_registry_bind(r,id,&wl_shm_interface,1);
    if (!strcmp(iface,"xdg_wm_base")) {
        wm = wl_registry_bind(r,id,&xdg_wm_base_interface,1); xdg_wm_base_add_listener(wm,&wm_l,NULL);
    }
    if (!seat && !strcmp(iface,"wl_seat")) {
        seat = wl_registry_bind(r,id,&wl_seat_interface,1); wl_seat_add_listener(seat,&sl,NULL);
    }
}
static void removed(void *d, struct wl_registry *r, uint32_t id) {
    (void)d; (void)r;
    if (id == output_id && !done) { fputs("wl_output removed during suspend\n", stderr); exit(1); }
}
static unsigned frame_callbacks;
static int requesting_frames;
static void request_frame_only(void);
static void frame_done(void *data, struct wl_callback *cb, uint32_t msec) {
    (void)data; (void)msec;
    wl_callback_destroy(cb);
    if (++frame_callbacks == 3) puts("received three callback-only frames");
    request_frame_only();
}
static void request_frame_only(void) {
    static const struct wl_callback_listener listener = { .done = frame_done };
    wl_callback_add_listener(wl_surface_frame(surface), &listener, NULL);
    wl_surface_commit(surface); /* No attach or damage. */
}
int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] != '/') { fprintf(stderr,"usage: pattern /absolute/private/wayland.sock\n"); return 2; }
    unsetenv("WAYLAND_SOCKET"); /* never use an inherited connection */
    signal(SIGALRM,SIG_DFL); alarm(45); setvbuf(stdout,NULL,_IOLBF,0);
    struct wl_display *disp = wl_display_connect(argv[1]);
    if (!disp) { perror("wl_display_connect"); return 1; }
    struct wl_registry *r = wl_display_get_registry(disp);
    const struct wl_registry_listener rl = { global,removed };
    wl_registry_add_listener(r,&rl,NULL);
    if (wl_display_roundtrip(disp) < 0 || !wm || !compositor || !seat || !shm || !output_id) {
        fprintf(stderr,"missing Wayland globals or disconnected\n"); return 1;
    }
    make_images(); surface = wl_compositor_create_surface(compositor);
    struct xdg_surface *s = xdg_wm_base_get_xdg_surface(wm,surface);
    const struct xdg_surface_listener xs = { .configure=configure };
    xdg_surface_add_listener(s,&xs,NULL);
    struct xdg_toplevel *t = xdg_surface_get_toplevel(s);
    const struct xdg_toplevel_listener tl = { .configure=size,.close=closed };
    xdg_toplevel_add_listener(t,&tl,NULL); xdg_toplevel_set_title(t,"Anland smoke");
    xdg_toplevel_set_fullscreen(t,NULL); wl_surface_commit(surface);
    const char *ack = getenv("ANLAND_TEST_KEY_ACK");
    while (!done) {
        if (wl_display_dispatch(disp) < 0) { perror("Wayland dispatch"); return 1; }
        if (ack && configured && !requesting_frames) {
            request_frame_only();
            requesting_frames = 1;
        }
        if (ack && phase == 1) {
            /* The compositor has processed draw()'s commit before the next slot. */
            if (wl_display_roundtrip(disp) < 0) { perror("commit roundtrip"); return 1; }
            int fd = open(ack, O_WRONLY | O_CLOEXEC);
            if (fd < 0 || write(fd, "A", 1) != 1) { perror("commit ACK"); return 1; }
            close(fd); ack = NULL;
        }
    }
    printf("same wl_output global %u; fullscreen client survived both reconnects\n", output_id);
    /* Keep the surface mapped until the consumer sees our acknowledgement. */
    for (;;) if (wl_display_dispatch(disp) < 0) break;
    wl_display_disconnect(disp); return 0;
}
