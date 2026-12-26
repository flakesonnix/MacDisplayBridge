#define _GNU_SOURCE

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-server-protocol.h"

enum {
    WINDOW_CREATE = 1, WINDOW_FRAME, WINDOW_TITLE, WINDOW_DESTROY,
    HOST_RESIZE = 101, HOST_CLOSE, HOST_MOTION, HOST_PRESS, HOST_RELEASE,
    HOST_LEAVE, HOST_FOCUS, HOST_KEY, HOST_SCROLL,
};

enum {
    HEADER_SIZE = 4 * sizeof(uint32_t),
    INITIAL_WIDTH = 640,
    INITIAL_HEIGHT = 480,
    MAX_DIMENSION = 4096,
    MAX_TITLE = 4096,
    MAX_QUEUED_BYTES = 160 * 1024 * 1024,
};

enum surface_role { ROLE_NONE, ROLE_TOPLEVEL, ROLE_CURSOR };

struct binding {
    struct wl_resource *resource;
    struct wl_list link;
};

struct packet {
    struct wl_list link;
    size_t size;
    size_t written;
    unsigned char data[];
};

struct configure {
    struct wl_list link;
    uint32_t serial;
};

struct rectangle {
    int32_t x, y, width, height;
};

struct server {
    struct wl_display *display;
    struct wl_event_loop *loop;
    struct wl_event_source *writer;
    struct wl_event_source *frame_timer;
    bool frame_timer_armed, stopped, failed;
    struct wl_list packets, surfaces, pointers, keyboards, outputs;
    size_t queued_bytes;
    uint32_t input[4];
    size_t input_size;
    uint32_t next_window_id;
    struct surface *pointer_focus, *keyboard_focus;
    wl_fixed_t pointer_x, pointer_y;
    bool pointer_outside;
    bool buttons[KEY_CNT];
    unsigned pressed_buttons;
    int keymap_fd;
    uint32_t keymap_size;
    struct xkb_state *keyboard_state;
    bool pressed[KEY_CNT];
};

struct surface {
    struct server *server;
    struct wl_list link;
    struct wl_resource *resource, *xdg, *toplevel, *wm_base;
    enum surface_role role;
    struct wl_list pending_callbacks, callbacks, configures;
    struct wl_resource *pending_buffer;
    struct wl_listener buffer_destroy;
    bool pending_attach, has_buffer, configured, sent_configure;
    int32_t scale, transform;
    struct rectangle geometry;
    int32_t origin_x, origin_y;
    uint32_t window_id;
    int32_t width, height;
    char *title;
};

static void stop_server(struct server *server, const char *reason)
{
    if (server->stopped)
        return;
    if (reason) {
        fprintf(stderr, "macdisplay-wayland: %s\n", reason);
        server->failed = true;
    }
    server->stopped = true;
    wl_display_terminate(server->display);
}

static void schedule_callbacks(struct server *server)
{
    if (!server->frame_timer_armed && !server->stopped &&
        wl_list_empty(&server->packets)) {
        wl_event_source_timer_update(server->frame_timer, 16);
        server->frame_timer_armed = true;
    }
}

static void free_packet(struct server *server, struct packet *packet)
{
    server->queued_bytes -= packet->size;
    wl_list_remove(&packet->link);
    free(packet);
}

static int write_packets(int fd, uint32_t mask, void *data)
{
    struct server *server = data;
    while (!server->stopped && !wl_list_empty(&server->packets)) {
        struct packet *packet = wl_container_of(server->packets.next, packet, link);
        ssize_t size = write(fd, packet->data + packet->written,
                             packet->size - packet->written);
        if (size > 0) {
            packet->written += (size_t)size;
            if (packet->written == packet->size)
                free_packet(server, packet);
            continue;
        }
        if (size < 0 && errno == EINTR)
            continue;
        if (size < 0 && errno == EAGAIN && !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
            if (!server->writer)
                server->writer = wl_event_loop_add_fd(server->loop, fd, WL_EVENT_WRITABLE,
                                                       write_packets, server);
            if (!server->writer)
                stop_server(server, "cannot watch stdout");
            return 0;
        }
        stop_server(server, "cannot write to the Mac connection");
    }
    if (server->writer) {
        wl_event_source_remove(server->writer);
        server->writer = NULL;
    }
    schedule_callbacks(server);
    return 0;
}

static struct packet *allocate_packet(struct server *server, size_t size)
{
    if (server->stopped)
        return NULL;
    if (size > MAX_QUEUED_BYTES - server->queued_bytes) {
        stop_server(server, "the Mac connection is not keeping up with window updates");
        return NULL;
    }
    struct packet *packet = malloc(sizeof(*packet) + size);
    if (!packet) {
        stop_server(server, "out of memory allocating a Mac window update");
        return NULL;
    }
    packet->size = size;
    packet->written = 0;
    return packet;
}

static void queue_packet(struct server *server, struct packet *packet)
{
    server->queued_bytes += packet->size;
    wl_list_insert(server->packets.prev, &packet->link);
    if (!server->writer)
        write_packets(STDOUT_FILENO, 0, server);
}

static struct packet *window_packet(struct server *server, uint32_t type, uint32_t id,
                                    uint32_t a, uint32_t b, size_t payload_size)
{
    uint32_t header[] = { htole32(type), htole32(id), htole32(a), htole32(b) };
    struct packet *packet = allocate_packet(server, sizeof(header) + payload_size);
    if (packet)
        memcpy(packet->data, header, sizeof(header));
    return packet;
}

static void send_window_message(struct surface *surface, uint32_t type, uint32_t a,
                                uint32_t b, const void *payload, size_t size)
{
    struct packet *packet = window_packet(surface->server, type, surface->window_id,
                                          a, b, size);
    if (!packet)
        return;
    if (size)
        memcpy(packet->data + HEADER_SIZE, payload, size);
    queue_packet(surface->server, packet);
}

static uint32_t now_ms(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint32_t)((uint64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000);
}

static struct surface *find_window(struct server *server, uint32_t id)
{
    struct surface *surface;
    if (id) {
        wl_list_for_each(surface, &server->surfaces, link)
            if (surface->window_id == id)
                return surface;
    }
    return NULL;
}

static void remove_binding(struct wl_resource *resource)
{
    struct binding *binding = wl_resource_get_user_data(resource);
    wl_list_remove(&binding->link);
    free(binding);
}

static struct wl_resource *make_binding(struct wl_client *client,
                                        const struct wl_interface *interface,
                                        uint32_t version, uint32_t id,
                                        const void *implementation, struct wl_list *list)
{
    struct binding *binding = calloc(1, sizeof(*binding));
    if (!binding) {
        wl_client_post_no_memory(client);
        return NULL;
    }
    struct wl_resource *resource = wl_resource_create(client, interface, version, id);
    if (!resource) {
        free(binding);
        wl_client_post_no_memory(client);
        return NULL;
    }
    binding->resource = resource;
    wl_resource_set_implementation(resource, implementation, binding, remove_binding);
    wl_list_insert(list, &binding->link);
    return resource;
}

static void destroy_request(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static bool same_client(const struct binding *binding, const struct surface *surface)
{
    return wl_resource_get_client(binding->resource) == wl_resource_get_client(surface->resource);
}

static void output_membership(struct surface *surface, bool entered)
{
    struct binding *output;
    wl_list_for_each(output, &surface->server->outputs, link) {
        if (!same_client(output, surface))
            continue;
        if (entered)
            wl_surface_send_enter(surface->resource, output->resource);
        else
            wl_surface_send_leave(surface->resource, output->resource);
    }
}

static const struct wl_output_interface output_implementation = {
    .release = destroy_request,
};

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct server *server = data;
    struct wl_resource *output = make_binding(client, &wl_output_interface, version, id,
                                              &output_implementation, &server->outputs);
    if (!output)
        return;
    wl_output_send_geometry(output, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "MacDisplayBridge", "Virtual display", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(output, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        1920, 1080, 60000);
    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(output, 1);
        wl_output_send_done(output);
    }
    struct surface *surface;
    wl_list_for_each(surface, &server->surfaces, link)
        if (surface->window_id && wl_resource_get_client(surface->resource) == client)
            wl_surface_send_enter(surface->resource, output);
}

static void clear_configures(struct surface *surface)
{
    struct configure *configure, *next;
    wl_list_for_each_safe(configure, next, &surface->configures, link) {
        wl_list_remove(&configure->link);
        free(configure);
    }
    surface->sent_configure = false;
    surface->configured = false;
}

static void send_configure(struct surface *surface)
{
    struct configure *configure = malloc(sizeof(*configure));
    if (!configure) {
        wl_resource_post_no_memory(surface->xdg);
        return;
    }
    configure->serial = wl_display_next_serial(surface->server->display);
    wl_list_insert(surface->configures.prev, &configure->link);
    uint32_t activated = XDG_TOPLEVEL_STATE_ACTIVATED;
    struct wl_array states = { 0 };
    if (surface->server->keyboard_focus == surface) {
        states.size = sizeof(activated);
        states.data = &activated;
    }
    xdg_toplevel_send_configure(surface->toplevel, surface->width, surface->height, &states);
    xdg_surface_send_configure(surface->xdg, configure->serial);
    surface->sent_configure = true;
}

static void bad_xdg_state(struct surface *surface, const char *reason)
{
    wl_resource_post_error(surface->wm_base, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                           "%s", reason);
}

static void send_title(struct surface *surface)
{
    size_t length = strnlen(surface->title, MAX_TITLE + 1);
    if (length > MAX_TITLE) {
        length = MAX_TITLE;
        while (((unsigned char)surface->title[length] & 0xc0) == 0x80)
            --length;
    }
    send_window_message(surface, WINDOW_TITLE, length, 0, surface->title, length);
}

static void pointer_frame(struct wl_resource *resource)
{
    if (wl_resource_get_version(resource) >= WL_POINTER_FRAME_SINCE_VERSION)
        wl_pointer_send_frame(resource);
}

static void pointer_leave(struct server *server)
{
    struct surface *surface = server->pointer_focus;
    if (!surface)
        return;
    server->pointer_focus = NULL;
    server->pointer_outside = false;
    server->pressed_buttons = 0;
    memset(server->buttons, 0, sizeof(server->buttons));
    uint32_t serial = wl_display_next_serial(server->display);
    struct binding *pointer;
    wl_list_for_each(pointer, &server->pointers, link) {
        if (!same_client(pointer, surface))
            continue;
        wl_pointer_send_leave(pointer->resource, serial, surface->resource);
        pointer_frame(pointer->resource);
    }
}

static void pointer_motion(struct surface *surface, uint32_t x, uint32_t y)
{
    struct server *server = surface->server;
    if (x > MAX_DIMENSION || y > MAX_DIMENSION)
        return;
    if (server->pressed_buttons && server->pointer_focus != surface) {
        server->pointer_outside = true;
        return;
    }
    bool entering = server->pointer_focus != surface;
    if (entering)
        pointer_leave(server);
    server->pointer_focus = surface;
    server->pointer_outside = false;
    server->pointer_x = wl_fixed_from_int((int32_t)x + surface->origin_x);
    server->pointer_y = wl_fixed_from_int((int32_t)y + surface->origin_y);
    uint32_t serial = entering ? wl_display_next_serial(server->display) : 0;
    uint32_t time = now_ms();
    struct binding *pointer;
    wl_list_for_each(pointer, &server->pointers, link) {
        if (!same_client(pointer, surface))
            continue;
        if (entering)
            wl_pointer_send_enter(pointer->resource, serial, surface->resource,
                                  server->pointer_x, server->pointer_y);
        else
            wl_pointer_send_motion(pointer->resource, time, server->pointer_x, server->pointer_y);
        pointer_frame(pointer->resource);
    }
}

static void pointer_button(struct surface *surface, uint32_t button, bool pressed)
{
    struct server *server = surface->server;
    if (server->pointer_focus != surface || button >= KEY_CNT ||
        server->buttons[button] == pressed)
        return;
    server->buttons[button] = pressed;
    if (pressed)
        ++server->pressed_buttons;
    else
        --server->pressed_buttons;
    uint32_t serial = wl_display_next_serial(server->display);
    uint32_t time = now_ms();
    struct binding *pointer;
    wl_list_for_each(pointer, &server->pointers, link) {
        if (!same_client(pointer, surface))
            continue;
        wl_pointer_send_button(pointer->resource, serial, time, button,
                               pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                       : WL_POINTER_BUTTON_STATE_RELEASED);
        pointer_frame(pointer->resource);
    }
    if (!server->pressed_buttons && server->pointer_outside)
        pointer_leave(server);
}

static void pointer_scroll(struct surface *surface, wl_fixed_t vertical, wl_fixed_t horizontal)
{
    struct server *server = surface->server;
    if (server->pointer_focus != surface || (!vertical && !horizontal))
        return;
    uint32_t time = now_ms();
    struct binding *pointer;
    wl_list_for_each(pointer, &server->pointers, link) {
        if (!same_client(pointer, surface))
            continue;
        if (vertical)
            wl_pointer_send_axis(pointer->resource, time, WL_POINTER_AXIS_VERTICAL_SCROLL, vertical);
        if (horizontal)
            wl_pointer_send_axis(pointer->resource, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, horizontal);
        pointer_frame(pointer->resource);
    }
}

static void send_modifiers(struct server *server, struct wl_resource *resource, uint32_t serial)
{
    struct xkb_state *state = server->keyboard_state;
    wl_keyboard_send_modifiers(resource, serial,
                               xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
                               xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED),
                               xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED),
                               xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE));
}

static void keyboard_enter(struct surface *surface, struct wl_resource *keyboard, uint32_t serial)
{
    struct server *server = surface->server;
    uint32_t pressed[KEY_CNT];
    struct wl_array keys = { .data = pressed };
    for (uint32_t key = 0; key < KEY_CNT; ++key) {
        if (server->pressed[key]) {
            pressed[keys.size / sizeof(*pressed)] = key;
            keys.size += sizeof(*pressed);
        }
    }
    wl_keyboard_send_enter(keyboard, serial, surface->resource, &keys);
    send_modifiers(server, keyboard, serial);
}

static void set_keyboard_focus(struct server *server, struct surface *surface)
{
    struct surface *old = server->keyboard_focus;
    if (old == surface)
        return;
    server->keyboard_focus = surface;
    uint32_t serial = wl_display_next_serial(server->display);
    struct binding *keyboard;
    if (old) {
        wl_list_for_each(keyboard, &server->keyboards, link)
            if (same_client(keyboard, old))
                wl_keyboard_send_leave(keyboard->resource, serial, old->resource);
        for (uint32_t key = 0; key < KEY_CNT; ++key) {
            if (server->pressed[key]) {
                xkb_state_update_key(server->keyboard_state, key + 8, XKB_KEY_UP);
                server->pressed[key] = false;
            }
        }
        if (old->window_id)
            send_configure(old);
    }
    if (surface) {
        wl_list_for_each(keyboard, &server->keyboards, link)
            if (same_client(keyboard, surface))
                keyboard_enter(surface, keyboard->resource, serial);
        send_configure(surface);
    }
}

static void keyboard_key(struct surface *surface, uint32_t key, bool pressed)
{
    struct server *server = surface->server;
    if (server->keyboard_focus != surface || key >= KEY_CNT || server->pressed[key] == pressed)
        return;
    server->pressed[key] = pressed;
    enum xkb_state_component changed =
        xkb_state_update_key(server->keyboard_state, key + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    uint32_t serial = wl_display_next_serial(server->display);
    uint32_t time = now_ms();
    struct binding *keyboard;
    wl_list_for_each(keyboard, &server->keyboards, link) {
        if (!same_client(keyboard, surface))
            continue;
        wl_keyboard_send_key(keyboard->resource, serial, time, key,
                             pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
        if (changed)
            send_modifiers(server, keyboard->resource, serial);
    }
}

static void set_cursor(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                       struct wl_resource *cursor, int32_t hotspot_x, int32_t hotspot_y)
{
    (void)client;
    (void)serial;
    (void)hotspot_x;
    (void)hotspot_y;
    if (!cursor)
        return;
    struct surface *surface = wl_resource_get_user_data(cursor);
    if (surface->xdg || (surface->role != ROLE_NONE && surface->role != ROLE_CURSOR)) {
        wl_resource_post_error(resource, WL_POINTER_ERROR_ROLE, "surface already has an xdg role");
        return;
    }
    surface->role = ROLE_CURSOR;
}

static const struct wl_pointer_interface pointer_implementation = {
    .set_cursor = set_cursor,
    .release = destroy_request,
};

static const struct wl_keyboard_interface keyboard_implementation = {
    .release = destroy_request,
};

static void get_pointer(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    struct server *server = wl_resource_get_user_data(seat);
    struct wl_resource *resource = make_binding(client, &wl_pointer_interface,
        wl_resource_get_version(seat), id, &pointer_implementation, &server->pointers);
    struct surface *focus = server->pointer_focus;
    if (resource && focus && wl_resource_get_client(focus->resource) == client) {
        wl_pointer_send_enter(resource, wl_display_next_serial(server->display),
                              focus->resource, server->pointer_x, server->pointer_y);
        pointer_frame(resource);
    }
}

static void get_keyboard(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    struct server *server = wl_resource_get_user_data(seat);
    struct wl_resource *resource = make_binding(client, &wl_keyboard_interface,
        wl_resource_get_version(seat), id, &keyboard_implementation, &server->keyboards);
    if (!resource)
        return;
    wl_keyboard_send_keymap(resource, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                            server->keymap_fd, server->keymap_size);
    if (wl_resource_get_version(resource) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info(resource, 25, 600);
    struct surface *focus = server->keyboard_focus;
    if (focus && wl_resource_get_client(focus->resource) == client)
        keyboard_enter(focus, resource, wl_display_next_serial(server->display));
}

static void get_touch(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    (void)client;
    (void)id;
    wl_resource_post_error(seat, WL_SEAT_ERROR_MISSING_CAPABILITY, "touch is unavailable");
}

static const struct wl_seat_interface seat_implementation = {
    .get_pointer = get_pointer,
    .get_keyboard = get_keyboard,
    .get_touch = get_touch,
    .release = destroy_request,
};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *seat = wl_resource_create(client, &wl_seat_interface, version, id);
    if (!seat) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(seat, &seat_implementation, data, NULL);
    wl_seat_send_capabilities(seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (version >= WL_SEAT_NAME_SINCE_VERSION)
        wl_seat_send_name(seat, "mac");
}

static void map_surface(struct surface *surface)
{
    struct server *server = surface->server;
    do {
        ++server->next_window_id;
    } while (!server->next_window_id || find_window(server, server->next_window_id));
    surface->window_id = server->next_window_id;
    send_window_message(surface, WINDOW_CREATE, INITIAL_WIDTH, INITIAL_HEIGHT, NULL, 0);
    if (surface->title)
        send_title(surface);
    output_membership(surface, true);
}

static void unmap_surface(struct surface *surface)
{
    if (surface->window_id) {
        send_window_message(surface, WINDOW_DESTROY, 0, 0, NULL, 0);
        surface->window_id = 0;
        output_membership(surface, false);
        if (surface->server->pointer_focus == surface)
            pointer_leave(surface->server);
        if (surface->server->keyboard_focus == surface)
            set_keyboard_focus(surface->server, NULL);
    }
    clear_configures(surface);
    free(surface->title);
    surface->title = NULL;
    surface->has_buffer = false;
    surface->geometry = (struct rectangle){ 0 };
    surface->width = INITIAL_WIDTH;
    surface->height = INITIAL_HEIGHT;
}

static void release_surface(struct surface *surface)
{
    if (!surface->resource && !surface->xdg && !surface->toplevel) {
        wl_list_remove(&surface->link);
        free(surface);
    }
}

static void remove_toplevel(struct wl_resource *resource)
{
    struct surface *surface = wl_resource_get_user_data(resource);
    unmap_surface(surface);
    surface->toplevel = NULL;
    release_surface(surface);
}

static void set_title(struct wl_client *client, struct wl_resource *resource, const char *title)
{
    (void)client;
    struct surface *surface = wl_resource_get_user_data(resource);
    char *copy = strdup(title);
    if (!copy) {
        wl_resource_post_no_memory(resource);
        return;
    }
    free(surface->title);
    surface->title = copy;
    if (surface->window_id)
        send_title(surface);
}

static void ignore_string(struct wl_client *client, struct wl_resource *resource, const char *value)
{
    (void)client;
    (void)resource;
    (void)value;
}

static void ignore_object(struct wl_client *client, struct wl_resource *resource,
                          struct wl_resource *object)
{
    (void)client;
    (void)resource;
    (void)object;
}

static void ignore_menu(struct wl_client *client, struct wl_resource *resource,
                        struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y)
{
    (void)client;
    (void)resource;
    (void)seat;
    (void)serial;
    (void)x;
    (void)y;
}

static void ignore_move(struct wl_client *client, struct wl_resource *resource,
                        struct wl_resource *seat, uint32_t serial)
{
    ignore_menu(client, resource, seat, serial, 0, 0);
}

static void ignore_resize(struct wl_client *client, struct wl_resource *resource,
                          struct wl_resource *seat, uint32_t serial, uint32_t edges)
{
    (void)edges;
    ignore_move(client, resource, seat, serial);
}

static void set_size_limit(struct wl_client *client, struct wl_resource *resource,
                           int32_t width, int32_t height)
{
    (void)client;
    if (width < 0 || height < 0)
        bad_xdg_state(wl_resource_get_user_data(resource), "negative size limit");
}

static void refuse_window_state(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct surface *surface = wl_resource_get_user_data(resource);
    if (surface->sent_configure)
        send_configure(surface);
}

static void refuse_fullscreen(struct wl_client *client, struct wl_resource *resource,
                              struct wl_resource *output)
{
    (void)output;
    refuse_window_state(client, resource);
}

static void ignore_empty(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    (void)resource;
}

static const struct xdg_toplevel_interface toplevel_implementation = {
    .destroy = destroy_request,
    .set_parent = ignore_object,
    .set_title = set_title,
    .set_app_id = ignore_string,
    .show_window_menu = ignore_menu,
    .move = ignore_move,
    .resize = ignore_resize,
    .set_max_size = set_size_limit,
    .set_min_size = set_size_limit,
    .set_maximized = refuse_window_state,
    .unset_maximized = refuse_window_state,
    .set_fullscreen = refuse_fullscreen,
    .unset_fullscreen = refuse_window_state,
    .set_minimized = ignore_empty,
};

static void make_toplevel(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct surface *surface = wl_resource_get_user_data(resource);
    if (!surface->resource || surface->toplevel) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                               "surface already has a role object");
        return;
    }
    surface->toplevel = wl_resource_create(client, &xdg_toplevel_interface,
                                           wl_resource_get_version(resource), id);
    if (!surface->toplevel) {
        wl_resource_post_no_memory(resource);
        return;
    }
    surface->role = ROLE_TOPLEVEL;
    wl_resource_set_implementation(surface->toplevel, &toplevel_implementation,
                                   surface, remove_toplevel);
}

static void reject_popup(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                         struct wl_resource *parent, struct wl_resource *positioner)
{
    (void)client;
    (void)id;
    (void)parent;
    (void)positioner;
    struct surface *surface = wl_resource_get_user_data(resource);
    bad_xdg_state(surface, "xdg_popup is not supported");
}

static void set_geometry(struct wl_client *client, struct wl_resource *resource,
                         int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)client;
    struct surface *surface = wl_resource_get_user_data(resource);
    if (!surface->toplevel) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_NOT_CONSTRUCTED, "missing toplevel");
        return;
    }
    if (width <= 0 || height <= 0) {
        bad_xdg_state(surface, "invalid window geometry");
        return;
    }
    surface->geometry = (struct rectangle){ x, y, width, height };
}

static void ack_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
    (void)client;
    struct surface *surface = wl_resource_get_user_data(resource);
    if (!surface->toplevel) {
        wl_resource_post_error(resource, XDG_SURFACE_ERROR_NOT_CONSTRUCTED, "missing toplevel");
        return;
    }
    struct configure *configure, *next;
    wl_list_for_each(configure, &surface->configures, link) {
        if (configure->serial == serial) {
            wl_list_for_each_safe(configure, next, &surface->configures, link) {
                bool acknowledged = configure->serial == serial;
                wl_list_remove(&configure->link);
                free(configure);
                if (acknowledged)
                    break;
            }
            surface->configured = true;
            return;
        }
    }
    wl_resource_post_error(surface->wm_base, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                           "unknown configure serial %u", serial);
}

static void remove_xdg_surface(struct wl_resource *resource)
{
    struct surface *surface = wl_resource_get_user_data(resource);
    surface->xdg = NULL;
    surface->wm_base = NULL;
    release_surface(surface);
}

static void destroy_xdg_surface(struct wl_client *client, struct wl_resource *resource)
{
    struct surface *surface = wl_resource_get_user_data(resource);
    if (surface->toplevel) {
        bad_xdg_state(surface, "destroy the toplevel before its xdg_surface");
        return;
    }
    destroy_request(client, resource);
}

static const struct xdg_surface_interface xdg_surface_implementation = {
    .destroy = destroy_xdg_surface,
    .get_toplevel = make_toplevel,
    .get_popup = reject_popup,
    .set_window_geometry = set_geometry,
    .ack_configure = ack_configure,
};

static void destroy_wm_base(struct wl_client *client, struct wl_resource *resource)
{
    struct server *server = wl_resource_get_user_data(resource);
    struct surface *surface;
    wl_list_for_each(surface, &server->surfaces, link) {
        if (surface->wm_base == resource) {
            wl_resource_post_error(resource, XDG_WM_BASE_ERROR_DEFUNCT_SURFACES,
                                   "destroy xdg_surface objects before xdg_wm_base");
            return;
        }
    }
    destroy_request(client, resource);
}

static void remove_wm_base(struct wl_resource *resource)
{
    struct server *server = wl_resource_get_user_data(resource);
    struct surface *surface;
    wl_list_for_each(surface, &server->surfaces, link)
        if (surface->wm_base == resource)
            surface->wm_base = NULL;
}

static void ignore_pair(struct wl_client *client, struct wl_resource *resource, int32_t a, int32_t b)
{
    (void)client;
    (void)resource;
    (void)a;
    (void)b;
}

static void ignore_enum(struct wl_client *client, struct wl_resource *resource, uint32_t value)
{
    (void)client;
    (void)resource;
    (void)value;
}

static void ignore_rectangle(struct wl_client *client, struct wl_resource *resource,
                             int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)client;
    (void)resource;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
}

static const struct xdg_positioner_interface positioner_implementation = {
    .destroy = destroy_request,
    .set_size = ignore_pair,
    .set_anchor_rect = ignore_rectangle,
    .set_anchor = ignore_enum,
    .set_gravity = ignore_enum,
    .set_constraint_adjustment = ignore_enum,
    .set_offset = ignore_pair,
};

static void create_positioner(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct wl_resource *positioner = wl_resource_create(client, &xdg_positioner_interface,
                                                       wl_resource_get_version(resource), id);
    if (!positioner) {
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_resource_set_implementation(positioner, &positioner_implementation, NULL, NULL);
}

static void get_xdg_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                            struct wl_resource *wl_surface)
{
    struct surface *surface = wl_resource_get_user_data(wl_surface);
    if (surface->xdg || surface->role == ROLE_CURSOR) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
        return;
    }
    if (surface->pending_buffer || surface->has_buffer) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                               "cannot create an xdg_surface with an attached buffer");
        return;
    }
    surface->xdg = wl_resource_create(client, &xdg_surface_interface,
                                      wl_resource_get_version(resource), id);
    if (!surface->xdg) {
        wl_resource_post_no_memory(resource);
        return;
    }
    surface->wm_base = resource;
    wl_resource_set_implementation(surface->xdg, &xdg_surface_implementation,
                                   surface, remove_xdg_surface);
}

static const struct xdg_wm_base_interface wm_base_implementation = {
    .destroy = destroy_wm_base,
    .create_positioner = create_positioner,
    .get_xdg_surface = get_xdg_surface,
    .pong = ignore_enum,
};

static void bind_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *resource = wl_resource_create(client, &xdg_wm_base_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &wm_base_implementation, data, remove_wm_base);
}

static void detach_pending_buffer(struct surface *surface)
{
    if (surface->pending_buffer) {
        wl_list_remove(&surface->buffer_destroy.link);
        surface->pending_buffer = NULL;
    }
}

static void pending_buffer_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct surface *surface = wl_container_of(listener, surface, buffer_destroy);
    detach_pending_buffer(surface);
    surface->pending_attach = false;
}

static void attach_buffer(struct wl_client *client, struct wl_resource *resource,
                          struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)client;
    (void)x;
    (void)y;
    struct surface *surface = wl_resource_get_user_data(resource);
    detach_pending_buffer(surface);
    surface->pending_attach = true;
    surface->pending_buffer = buffer;
    if (buffer)
        wl_resource_add_destroy_listener(buffer, &surface->buffer_destroy);
}

static void request_frame(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    struct surface *surface = wl_resource_get_user_data(resource);
    make_binding(client, &wl_callback_interface, 1, id, NULL, &surface->pending_callbacks);
}

static void destroy_callbacks(struct wl_list *list)
{
    struct binding *callback, *next;
    wl_list_for_each_safe(callback, next, list, link)
        wl_resource_destroy(callback->resource);
}

static int finish_frames(void *data)
{
    struct server *server = data;
    server->frame_timer_armed = false;
    if (!wl_list_empty(&server->packets) || server->stopped)
        return 0;
    uint32_t time = now_ms();
    struct surface *surface;
    wl_list_for_each(surface, &server->surfaces, link) {
        if (!surface->window_id)
            continue;
        struct binding *callback, *next;
        wl_list_for_each_safe(callback, next, &surface->callbacks, link) {
            wl_callback_send_done(callback->resource, time);
            wl_resource_destroy(callback->resource);
        }
    }
    return 0;
}

static bool window_rectangle(struct surface *surface, int32_t width, int32_t height,
                             struct rectangle *visible)
{
    struct rectangle geometry = surface->geometry;
    if (!geometry.width) {
        *visible = (struct rectangle){ 0, 0, width, height };
        return true;
    }
    int64_t right = (int64_t)geometry.x + geometry.width;
    int64_t bottom = (int64_t)geometry.y + geometry.height;
    visible->x = geometry.x > 0 ? geometry.x : 0;
    visible->y = geometry.y > 0 ? geometry.y : 0;
    if (visible->x >= width || visible->y >= height ||
        right <= visible->x || bottom <= visible->y) {
        bad_xdg_state(surface, "window geometry does not intersect the surface buffer");
        return false;
    }
    visible->width = (right < width ? right : width) - visible->x;
    visible->height = (bottom < height ? bottom : height) - visible->y;
    return true;
}

/* Map a surface pixel back into the client's pre-transformed buffer. */
static size_t pixel_offset(int32_t x, int32_t y, int32_t width, int32_t height,
                           int32_t stride, int32_t transform)
{
    int32_t bx = x, by = y;
    switch (transform) {
    case WL_OUTPUT_TRANSFORM_90:
        bx = y;
        by = height - 1 - x;
        break;
    case WL_OUTPUT_TRANSFORM_180:
        bx = width - 1 - x;
        by = height - 1 - y;
        break;
    case WL_OUTPUT_TRANSFORM_270:
        bx = width - 1 - y;
        by = x;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        bx = width - 1 - x;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        bx = y;
        by = x;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        by = height - 1 - y;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        bx = width - 1 - y;
        by = height - 1 - x;
        break;
    }
    return (size_t)by * stride + (size_t)bx * 4;
}

static void send_frame(struct surface *surface, struct wl_resource *resource)
{
    struct wl_shm_buffer *buffer = wl_shm_buffer_get(resource);
    if (!buffer) {
        wl_resource_post_error(surface->resource, WL_SURFACE_ERROR_INVALID_SIZE,
                               "only wl_shm buffers are supported");
        return;
    }
    int32_t width = wl_shm_buffer_get_width(buffer);
    int32_t height = wl_shm_buffer_get_height(buffer);
    int32_t stride = wl_shm_buffer_get_stride(buffer);
    int32_t scale = surface->scale;
    int32_t transform = surface->transform;
    uint32_t format = wl_shm_buffer_get_format(buffer);
    if (width <= 0 || width > MAX_DIMENSION || height <= 0 || height > MAX_DIMENSION ||
        stride < width * 4 || width % scale || height % scale ||
        (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888)) {
        wl_resource_post_error(surface->resource, WL_SURFACE_ERROR_INVALID_SIZE,
                               "unsupported buffer dimensions, stride, scale, or format");
        return;
    }
    /* Each odd transform swaps the logical axes. */
    struct rectangle visible;
    if (!window_rectangle(surface, (transform % 2 ? height : width) / scale,
                          (transform % 2 ? width : height) / scale, &visible))
        return;

    if (!surface->window_id)
        map_surface(surface);
    struct packet *packet =
        window_packet(surface->server, WINDOW_FRAME, surface->window_id, visible.width,
                      visible.height, (size_t)visible.width * visible.height * 4);
    if (!packet)
        return;

    wl_shm_buffer_begin_access(buffer);
    const unsigned char *source = wl_shm_buffer_get_data(buffer);
    unsigned char *dest = packet->data + HEADER_SIZE;
    size_t row_size = (size_t)visible.width * 4;
    bool opaque = format == WL_SHM_FORMAT_XRGB8888;
    for (int32_t y = 0; y < visible.height; ++y) {
        if (scale == 1 && transform == WL_OUTPUT_TRANSFORM_NORMAL) {
            const unsigned char *row = source + (size_t)(y + visible.y) * stride + visible.x * 4;
            memcpy(dest, row, row_size);
            if (opaque)
                for (size_t index = 3; index < row_size; index += 4)
                    dest[index] = 255;
        } else {
            for (int32_t x = 0; x < visible.width; ++x) {
                size_t offset = pixel_offset((x + visible.x) * scale, (y + visible.y) * scale,
                                             width, height, stride, transform);
                memcpy(dest + x * 4, source + offset, 4);
                if (opaque)
                    dest[x * 4 + 3] = 255;
            }
        }
        dest += row_size;
    }
    wl_shm_buffer_end_access(buffer);
    surface->origin_x = visible.x;
    surface->origin_y = visible.y;
    queue_packet(surface->server, packet);
}

static void commit_surface(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct surface *surface = wl_resource_get_user_data(resource);
    bool attached = surface->pending_attach;
    struct wl_resource *buffer = surface->pending_buffer;
    detach_pending_buffer(surface);
    surface->pending_attach = false;
    if (surface->xdg) {
        if (!surface->toplevel) {
            wl_resource_post_error(surface->xdg, XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
                                   "commit on an xdg_surface without a toplevel");
            return;
        }
        if (buffer) {
            if (!surface->configured) {
                wl_resource_post_error(surface->xdg, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                                       "acknowledge the initial configure before committing a buffer");
                return;
            }
            send_frame(surface, buffer);
        } else if (attached && surface->window_id) {
            unmap_surface(surface);
        } else if (!surface->sent_configure) {
            send_configure(surface);
        }
    }
    if (attached)
        surface->has_buffer = buffer != NULL;
    if (buffer)
        wl_buffer_send_release(buffer);
    if (!wl_list_empty(&surface->pending_callbacks)) {
        wl_list_insert_list(surface->callbacks.prev, &surface->pending_callbacks);
        wl_list_init(&surface->pending_callbacks);
    }
    if (surface->window_id && !wl_list_empty(&surface->callbacks))
        schedule_callbacks(surface->server);
}

static void set_buffer_scale(struct wl_client *client, struct wl_resource *resource, int32_t scale)
{
    (void)client;
    struct surface *surface = wl_resource_get_user_data(resource);
    if (scale < 1) {
        wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE, "invalid buffer scale");
        return;
    }
    surface->scale = scale;
}

static void set_buffer_transform(struct wl_client *client, struct wl_resource *resource,
                                 int32_t transform)
{
    (void)client;
    struct surface *surface = wl_resource_get_user_data(resource);
    if (transform < WL_OUTPUT_TRANSFORM_NORMAL || transform > WL_OUTPUT_TRANSFORM_FLIPPED_270) {
        wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_TRANSFORM,
                               "unknown buffer transform");
        return;
    }
    surface->transform = transform;
}

static void remove_surface(struct wl_resource *resource)
{
    struct surface *surface = wl_resource_get_user_data(resource);
    unmap_surface(surface);
    detach_pending_buffer(surface);
    destroy_callbacks(&surface->pending_callbacks);
    destroy_callbacks(&surface->callbacks);
    surface->resource = NULL;
    release_surface(surface);
}

static void destroy_surface(struct wl_client *client, struct wl_resource *resource)
{
    struct surface *surface = wl_resource_get_user_data(resource);
    if (surface->xdg) {
        bad_xdg_state(surface, "destroy the xdg_surface before its wl_surface");
        return;
    }
    destroy_request(client, resource);
}

static const struct wl_surface_interface surface_implementation = {
    .destroy = destroy_surface,
    .attach = attach_buffer,
    .damage = ignore_rectangle,
    .frame = request_frame,
    .set_opaque_region = ignore_object,
    .set_input_region = ignore_object,
    .commit = commit_surface,
    .set_buffer_transform = set_buffer_transform,
    .set_buffer_scale = set_buffer_scale,
    .damage_buffer = ignore_rectangle,
};

static void create_surface(struct wl_client *client, struct wl_resource *compositor, uint32_t id)
{
    struct surface *surface = calloc(1, sizeof(*surface));
    if (!surface) {
        wl_resource_post_no_memory(compositor);
        return;
    }
    struct wl_resource *resource = wl_resource_create(client, &wl_surface_interface,
                                                     wl_resource_get_version(compositor), id);
    if (!resource) {
        free(surface);
        wl_resource_post_no_memory(compositor);
        return;
    }
    surface->server = wl_resource_get_user_data(compositor);
    surface->resource = resource;
    surface->width = INITIAL_WIDTH;
    surface->height = INITIAL_HEIGHT;
    surface->scale = 1;
    surface->buffer_destroy.notify = pending_buffer_destroyed;
    wl_list_init(&surface->pending_callbacks);
    wl_list_init(&surface->callbacks);
    wl_list_init(&surface->configures);
    wl_list_insert(&surface->server->surfaces, &surface->link);
    wl_resource_set_implementation(resource, &surface_implementation, surface, remove_surface);
}

static const struct wl_region_interface region_implementation = {
    .destroy = destroy_request,
    .add = ignore_rectangle,
    .subtract = ignore_rectangle,
};

static void create_region(struct wl_client *client, struct wl_resource *compositor, uint32_t id)
{
    struct wl_resource *region = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!region) {
        wl_resource_post_no_memory(compositor);
        return;
    }
    wl_resource_set_implementation(region, &region_implementation, NULL, NULL);
}

static const struct wl_compositor_interface compositor_implementation = {
    .create_surface = create_surface,
    .create_region = create_region,
};

static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *resource = wl_resource_create(client, &wl_compositor_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &compositor_implementation, data, NULL);
}

static void handle_host_packet(struct server *server)
{
    uint32_t type = le32toh(server->input[0]);
    struct surface *surface = find_window(server, le32toh(server->input[1]));
    uint32_t a = le32toh(server->input[2]), b = le32toh(server->input[3]);
    if (!surface)
        return;
    switch (type) {
    case HOST_RESIZE:
        if (a && a <= MAX_DIMENSION && b && b <= MAX_DIMENSION &&
            (a != (uint32_t)surface->width || b != (uint32_t)surface->height)) {
            surface->width = a;
            surface->height = b;
            send_configure(surface);
        }
        break;
    case HOST_CLOSE:
        xdg_toplevel_send_close(surface->toplevel);
        break;
    case HOST_MOTION:
        pointer_motion(surface, a, b);
        break;
    case HOST_PRESS:
    case HOST_RELEASE:
        pointer_button(surface, a, type == HOST_PRESS);
        break;
    case HOST_LEAVE:
        if (server->pointer_focus == surface) {
            if (server->pressed_buttons)
                server->pointer_outside = true;
            else
                pointer_leave(server);
        }
        break;
    case HOST_FOCUS:
        if (a == 1)
            set_keyboard_focus(server, surface);
        else if (!a && server->keyboard_focus == surface)
            set_keyboard_focus(server, NULL);
        break;
    case HOST_KEY:
        if (b <= 1)
            keyboard_key(surface, a, b == 1);
        break;
    case HOST_SCROLL:
        pointer_scroll(surface, (int32_t)a, (int32_t)b);
        break;
    }
}

static int read_packets(int fd, uint32_t mask, void *data)
{
    struct server *server = data;
    for (int messages = 0; messages < 128 && !server->stopped;) {
        unsigned char *input = (unsigned char *)server->input;
        ssize_t size = read(fd, input + server->input_size, HEADER_SIZE - server->input_size);
        if (size > 0) {
            server->input_size += (size_t)size;
            if (server->input_size == HEADER_SIZE) {
                handle_host_packet(server);
                server->input_size = 0;
                ++messages;
            }
            continue;
        }
        if (size == 0) {
            stop_server(server, server->input_size ? "truncated Mac input message" : NULL);
            break;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN && !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
            break;
        stop_server(server, "cannot read from the Mac connection");
    }
    return 0;
}

static bool prepare_keymap(struct server *server)
{
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!context)
        return false;
    const struct xkb_rule_names rules = {
        .rules = "evdev", .model = "pc105", .layout = "us", .variant = "", .options = "",
    };
    struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    if (!keymap)
        return false;
    server->keyboard_state = xkb_state_new(keymap);
    char *text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    xkb_keymap_unref(keymap);
    if (!text || !server->keyboard_state) {
        free(text);
        return false;
    }

    server->keymap_size = strlen(text) + 1;
    server->keymap_fd = memfd_create("macdisplay-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (server->keymap_fd == -1) {
        free(text);
        return false;
    }
    size_t written = 0;
    while (written < server->keymap_size) {
        ssize_t size = write(server->keymap_fd, text + written, server->keymap_size - written);
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0)
            break;
        written += (size_t)size;
    }
    free(text);
    return written == server->keymap_size && fcntl(server->keymap_fd, F_ADD_SEALS,
        F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) == 0;
}

static bool prepare_globals(struct server *server)
{
    return wl_display_init_shm(server->display) == 0 &&
           wl_global_create(server->display, &wl_compositor_interface, 4, server, bind_compositor) &&
           wl_global_create(server->display, &xdg_wm_base_interface, 1, server, bind_wm_base) &&
           wl_global_create(server->display, &wl_output_interface, 3, server, bind_output) &&
           wl_global_create(server->display, &wl_seat_interface, 5, server, bind_seat);
}

static bool make_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static int handle_signal(int signal_number, void *data)
{
    (void)signal_number;
    stop_server(data, NULL);
    return 0;
}

int main(int argc, char **argv)
{
    const char *socket = "wayland-mac";
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        fputs("Usage: macdisplay-wayland [--socket NAME]\n", stderr);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--socket")) {
        socket = argv[2];
    } else if (argc != 1) {
        fputs("Usage: macdisplay-wayland [--socket NAME]\n", stderr);
        return 2;
    }
    if (!*socket || strchr(socket, '/') || !strcmp(socket, ".") || !strcmp(socket, "..")) {
        fputs("macdisplay-wayland: use a socket name in XDG_RUNTIME_DIR, not a path\n", stderr);
        return 2;
    }

    struct server server = { .keymap_fd = -1 };
    wl_list_init(&server.packets);
    wl_list_init(&server.surfaces);
    wl_list_init(&server.pointers);
    wl_list_init(&server.keyboards);
    wl_list_init(&server.outputs);
    server.display = wl_display_create();
    if (!server.display) {
        fputs("macdisplay-wayland: cannot create the Wayland display\n", stderr);
        return 1;
    }
    server.loop = wl_display_get_event_loop(server.display);

    struct wl_event_source *reader = NULL, *sigint = NULL, *sigterm = NULL;
    if (!prepare_keymap(&server)) {
        stop_server(&server, "cannot load the US keymap (check the xkeyboard-config installation)");
    } else if (!prepare_globals(&server)) {
        stop_server(&server, "cannot register Wayland globals");
    } else if (wl_display_add_socket(server.display, socket) < 0) {
        fprintf(stderr, "macdisplay-wayland: cannot open Wayland socket %s: %s\n",
                socket, strerror(errno));
        stop_server(&server, NULL);
        server.failed = true;
    } else if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || !make_nonblocking(STDIN_FILENO) ||
               !make_nonblocking(STDOUT_FILENO)) {
        stop_server(&server, "cannot configure the Mac connection on stdin/stdout");
    } else {
        reader = wl_event_loop_add_fd(server.loop, STDIN_FILENO, WL_EVENT_READABLE,
                                      read_packets, &server);
        sigint = wl_event_loop_add_signal(server.loop, SIGINT, handle_signal, &server);
        sigterm = wl_event_loop_add_signal(server.loop, SIGTERM, handle_signal, &server);
        server.frame_timer = wl_event_loop_add_timer(server.loop, finish_frames, &server);
        if (!reader || !sigint || !sigterm || !server.frame_timer) {
            stop_server(&server, "cannot initialize the Wayland event loop");
        } else {
            static const char greeting[] = "MDBWAY1\n";
            struct packet *packet = allocate_packet(&server, sizeof(greeting) - 1);
            if (packet) {
                memcpy(packet->data, greeting, packet->size);
                queue_packet(&server, packet);
            }
            if (!server.stopped) {
                fprintf(stderr, "macdisplay-wayland: listening on %s\n", socket);
                wl_display_run(server.display);
            }
        }
    }

    server.stopped = true;
    wl_display_destroy_clients(server.display);
    if (reader)
        wl_event_source_remove(reader);
    if (server.writer)
        wl_event_source_remove(server.writer);
    if (sigint)
        wl_event_source_remove(sigint);
    if (sigterm)
        wl_event_source_remove(sigterm);
    if (server.frame_timer)
        wl_event_source_remove(server.frame_timer);
    struct packet *packet, *next;
    wl_list_for_each_safe(packet, next, &server.packets, link)
        free_packet(&server, packet);
    wl_display_destroy(server.display);
    if (server.keymap_fd >= 0)
        close(server.keymap_fd);
    xkb_state_unref(server.keyboard_state);
    return server.failed ? 1 : 0;
}
