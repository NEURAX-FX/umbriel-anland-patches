/* Private Wayland endpoint for soft-keyboard-consumer. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "text-input-unstable-v3-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct wl_surface *surface;
static struct wl_buffer *buffer;
static struct zwp_text_input_manager_v3 *manager;
static struct xkb_context *ctx;
static struct xkb_state *state;
static char *baseline;
static size_t baseline_len;
static bool regular, native, focused, enabled, pending, delivered, armed;
static uint32_t commits, down_key;
static bool down;
static unsigned symbols, releases;
static const uint32_t expected[] = {0x4e2d, 0x6587, 0x1f642};

static void fail(const char *why) {
    fprintf(stderr, "soft-keyboard-client: %s\n", why);
    exit(1);
}
static void sync_display(void) {
    if (wl_display_roundtrip(display) < 0) fail("roundtrip failed");
}
static void dispatch(void) {
    if (wl_display_dispatch(display) < 0) fail("display disconnected");
}
static void mark(const char *name) {
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) { perror(name); exit(1); }
    close(fd);
}
static void keymap(void *d, struct wl_keyboard *k, uint32_t format, int fd, uint32_t len) {
    (void)d; (void)k;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !len) fail("invalid keymap format");
    char *map = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED || map[len-1] != '\0') fail("invalid keymap data");
    struct xkb_keymap *km = xkb_keymap_new_from_string(ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, 0);
    if (!km) fail("cannot parse keyboard keymap");
    xkb_state_unref(state);
    state = xkb_state_new(km);
    xkb_keymap_unref(km);
    if (!state) fail("cannot create keyboard state");
    if (!baseline) {
        baseline = map;
        baseline_len = len;
        regular = true;
    } else {
        regular = len == baseline_len && memcmp(map, baseline, len) == 0;
        munmap(map, len);
    }
}
static void enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {
    (void)d; (void)k; (void)serial;
    if (s != surface || keys->size) fail("unexpected focus or held keys");
    focused = true;
}
static void leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    (void)d; (void)k; (void)serial; (void)s;
    if (down) fail("lost focus during keystroke");
    focused = false;
}
static void key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code, uint32_t action) {
    (void)d; (void)k; (void)serial; (void)time;
    if (!armed || !focused || !state) fail("unexpected keyboard delivery");
    static bool ordinary;
    if (action == WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (down) fail("unexpected additional press");
        down = true;
        down_key = code;
        ordinary = false;
        xkb_keysym_t sym = xkb_state_key_get_one_sym(state, code + 8);
        if (!native && symbols < sizeof(expected)/sizeof(expected[0])) {
            if (xkb_keysym_to_utf32(sym) != expected[symbols]) fail("incorrect fallback keysym");
            ++symbols;
            return;
        }
        if ((native && (!delivered || !enabled)) || code != KEY_A || !regular || sym != XKB_KEY_a)
            fail("expected ordinary a under original keymap");
        ordinary = true;
    } else {
        if (action != WL_KEYBOARD_KEY_STATE_RELEASED || !down || code != down_key) fail("unmatched release");
        down = false;
        if (ordinary) {
            if (!regular) fail("ordinary key released under temporary keymap");
            ++releases;
            armed = false;
        }
    }
}
static void modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
    (void)d; (void)k; (void)serial;
    if (!state) fail("modifiers before keymap");
    xkb_state_update_mask(state, dep, lat, lock, 0, 0, group);
}
static const struct wl_keyboard_listener kb_listener = {
    .keymap=keymap, .enter=enter, .leave=leave, .key=key, .modifiers=modifiers
};
static void caps(void *d, struct wl_seat *s, uint32_t c) {
    (void)d;
    if ((c & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &kb_listener, NULL);
    } else if (!(c & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) {
        if (down) fail("keyboard removed during keystroke");
        wl_keyboard_destroy(keyboard);
        keyboard = NULL;
        focused = false;
    }
}
static const struct wl_seat_listener seat_listener = {.capabilities=caps};
static void text_enter(void *d, struct zwp_text_input_v3 *t, struct wl_surface *s) {
    (void)d;
    if (s != surface) fail("unexpected text focus");
    zwp_text_input_v3_enable(t);
    zwp_text_input_v3_commit(t);
    ++commits;
    enabled = true;
}
static void text_leave(void *d, struct zwp_text_input_v3 *t, struct wl_surface *s) {
    (void)d; (void)t; (void)s;
    if (pending) fail("lost unfinished commit");
    enabled = false;
}
static void committed(void *d, struct zwp_text_input_v3 *t, const char *text) {
    (void)d; (void)t;
    if (!armed || !focused || !enabled || pending || delivered || !text || strcmp(text,"中文🙂"))
        fail("unexpected commit_string");
    pending = true;
}
static void text_done(void *d, struct zwp_text_input_v3 *t, uint32_t serial) {
    (void)d; (void)t;
    if (pending) {
        if (!enabled || serial != commits) fail("wrong commit serial");
        delivered = true;
        pending = false;
    }
}
static void preedit(void *d, struct zwp_text_input_v3 *t, const char *s, int32_t a, int32_t b) {
    (void)d; (void)t; (void)a; (void)b;
    if (pending || (s && *s)) fail("unexpected preedit");
}
static void deletion(void *d, struct zwp_text_input_v3 *t, uint32_t a, uint32_t b) {
    (void)d; (void)t; (void)a; (void)b; fail("unexpected deletion");
}
static const struct zwp_text_input_v3_listener text_listener = {
    .enter=text_enter, .leave=text_leave, .preedit_string=preedit,
    .commit_string=committed, .delete_surrounding_text=deletion, .done=text_done
};
static void global(void *d, struct wl_registry *r, uint32_t id, const char *name, uint32_t version) {
    (void)d; (void)version;
#define BIND(obj, type) if (!obj && !strcmp(name, type##_interface.name)) obj = wl_registry_bind(r,id,&type##_interface,1)
    BIND(compositor, wl_compositor);
    BIND(shm, wl_shm);
    BIND(wm, xdg_wm_base);
    BIND(seat, wl_seat);
    if (native) { BIND(manager, zwp_text_input_manager_v3); }
#undef BIND
}
static void removed(void *d, struct wl_registry *r, uint32_t id) { (void)d; (void)r; (void)id; }
static void ping(void *d, struct xdg_wm_base *w, uint32_t serial) { (void)d; xdg_wm_base_pong(w,serial); }
static void configured(void *d, struct xdg_surface *s, uint32_t serial) {
    (void)d;
    xdg_surface_ack_configure(s,serial);
    wl_surface_attach(surface,buffer,0,0);
    wl_surface_damage(surface,0,0,64,64);
    wl_surface_commit(surface);
}
static void size(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    (void)d; (void)t; (void)w; (void)h; (void)states;
}
static void closed(void *d, struct xdg_toplevel *t) { (void)d; (void)t; fail("surface closed"); }
static void await_focus(void) {
    do {
        while (!focused || !regular || (native && !enabled)) dispatch();
        /* In particular, flush the enable + commit issued by text_enter. */
        sync_display();
    } while (!focused || !regular || (native && !enabled));
}
int main(int argc, char **argv) {
    if (argc != 3 || (strcmp(argv[1],"native") && strcmp(argv[1],"fallback")))
        fail("usage: soft-keyboard-client native|fallback SYNC_DIR");
    native = !strcmp(argv[1],"native");
    if (chdir(argv[2]) < 0) { perror(argv[2]); return 1; }
    alarm(45);
    ctx = xkb_context_new(0);
    display = wl_display_connect(NULL);
    if (!ctx || !display) fail("cannot initialize client");
    struct wl_registry *registry = wl_display_get_registry(display);
    const struct wl_registry_listener rl = {global,removed};
    wl_registry_add_listener(registry,&rl,NULL);
    sync_display();
    if (!compositor || !seat || !shm || !wm || (native && !manager)) fail("missing globals");
    const struct xdg_wm_base_listener wl = {.ping=ping};
    xdg_wm_base_add_listener(wm,&wl,NULL);
    wl_seat_add_listener(seat,&seat_listener,NULL);
    if (native) {
        struct zwp_text_input_v3 *t = zwp_text_input_manager_v3_get_text_input(manager,seat);
        zwp_text_input_v3_add_listener(t,&text_listener,NULL);
    }
    int fd = memfd_create("soft-keyboard-client", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd,64*64*4) < 0) fail("cannot allocate surface buffer");
    struct wl_shm_pool *pool = wl_shm_create_pool(shm,fd,64*64*4);
    buffer = wl_shm_pool_create_buffer(pool,0,64,64,64*4,WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    surface = wl_compositor_create_surface(compositor);
    struct xdg_surface *s = xdg_wm_base_get_xdg_surface(wm,surface);
    const struct xdg_surface_listener sl = {.configure=configured};
    xdg_surface_add_listener(s,&sl,NULL);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(s);
    const struct xdg_toplevel_listener tl = {.configure=size,.close=closed};
    xdg_toplevel_add_listener(top,&tl,NULL);
    xdg_toplevel_set_title(top,"Soft keyboard probe");
    wl_surface_commit(surface);
    await_focus();
    armed = true;
    mark("ready");
    while (!releases) dispatch();
    sync_display();
    mark("first-a");
    while (access("reconnected",F_OK) < 0) {
        if (errno != ENOENT) fail("cannot check reconnect marker");
        sync_display();
        usleep(10000);
    }
    sync_display();
    await_focus();
    armed = true;
    mark("resumed");
    while (releases < 2) dispatch();
    sync_display();
    mark("done");
    wl_display_disconnect(display);
    return 0;
}
