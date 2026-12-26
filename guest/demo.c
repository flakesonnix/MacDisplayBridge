#define _GNU_SOURCE

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"

enum {
    DEFAULT_WIDTH = 720,
    DEFAULT_HEIGHT = 480,
    MAX_DIMENSION = 8192,
    BUFFER_COUNT = 2,
    COLOR_COUNT = 7,
    PIXEL_BYTES = 4,
};

static const uint32_t colors[COLOR_COUNT] = {
    0xff5277, 0xffa354, 0xffdf6c, 0x5be7a9, 0x5ae8fa, 0x698cff, 0xc98dff,
};

struct buffer {
    struct wl_buffer *object;
    uint8_t *pixels;
    size_t size;
    int width;
    int height;
    bool busy;
};

struct demo {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    uint32_t seat_name;
    struct buffer buffers[BUFFER_COUNT];
    int width;
    int height;
    int pending_width;
    int pending_height;
    int pointer_x;
    int pointer_y;
    int click_x;
    int click_y;
    uint32_t key;
    unsigned phase;
    bool pointer_inside;
    bool clicked;
    bool has_key;
    bool configured;
    bool dirty;
    bool running;
};

static void buffer_release(void *data, struct wl_buffer *object)
{
    struct buffer *buffer = data;
    (void)object;
    buffer->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static void destroy_buffer(struct buffer *buffer)
{
    if (!buffer->object)
        return;

    wl_buffer_destroy(buffer->object);
    munmap(buffer->pixels, buffer->size);
    *buffer = (struct buffer){0};
}

static bool create_buffer(struct demo *demo, struct buffer *buffer)
{
    int stride = demo->width * PIXEL_BYTES;
    int size = stride * demo->height;
    int fd = memfd_create("macdisplay-demo", MFD_CLOEXEC);
    if (fd < 0) {
        perror("macdisplay-demo: memfd_create");
        return false;
    }
    if (ftruncate(fd, size) < 0) {
        perror("macdisplay-demo: ftruncate");
        close(fd);
        return false;
    }

    void *pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
                        MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        perror("macdisplay-demo: mmap");
        close(fd);
        return false;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(demo->shm, fd, size);
    close(fd);
    struct wl_buffer *object = NULL;
    if (pool) {
        object = wl_shm_pool_create_buffer(pool, 0, demo->width, demo->height,
                                           stride, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
    }
    if (!object) {
        fprintf(stderr, "macdisplay-demo: could not create wl_shm buffer\n");
        munmap(pixels, (size_t)size);
        return false;
    }

    *buffer = (struct buffer){
        .object = object,
        .pixels = pixels,
        .size = (size_t)size,
        .width = demo->width,
        .height = demo->height,
    };
    wl_buffer_add_listener(object, &buffer_listener, buffer);
    return true;
}

static void draw_pattern(const struct demo *demo, struct buffer *buffer)
{
    int w = buffer->width;
    int h = buffer->height;
    int header = h / 9;
    int footer = h - h / 10;
    int radius = (w < h ? w : h) * 3 / 10;
    int outer = radius * radius;
    int inner = (radius - 2) * (radius - 2);
    int middle = radius * 2 / 3;
    int middle_outer = middle * middle;
    int middle_inner = (middle - 2) * (middle - 2);
    int key_x = (int)((demo->key * 37u) % (uint32_t)w);
    uint32_t accent = colors[(demo->phase + 4) % COLOR_COUNT];

    for (int y = 0; y < h; ++y) {
        uint8_t *pixel = buffer->pixels + (size_t)y * (size_t)w * PIXEL_BYTES;
        int dy = y - h / 2;
        int click_dy = y - demo->click_y;

        for (int x = 0; x < w; ++x, pixel += PIXEL_BYTES) {
            uint32_t color;
            if (y < header) {
                color = colors[((unsigned)(x * COLOR_COUNT / w)
                                + demo->phase) % COLOR_COUNT];
            } else if (y >= footer) {
                int gray = x * 255 / (w > 1 ? w - 1 : 1);
                if (y >= (footer + h) / 2)
                    gray = (x * 12 / w) * 255 / 11;
                color = (uint32_t)gray * 0x010101u;
                if (demo->has_key && abs(x - key_x) < 4)
                    color = accent;
            } else {
                int dx = x - w / 2;
                int distance = dx * dx + dy * dy;
                color = 0x101a2cu + (uint32_t)(x * 12 / w) * 0x010100u
                                  + (uint32_t)(y * 22 / h);
                if (x % 24 == 0 || y % 24 == 0)
                    color = 0x293b51;
                if (x % 96 == 0 || y % 96 == 0)
                    color = 0x3e546b;
                if (distance <= outer && (dx == 0 || dy == 0))
                    color = 0x91a7bd;
                if (distance <= middle_outer && distance >= middle_inner)
                    color = 0x678098;
                if ((distance <= outer && distance >= inner) || distance <= 9)
                    color = accent;
            }

            int click_dx = x - demo->click_x;
            if (demo->clicked && abs(click_dx) <= 15 && abs(click_dy) <= 15) {
                int distance = click_dx * click_dx + click_dy * click_dy;
                if ((distance >= 100 && distance <= 196)
                    || (click_dx == 0 && abs(click_dy) <= 5)
                    || (click_dy == 0 && abs(click_dx) <= 5))
                    color = 0xfff2d0;
            }
            /* wl_shm XRGB8888 is little-endian. */
            pixel[0] = (uint8_t)color;
            pixel[1] = (uint8_t)(color >> 8);
            pixel[2] = (uint8_t)(color >> 16);
            pixel[3] = 0xff;
        }
    }
}

static bool redraw(struct demo *demo)
{
    struct buffer *available = NULL;

    for (size_t i = 0; i < BUFFER_COUNT; ++i) {
        struct buffer *buffer = &demo->buffers[i];
        if (buffer->busy)
            continue;
        if (buffer->width == demo->width && buffer->height == demo->height) {
            available = buffer;
            break;
        }
        if (!available)
            available = buffer;
    }

    /* A release event will make it possible to draw the pending update. */
    if (!available)
        return true;

    if (available->width != demo->width || available->height != demo->height) {
        destroy_buffer(available);
        if (!create_buffer(demo, available))
            return false;
    }

    draw_pattern(demo, available);
    wl_surface_attach(demo->surface, available->object, 0, 0);
    wl_surface_damage(demo->surface, 0, 0, demo->width, demo->height);
    available->busy = true;
    wl_surface_commit(demo->surface);
    demo->dirty = false;
    return true;
}

static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    struct demo *demo = data;
    (void)pointer;
    (void)serial;
    demo->pointer_inside = surface == demo->surface;
    demo->pointer_x = wl_fixed_to_int(x);
    demo->pointer_y = wl_fixed_to_int(y);
}

static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface)
{
    struct demo *demo = data;
    (void)pointer;
    (void)serial;
    (void)surface;
    demo->pointer_inside = false;
}

static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
                           wl_fixed_t x, wl_fixed_t y)
{
    struct demo *demo = data;
    (void)pointer;
    (void)time;
    demo->pointer_x = wl_fixed_to_int(x);
    demo->pointer_y = wl_fixed_to_int(y);
}

static void pointer_button(void *data, struct wl_pointer *pointer,
                           uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    struct demo *demo = data;
    (void)pointer;
    (void)serial;
    (void)time;
    (void)button;
    if (demo->pointer_inside && state == WL_POINTER_BUTTON_STATE_PRESSED) {
        demo->click_x = demo->pointer_x;
        demo->click_y = demo->pointer_y;
        demo->phase = (demo->phase + 1) % COLOR_COUNT;
        demo->clicked = true;
        demo->dirty = true;
    }
}

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
                         uint32_t axis, wl_fixed_t value)
{
    (void)data;
    (void)pointer;
    (void)time;
    (void)axis;
    (void)value;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
};

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard,
                            uint32_t format, int32_t fd, uint32_t size)
{
    (void)data;
    (void)keyboard;
    (void)format;
    (void)size;
    close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)surface;
    (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard,
                           uint32_t serial, struct wl_surface *surface)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard,
                         uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state)
{
    struct demo *demo = data;
    (void)keyboard;
    (void)serial;
    (void)time;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        demo->key = key;
        demo->has_key = true;
        demo->dirty = true;
    }
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard,
                               uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)depressed;
    (void)latched;
    (void)locked;
    (void)group;
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard,
                                 int32_t rate, int32_t delay)
{
    (void)data;
    (void)keyboard;
    (void)rate;
    (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void drop_pointer(struct demo *demo)
{
    if (!demo->pointer)
        return;
    if (wl_pointer_get_version(demo->pointer) >= WL_POINTER_RELEASE_SINCE_VERSION)
        wl_pointer_release(demo->pointer);
    else
        wl_pointer_destroy(demo->pointer);
    demo->pointer = NULL;
    demo->pointer_inside = false;
}

static void drop_keyboard(struct demo *demo)
{
    if (!demo->keyboard)
        return;
    if (wl_keyboard_get_version(demo->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(demo->keyboard);
    else
        wl_keyboard_destroy(demo->keyboard);
    demo->keyboard = NULL;
}

static void drop_seat(struct demo *demo)
{
    drop_pointer(demo);
    drop_keyboard(demo);
    if (demo->seat) {
        wl_seat_destroy(demo->seat);
        demo->seat = NULL;
    }
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct demo *demo = data;
    if (caps & WL_SEAT_CAPABILITY_POINTER) {
        if (!demo->pointer) {
            demo->pointer = wl_seat_get_pointer(seat);
            if (demo->pointer)
                wl_pointer_add_listener(demo->pointer, &pointer_listener, demo);
        }
    } else {
        drop_pointer(demo);
    }

    if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
        if (!demo->keyboard) {
            demo->keyboard = wl_seat_get_keyboard(seat);
            if (demo->keyboard)
                wl_keyboard_add_listener(demo->keyboard, &keyboard_listener, demo);
        }
    } else {
        drop_keyboard(demo);
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void wm_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_listener = {
    .ping = wm_ping,
};

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface, uint32_t version)
{
    struct demo *demo = data;
    if (!demo->compositor && strcmp(interface, wl_compositor_interface.name) == 0) {
        demo->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    } else if (!demo->shm && strcmp(interface, wl_shm_interface.name) == 0) {
        demo->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (!demo->wm_base && strcmp(interface, xdg_wm_base_interface.name) == 0) {
        demo->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        if (demo->wm_base)
            xdg_wm_base_add_listener(demo->wm_base, &wm_listener, demo);
    } else if (!demo->seat && strcmp(interface, wl_seat_interface.name) == 0) {
        /* Pointer and keyboard release requests predate pointer frame events. */
        demo->seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                      version < 4 ? version : 4);
        if (demo->seat) {
            demo->seat_name = name;
            wl_seat_add_listener(demo->seat, &seat_listener, demo);
        }
    }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    struct demo *demo = data;
    (void)registry;
    if (demo->seat && name == demo->seat_name)
        drop_seat(demo);
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static void surface_configure(void *data, struct xdg_surface *surface,
                              uint32_t serial)
{
    struct demo *demo = data;
    xdg_surface_ack_configure(surface, serial);
    if (demo->pending_width > 0)
        demo->width = demo->pending_width;
    if (demo->pending_height > 0)
        demo->height = demo->pending_height;
    demo->pending_width = 0;
    demo->pending_height = 0;
    demo->configured = true;
    demo->dirty = true;
}

static const struct xdg_surface_listener surface_listener = {
    .configure = surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                               int32_t width, int32_t height,
                               struct wl_array *states)
{
    struct demo *demo = data;
    (void)toplevel;
    (void)states;
    demo->pending_width = width;
    demo->pending_height = height;
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
    struct demo *demo = data;
    (void)toplevel;
    demo->running = false;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

static bool create_window(struct demo *demo, const char *title)
{
    demo->surface = wl_compositor_create_surface(demo->compositor);
    if (!demo->surface)
        return false;
    demo->xdg_surface = xdg_wm_base_get_xdg_surface(demo->wm_base, demo->surface);
    if (!demo->xdg_surface)
        return false;
    xdg_surface_add_listener(demo->xdg_surface, &surface_listener, demo);
    demo->toplevel = xdg_surface_get_toplevel(demo->xdg_surface);
    if (!demo->toplevel)
        return false;
    xdg_toplevel_add_listener(demo->toplevel, &toplevel_listener, demo);
    xdg_toplevel_set_title(demo->toplevel, title);
    xdg_toplevel_set_app_id(demo->toplevel, "macdisplay-demo");
    wl_surface_commit(demo->surface);
    return true;
}

static void cleanup(struct demo *demo)
{
    drop_seat(demo);
    if (demo->toplevel)
        xdg_toplevel_destroy(demo->toplevel);
    if (demo->xdg_surface)
        xdg_surface_destroy(demo->xdg_surface);
    if (demo->surface)
        wl_surface_destroy(demo->surface);
    for (size_t i = 0; i < BUFFER_COUNT; ++i)
        destroy_buffer(&demo->buffers[i]);
    if (demo->wm_base)
        xdg_wm_base_destroy(demo->wm_base);
    if (demo->shm)
        wl_shm_destroy(demo->shm);
    if (demo->compositor)
        wl_compositor_destroy(demo->compositor);
    if (demo->registry)
        wl_registry_destroy(demo->registry);
    wl_display_disconnect(demo->display);
}

int main(int argc, char **argv)
{
    if (argc > 2) {
        fprintf(stderr, "Usage: %s [window-title]\n", argv[0]);
        return EXIT_FAILURE;
    }

    struct demo demo = {
        .width = DEFAULT_WIDTH,
        .height = DEFAULT_HEIGHT,
        .running = true,
    };
    demo.display = wl_display_connect(NULL);
    if (!demo.display) {
        perror("macdisplay-demo: connect to Wayland display");
        return EXIT_FAILURE;
    }

    int result = EXIT_FAILURE;
    demo.registry = wl_display_get_registry(demo.display);
    if (!demo.registry) {
        fprintf(stderr, "macdisplay-demo: could not get Wayland registry\n");
        goto done;
    }
    wl_registry_add_listener(demo.registry, &registry_listener, &demo);
    if (wl_display_roundtrip(demo.display) < 0) {
        perror("macdisplay-demo: get Wayland globals");
        goto done;
    }
    if (!demo.compositor || !demo.shm || !demo.wm_base) {
        fprintf(stderr, "macdisplay-demo: compositor must offer wl_compositor, wl_shm and xdg_wm_base\n");
        goto done;
    }
    if (!create_window(&demo, argc == 2 ? argv[1] : "MacDisplayBridge Demo")) {
        fprintf(stderr, "macdisplay-demo: could not create window\n");
        goto done;
    }

    while (demo.running) {
        if (demo.configured && demo.dirty) {
            if (demo.width > MAX_DIMENSION || demo.height > MAX_DIMENSION) {
                fprintf(stderr, "macdisplay-demo: unsupported window size %dx%d\n",
                        demo.width, demo.height);
                goto done;
            }
            if (!redraw(&demo))
                goto done;
        }
        if (wl_display_dispatch(demo.display) < 0) {
            perror("macdisplay-demo: dispatch Wayland event");
            goto done;
        }
    }
    result = EXIT_SUCCESS;

done:
    cleanup(&demo);
    return result;
}
