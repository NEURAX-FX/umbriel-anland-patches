/* Interactive client for background-effect.sh. Only READY and OK go to stdout. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "effect-scene.h"
#include "ext-background-effect-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

struct globals {
    struct wl_display *display;
    struct wl_registry *registry;
    uint32_t compositor, subcompositor, shm, wm, manager;
};
static struct globals main_conn;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_surface *parent, *child, *stamp;
static struct xdg_wm_base *wm;
static struct xdg_surface *parent_xdg;
static struct wl_surface *popup_surface;
static bool popup_configured;
static struct ext_background_effect_surface_v1 *effect;
static bool configured, has_blur;
static unsigned capability_events, last_capability_ack;

static void fail(const char *why) {
    fprintf(stderr, "effect-client: %s\n", why);
    exit(1);
}
static void roundtrip(struct wl_display *display) {
    if (wl_display_roundtrip(display) < 0) { perror("Wayland roundtrip"); exit(1); }
}
static void dispatch(void) {
    if (wl_display_dispatch(main_conn.display) < 0) { perror("Wayland dispatch"); exit(1); }
}

static void global(void *data, struct wl_registry *registry, uint32_t id,
        const char *name, uint32_t version) {
    (void)registry; (void)version;
    struct globals *g = data;
    if (!strcmp(name, wl_compositor_interface.name)) g->compositor = id;
    else if (!strcmp(name, wl_subcompositor_interface.name)) g->subcompositor = id;
    else if (!strcmp(name, wl_shm_interface.name)) g->shm = id;
    else if (!strcmp(name, xdg_wm_base_interface.name)) g->wm = id;
    else if (!strcmp(name, ext_background_effect_manager_v1_interface.name)) g->manager = id;
}
static void removed(void *data, struct wl_registry *registry, uint32_t id) {
    (void)registry;
    struct globals *g = data;
    if (id == g->manager) fail("background effect global withdrawn");
}
static const struct wl_registry_listener registry_listener = { global, removed };

static void connect_private(struct globals *g, const char *path) {
    g->display = wl_display_connect(path);
    if (!g->display) { perror("wl_display_connect"); exit(1); }
    g->registry = wl_display_get_registry(g->display);
    wl_registry_add_listener(g->registry, &registry_listener, g);
    roundtrip(g->display);
    if (!g->compositor || !g->manager) fail("missing compositor or background effect manager");
}
static struct ext_background_effect_manager_v1 *bind_manager(const struct globals *g) {
    return wl_registry_bind(g->registry, g->manager, &ext_background_effect_manager_v1_interface, 1);
}

static void capabilities(void *data, struct ext_background_effect_manager_v1 *manager, uint32_t caps) {
    (void)data; (void)manager;
    has_blur = (caps & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR) != 0;
    capability_events++;
}
static const struct ext_background_effect_manager_v1_listener observer_listener = { capabilities };
static void create_effect(void) {
    if (effect) fail("recreate with existing effect");
    struct ext_background_effect_manager_v1 *factory = bind_manager(&main_conn);
    effect = ext_background_effect_manager_v1_get_background_effect(factory, child);
    ext_background_effect_manager_v1_destroy(factory);
}

static void ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data; xdg_wm_base_pong(wm, serial);
}
static void configure(void *data, struct xdg_surface *surface, uint32_t serial) {
    (void)data;
    /* In particular, acknowledge reload-time configures without committing. */
    xdg_surface_ack_configure(surface, serial);
    configured = true;
}
static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
        int32_t w, int32_t h, struct wl_array *states) {
    (void)data; (void)toplevel;
    uint32_t *state;
    wl_array_for_each(state, states) {
        if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN &&
                ((w && w != EFFECT_WIDTH) || (h && h != EFFECT_HEIGHT))) {
            fprintf(stderr, "unexpected fullscreen size %dx%d\n", w, h);
            exit(1);
        }
    }
}
static void closed(void *data, struct xdg_toplevel *toplevel) {
    (void)data; (void)toplevel; fail("toplevel closed");
}
static const struct xdg_wm_base_listener wm_listener = { .ping = ping };
static const struct xdg_surface_listener surface_listener = { .configure = configure };
static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_configure, .close = closed };

/* Immutable, single-use SHM backing; never overwrite a buffer the compositor
 * could still be sampling (including repeated stamp commands). */
static void release(void *data, struct wl_buffer *buffer) {
    (void)data; wl_buffer_destroy(buffer);
}
static const struct wl_buffer_listener buffer_listener = { release };
static void attach_image(struct wl_surface *surface, int w, int h, uint32_t color) {
    int bytes = 4 * w * h;
    int fd = memfd_create("effect-probe", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, bytes) < 0) { perror("SHM backing"); exit(1); }
    /* A newly extended memfd is already zero (the transparent child). */
    if (surface == parent || surface == popup_surface || color) {
        uint32_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { perror("SHM mmap"); exit(1); }
        if (surface == parent) {
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++)
                p[y * w + x] = effect_pixel(x, y);
        } else if (surface == popup_surface) {
            /* Only the right half passes the rule's alpha mask. */
            for (int y = 0; y < h; y++) for (int x = w / 2; x < w; x++)
                p[y * w + x] = UINT32_C(0x02000000);
        } else {
            /* Only this tile differs between successive stamp buffers. */
            for (int y = STAMP_Y; y < STAMP_Y + STAMP_SIZE; y++)
                for (int x = STAMP_X; x < STAMP_X + STAMP_SIZE; x++) p[y * w + x] = color;
        }
        munmap(p, bytes);
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, bytes);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, 4 * w,
            surface == parent ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buffer, &buffer_listener, NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_surface_attach(surface, buffer, 0, 0);
    if (surface == stamp) wl_surface_damage(surface, STAMP_X, STAMP_Y, STAMP_SIZE, STAMP_SIZE);
    else wl_surface_damage(surface, 0, 0, w, h);
}
static void setup_scene(void) {
    struct globals *g = &main_conn;
    if (!g->subcompositor || !g->shm || !g->wm) fail("missing scene globals");
    compositor = wl_registry_bind(g->registry, g->compositor, &wl_compositor_interface, 1);
    struct wl_subcompositor *sub = wl_registry_bind(g->registry, g->subcompositor, &wl_subcompositor_interface, 1);
    shm = wl_registry_bind(g->registry, g->shm, &wl_shm_interface, 1);
    wm = wl_registry_bind(g->registry, g->wm, &xdg_wm_base_interface, 1);
    xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    /* This binding never creates an effect and stays bound across reloads. */
    struct ext_background_effect_manager_v1 *observer = bind_manager(g);
    ext_background_effect_manager_v1_add_listener(observer, &observer_listener, NULL);
    roundtrip(g->display);
    if (!capability_events || !has_blur) fail("missing initial blur capability on observer");
    last_capability_ack = capability_events;

    parent = wl_compositor_create_surface(compositor);
    parent_xdg = xdg_wm_base_get_xdg_surface(wm, parent);
    xdg_surface_add_listener(parent_xdg, &surface_listener, NULL);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(parent_xdg);
    xdg_toplevel_add_listener(top, &toplevel_listener, NULL);
    xdg_toplevel_set_title(top, "Anland background effect probe");
    xdg_toplevel_set_fullscreen(top, NULL);
    wl_surface_commit(parent); /* initial, bufferless xdg configure handshake */
    while (!configured) dispatch();

    child = wl_compositor_create_surface(compositor);
    struct wl_subsurface *target = wl_subcompositor_get_subsurface(sub, child, parent);
    wl_subsurface_set_position(target, CHILD_X, CHILD_Y);
    wl_subsurface_set_sync(target);
    stamp = wl_compositor_create_surface(compositor);
    struct wl_subsurface *marker = wl_subcompositor_get_subsurface(sub, stamp, parent);
    wl_subsurface_place_above(marker, child);
    wl_subsurface_set_desync(marker);
    create_effect();
    attach_image(child, CHILD_W, CHILD_H, 0);
    wl_surface_commit(child);
    attach_image(parent, EFFECT_WIDTH, EFFECT_HEIGHT, 0);
    wl_surface_commit(parent);
    roundtrip(g->display);
}

/* Fatal errors use distinct throwaway connections. Error codes are both zero:
 * require EPROTO and the precise interface AND object that raised the error. */
static void probe_error(const char *path, bool duplicate) {
    struct globals g = {0};
    connect_private(&g, path);
    struct wl_compositor *comp = wl_registry_bind(g.registry, g.compositor, &wl_compositor_interface, 1);
    struct wl_surface *s = wl_compositor_create_surface(comp);
    struct ext_background_effect_manager_v1 *m = bind_manager(&g);
    struct ext_background_effect_surface_v1 *e = ext_background_effect_manager_v1_get_background_effect(m, s);
    roundtrip(g.display);
    const struct wl_interface *expected;
    struct wl_proxy *offender;
    uint32_t code;
    struct ext_background_effect_surface_v1 *second = NULL;
    if (duplicate) {
        ext_background_effect_manager_v1_destroy(m);
        m = bind_manager(&g); /* uniqueness is per surface, not per factory binding */
        expected = &ext_background_effect_manager_v1_interface;
        offender = (struct wl_proxy *)m;
        code = EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS;
        second = ext_background_effect_manager_v1_get_background_effect(m, s);
    } else {
        expected = &ext_background_effect_surface_v1_interface;
        offender = (struct wl_proxy *)e;
        code = EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED;
        wl_surface_destroy(s);
        ext_background_effect_surface_v1_set_blur_region(e, NULL);
    }
    if (wl_display_roundtrip(g.display) >= 0 || wl_display_get_error(g.display) != EPROTO)
        fail("did not receive expected fatal protocol error");
    const struct wl_interface *actual = NULL;
    uint32_t id = 0;
    uint32_t got = wl_display_get_protocol_error(g.display, &actual, &id);
    if (got != code || !actual || strcmp(actual->name, expected->name) || id != wl_proxy_get_id(offender)) {
        fprintf(stderr, "expected %s@%u error %u, got %s@%u error %u\n", expected->name,
                wl_proxy_get_id(offender), code, actual ? actual->name : "?", id, got);
        exit(1);
    }
    /* Local cleanup only: the peer has closed this connection. */
    if (duplicate) {
        wl_proxy_destroy((struct wl_proxy *)second);
        wl_proxy_destroy((struct wl_proxy *)s);
    }
    wl_proxy_destroy((struct wl_proxy *)e);
    wl_proxy_destroy((struct wl_proxy *)m);
    wl_proxy_destroy((struct wl_proxy *)comp);
    wl_registry_destroy(g.registry);
    wl_display_disconnect(g.display);
}

static void set_region(void) {
    struct wl_region *region = wl_compositor_create_region(compositor);
    wl_region_add(region, EFFECT_FIRST_RECT);
    wl_region_subtract(region, EFFECT_HOLE_RECT);
    wl_region_add(region, EFFECT_SECOND_RECT);
    ext_background_effect_surface_v1_set_blur_region(effect, region);
    wl_region_add(region, 0, 0, CHILD_W, CHILD_H); /* a retained wl_region pointer would lose the hole */
    wl_region_destroy(region); /* request has copy semantics */
}
/* Unlike the synchronized child, an xdg_popup can carry both the parent's
 * blur_popups rule and its own client request, over the same checkerboard. */
static void popup_geometry(void *data, struct xdg_popup *popup, int32_t x, int32_t y,
        int32_t width, int32_t height) {
    (void)data; (void)popup;
    if (x != CHILD_X || y != CHILD_Y || width != CHILD_W || height != CHILD_H)
        fail("unexpected popup geometry");
}
static void popup_done(void *data, struct xdg_popup *popup) {
    (void)data; (void)popup; fail("popup dismissed");
}
static void popup_configure(void *data, struct xdg_surface *surface, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(surface, serial);
    popup_configured = true;
}
static void map_popup(void) {
    static const struct xdg_popup_listener listener = { .configure = popup_geometry, .popup_done = popup_done };
    static const struct xdg_surface_listener xdg_listener = { .configure = popup_configure };
    popup_surface = wl_compositor_create_surface(compositor);
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(wm, popup_surface);
    xdg_surface_add_listener(xdg, &xdg_listener, NULL);
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm);
    xdg_positioner_set_size(pos, CHILD_W, CHILD_H);
    xdg_positioner_set_anchor_rect(pos, CHILD_X, CHILD_Y, 1, 1);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    struct xdg_popup *popup = xdg_surface_get_popup(xdg, parent_xdg, pos);
    xdg_popup_add_listener(popup, &listener, NULL);
    xdg_positioner_destroy(pos);
    wl_surface_commit(popup_surface);
    while (!popup_configured) dispatch();
    attach_image(popup_surface, CHILD_W, CHILD_H, 0);
    wl_surface_commit(popup_surface);
}
static void request_popup_blur(void) {
    struct ext_background_effect_manager_v1 *factory = bind_manager(&main_conn);
    struct ext_background_effect_surface_v1 *popup_effect =
        ext_background_effect_manager_v1_get_background_effect(factory, popup_surface);
    ext_background_effect_manager_v1_destroy(factory);
    struct wl_region *top_half = wl_compositor_create_region(compositor);
    wl_region_add(top_half, 0, 0, CHILD_W, CHILD_H / 2);
    ext_background_effect_surface_v1_set_blur_region(popup_effect, top_half);
    wl_region_destroy(top_half);
    wl_surface_commit(popup_surface);
}
static void command(const char *line, const char *path) {
    if (!strcmp(line, "set") || !strcmp(line, "null") || !strcmp(line, "destroy")) {
        if (!effect) fail("command requires a live effect");
        if (!strcmp(line, "set")) set_region();
        else if (!strcmp(line, "null")) ext_background_effect_surface_v1_set_blur_region(effect, NULL);
        else { ext_background_effect_surface_v1_destroy(effect); effect = NULL; }
    } else if (!strcmp(line, "child")) wl_surface_commit(child);
    else if (!strcmp(line, "parent")) wl_surface_commit(parent);
    else if (!strcmp(line, "popup")) map_popup();
    else if (!strcmp(line, "popup-request")) request_popup_blur();
    else if (!strcmp(line, "popup-commit")) wl_surface_commit(popup_surface);
    else if (!strcmp(line, "recreate")) create_effect();
    else if (!strcmp(line, "disabled") || !strcmp(line, "enabled")) {
        bool want_blur = !strcmp(line, "enabled");
        /* It may already have arrived while we were waiting for stdin. */
        while (capability_events == last_capability_ack || has_blur != want_blur) dispatch();
        last_capability_ack = capability_events;
    } else if (!strncmp(line, "stamp ", 6)) {
        char *end;
        long n = strtol(line + 6, &end, 10);
        if (*end || n < 1 || n > 31) fail("invalid stamp (expected 1..31)");
        attach_image(stamp, EFFECT_WIDTH, EFFECT_HEIGHT, effect_stamp((unsigned)n));
        wl_surface_commit(stamp); /* must not latch any pending child/parent state */
    } else if (!strcmp(line, "errors")) {
        probe_error(path, true);
        probe_error(path, false);
    } else if (strcmp(line, "quit")) fail("unknown command");
}

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: effect-client /absolute/private/wayland.sock\n");
        return 2;
    }
    unsetenv("WAYLAND_SOCKET"); /* do not substitute an inherited connection */
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stdin, NULL, _IONBF, 0);
    connect_private(&main_conn, argv[1]);
    setup_scene();
    puts("READY");

    /* Remain responsive to pings and capability changes between commands. */
    struct pollfd fds[] = { { STDIN_FILENO, POLLIN, 0 }, { wl_display_get_fd(main_conn.display), POLLIN, 0 } };
    for (;;) {
        if (wl_display_dispatch_pending(main_conn.display) < 0) fail("display disconnected");
        fds[1].events = POLLIN;
        if (wl_display_flush(main_conn.display) < 0) {
            if (errno != EAGAIN) fail("display flush failed");
            fds[1].events |= POLLOUT;
        }
        int ret = poll(fds, 2, -1);
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0) { perror("poll"); return 1; }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) dispatch();
        if (!fds[0].revents) continue;
        char line[64];
        if (!fgets(line, sizeof(line), stdin)) fail("stdin closed before quit");
        char *nl = strchr(line, '\n');
        if (!nl) fail("expected newline-terminated command");
        *nl = 0;
        command(line, argv[1]);
        roundtrip(main_conn.display);
        puts("OK");
        if (!strcmp(line, "quit")) break;
    }
    wl_display_disconnect(main_conn.display);
    return 0;
}
