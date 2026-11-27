// A client for test_session: opens toplevels in an xdg_session_v1 and stays
// connected until it is killed.
//
//   session_client [-s session-id] name[:restore|:late]...
//
// A plain name is added with add_toplevel before the first commit, :restore
// uses restore_toplevel, :late maps the window first and adds it afterwards.
// Prints "created <id>", "restored", "toplevel-restored <name>" and
// "mapped <name>" as the events come.
#define _GNU_SOURCE
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "xdg-session-management-v1-client-protocol.h"

enum mode { MODE_ADD, MODE_RESTORE, MODE_LATE };

struct window {
	const char *name;
	enum mode mode;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *xdg_toplevel;
	struct xdg_toplevel_session_v1 *session;
	int width, height;
	bool mapped;
};

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct xdg_session_manager_v1 *session_manager;
static struct xdg_session_v1 *session;

static void print(const char *fmt, const char *arg) {
	printf(fmt, arg);
	putchar('\n');
	fflush(stdout);
}

static struct wl_buffer *create_buffer(int width, int height) {
	int stride = width * 4, size = stride * height;
	int fd = memfd_create("session-client", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0) {
		exit(1);
	}
	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	memset(data, 0x80, size);
	munmap(data, size);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
		stride, WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	return buffer;
}

static void toplevel_session_restored(void *data,
		struct xdg_toplevel_session_v1 *toplevel_session) {
	struct window *window = data;
	print("toplevel-restored %s", window->name);
}

static const struct xdg_toplevel_session_v1_listener toplevel_session_listener = {
	.restored = toplevel_session_restored,
};

static void add_to_session(struct window *window, bool restore) {
	window->session = restore ?
		xdg_session_v1_restore_toplevel(session, window->xdg_toplevel,
			window->name) :
		xdg_session_v1_add_toplevel(session, window->xdg_toplevel,
			window->name);
	xdg_toplevel_session_v1_add_listener(window->session,
		&toplevel_session_listener, window);
}

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface,
		uint32_t serial) {
	struct window *window = data;
	xdg_surface_ack_configure(xdg_surface, serial);
	int width = window->width ? window->width : 200;
	int height = window->height ? window->height : 150;
	wl_surface_attach(window->surface, create_buffer(width, height), 0, 0);
	wl_surface_damage_buffer(window->surface, 0, 0, width, height);
	wl_surface_commit(window->surface);
	if (!window->mapped) {
		window->mapped = true;
		print("mapped %s", window->name);
		if (window->mode == MODE_LATE) {
			add_to_session(window, false);
		}
	}
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void xdg_toplevel_configure(void *data, struct xdg_toplevel *toplevel,
		int32_t width, int32_t height, struct wl_array *states) {
	struct window *window = data;
	window->width = width;
	window->height = height;
}

static void xdg_toplevel_close(void *data, struct xdg_toplevel *toplevel) {
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
	.configure = xdg_toplevel_configure,
	.close = xdg_toplevel_close,
};

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial) {
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = wm_base_ping,
};

static void session_created(void *data, struct xdg_session_v1 *session,
		const char *id) {
	print("created %s", id);
}

static void session_restored(void *data, struct xdg_session_v1 *session) {
	print("restored%s", "");
}

static void session_replaced(void *data, struct xdg_session_v1 *session) {
	print("replaced%s", "");
}

static const struct xdg_session_v1_listener session_listener = {
	.created = session_created,
	.restored = session_restored,
	.replaced = session_replaced,
};

static void registry_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version) {
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	} else if (strcmp(interface, wl_shm_interface.name) == 0) {
		shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	} else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
		wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
	} else if (strcmp(interface, xdg_session_manager_v1_interface.name) == 0) {
		session_manager = wl_registry_bind(registry, name,
			&xdg_session_manager_v1_interface, 1);
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry,
		uint32_t name) {
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

int main(int argc, char *argv[]) {
	const char *session_id = NULL;
	int opt;
	while ((opt = getopt(argc, argv, "s:")) != -1) {
		if (opt == 's') {
			session_id = optarg;
		}
	}

	struct wl_display *display = wl_display_connect(NULL);
	if (!display) {
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !wm_base || !session_manager) {
		fprintf(stderr, "missing globals\n");
		return 1;
	}

	session = xdg_session_manager_v1_get_session(session_manager,
		session_id ? XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE :
			XDG_SESSION_MANAGER_V1_REASON_LAUNCH, session_id);
	xdg_session_v1_add_listener(session, &session_listener, NULL);
	wl_display_roundtrip(display);

	int count = argc - optind;
	struct window *windows = calloc(count, sizeof(*windows));
	for (int i = 0; i < count; i++) {
		struct window *window = &windows[i];
		char *spec = argv[optind + i];
		char *colon = strchr(spec, ':');
		window->mode = MODE_ADD;
		if (colon) {
			*colon = '\0';
			window->mode = strcmp(colon + 1, "restore") == 0 ?
				MODE_RESTORE : MODE_LATE;
		}
		window->name = spec;
		window->surface = wl_compositor_create_surface(compositor);
		window->xdg_surface = xdg_wm_base_get_xdg_surface(wm_base,
			window->surface);
		xdg_surface_add_listener(window->xdg_surface, &xdg_surface_listener,
			window);
		window->xdg_toplevel = xdg_surface_get_toplevel(window->xdg_surface);
		xdg_toplevel_add_listener(window->xdg_toplevel, &xdg_toplevel_listener,
			window);
		xdg_toplevel_set_title(window->xdg_toplevel, window->name);
		xdg_toplevel_set_app_id(window->xdg_toplevel, "sessiontest");
		if (window->mode != MODE_LATE) {
			add_to_session(window, window->mode == MODE_RESTORE);
		}
		wl_surface_commit(window->surface);
		// One window at a time, so the order of mapping is the order given
		while (!window->mapped && wl_display_dispatch(display) != -1) {
		}
	}

	while (wl_display_dispatch(display) != -1) {
	}
	return 0;
}
