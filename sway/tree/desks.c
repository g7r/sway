#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "sway/config.h"
#include "sway/desktop/launcher.h"
#include "sway/desktop/transaction.h"
#include "sway/input/input-manager.h"
#include "sway/input/seat.h"
#include "sway/ipc-server.h"
#include "sway/server.h"
#include "sway/tree/arrange.h"
#include "sway/tree/container.h"
#include "sway/tree/desks.h"
#include "sway/tree/root.h"
#include "sway/tree/view.h"
#include "sway/tree/workspace.h"
#include "pango.h"
#include "stringop.h"

bool container_is_desks(struct sway_container *con) {
	return con && !con->view && con->pending.layout == L_DESKS;
}

bool container_is_desk(struct sway_container *con) {
	return con && !con->view && container_is_desks(con->pending.parent);
}

struct sway_container *container_get_desk(struct sway_container *con) {
	while (con && !container_is_desk(con)) {
		con = con->pending.parent;
	}
	return con;
}

struct sway_container *node_get_desk(struct sway_node *node) {
	if (!node || node->type != N_CONTAINER) {
		return NULL;
	}
	return container_get_desk(node->sway_container);
}

struct sway_container *node_get_desk_or_empty(struct sway_node *node) {
	if (node && node->type == N_CONTAINER && !node->sway_container->view &&
			node->sway_container->pending.children->length == 0) {
		return node->sway_container;
	}
	return node_get_desk(node);
}

struct sway_container *container_get_desks(struct sway_container *con) {
	while (con && !container_is_desks(con)) {
		con = con->pending.parent;
	}
	return con;
}

static struct sway_container *find_desks(struct sway_container *con) {
	if (container_is_desks(con)) {
		return con;
	}
	if (con->view) {
		return NULL;
	}
	for (int i = 0; i < con->pending.children->length; i++) {
		struct sway_container *desks = find_desks(con->pending.children->items[i]);
		if (desks) {
			return desks;
		}
	}
	return NULL;
}

struct sway_container *workspace_find_desks(struct sway_workspace *ws) {
	for (int i = 0; i < ws->tiling->length; i++) {
		struct sway_container *desks = find_desks(ws->tiling->items[i]);
		if (desks) {
			return desks;
		}
	}
	return NULL;
}

int desks_sidebar_width(int container_width) {
	if (config->desk_sidebar_hidden) {
		return 0;
	}
	int width = config->desk_sidebar_width;
	if (width > container_width / 2) {
		width = container_width / 2;
	}
	return width;
}

bool desks_sidebar_contains(struct sway_container *desks, double lx, double ly) {
	int width = desks_sidebar_width(desks->pending.width);
	return lx >= desks->pending.x && lx < desks->pending.x + width &&
		ly >= desks->pending.y &&
		ly < desks->pending.y + desks->pending.height;
}

struct sway_container *desks_get_active_desk(struct sway_seat *seat,
		struct sway_container *desks) {
	struct sway_node *active = seat_get_active_tiling_child(seat, &desks->node);
	if (active) {
		return active->sway_container;
	}
	list_t *desk_list = desks->pending.children;
	return desk_list->length ? desk_list->items[0] : NULL;
}

struct sway_container *desks_find_desk(struct sway_container *desks,
		struct sway_container *current, const char *spec) {
	list_t *desk_list = desks->pending.children;
	if (!desk_list->length) {
		return NULL;
	}
	int index = list_find(desk_list, current);
	if (strcasecmp(spec, "next") == 0) {
		return desk_list->items[(index + 1) % desk_list->length];
	}
	if (strcasecmp(spec, "prev") == 0) {
		index = index < 0 ? 0 : index;
		return desk_list->items[(index - 1 + desk_list->length) %
			desk_list->length];
	}
	char *end;
	long number = strtol(spec, &end, 10);
	if (*spec && *end == '\0') {
		return number >= 1 && number <= desk_list->length ?
			desk_list->items[number - 1] : NULL;
	}
	for (int i = 0; i < desk_list->length; i++) {
		struct sway_container *desk = desk_list->items[i];
		const char *name = desk_get_name(desk);
		if (name && strcmp(name, spec) == 0) {
			return desk;
		}
	}
	return NULL;
}

void desks_wrap_view(struct sway_container *con) {
	container_split(con, L_TABBED);
}

struct sway_container *desk_create(struct sway_container *desks, int index) {
	struct sway_container *desk = container_create(NULL);
	desk->pending.layout = L_TABBED;
	container_insert_child(desks, desk, index);
	ipc_event_desk(desk, "new");
	return desk;
}

bool desk_is_kept(struct sway_container *desk) {
	struct sway_seat *seat;
	wl_list_for_each(seat, &server.input->seats, link) {
		if (seat_get_focus(seat) == &desk->node) {
			return true;
		}
	}
	struct launcher_ctx *ctx;
	wl_list_for_each(ctx, &server.pending_launcher_ctxs, link) {
		if (ctx->desk == desk) {
			return true;
		}
	}
	return false;
}

// Node ids of empty containers to destroy once the event at hand is handled
static list_t *destroy_candidates;
static struct wl_event_source *destroy_idle;
static bool sweep_pending;

static bool desk_destroy_if_unused(struct sway_container *desk) {
	if (desk->node.destroying || desk->view || desk->pending.children->length ||
			desk_is_kept(desk)) {
		return false;
	}
	struct sway_container *parent = desk->pending.parent;
	struct sway_workspace *ws = desk->pending.workspace;
	container_begin_destroy(desk);
	if (parent) {
		container_reap_empty(parent);
	}
	if (parent && !parent->node.destroying) {
		arrange_container(parent);
	} else if (ws && !ws->node.destroying) {
		workspace_consider_destroy(ws);
		if (!ws->node.destroying) {
			arrange_workspace(ws);
		}
	}
	return true;
}

static bool has_node_id(struct sway_container *con, void *data) {
	return con->node.id == *(size_t *)data;
}

static void collect_empty(struct sway_container *con, void *data) {
	list_t *empty = data;
	if (!con->view && !con->pending.children->length) {
		list_add(empty, (void *)(uintptr_t)con->node.id);
	}
}

static void handle_destroy_idle(void *data) {
	destroy_idle = NULL;
	if (sweep_pending) {
		sweep_pending = false;
		root_for_each_container(collect_empty, destroy_candidates);
	}
	bool destroyed = false;
	while (destroy_candidates->length) {
		size_t id = (uintptr_t)destroy_candidates->items[0];
		list_del(destroy_candidates, 0);
		struct sway_container *con = root_find_container(has_node_id, &id);
		if (con && desk_destroy_if_unused(con)) {
			destroyed = true;
		}
	}
	if (destroyed) {
		transaction_commit_dirty();
	}
}

static void schedule_destroy_idle(void) {
	if (!destroy_candidates) {
		destroy_candidates = create_list();
	}
	if (!destroy_idle) {
		destroy_idle = wl_event_loop_add_idle(server.wl_event_loop,
			handle_destroy_idle, NULL);
	}
}

void desk_consider_destroy(struct sway_container *desk) {
	if (desk->view || desk->node.destroying) {
		return;
	}
	schedule_destroy_idle();
	void *id = (void *)(uintptr_t)desk->node.id;
	if (list_find(destroy_candidates, id) == -1) {
		list_add(destroy_candidates, id);
	}
}

void desks_schedule_sweep(void) {
	sweep_pending = true;
	schedule_destroy_idle();
}

struct sway_node *desk_get_focus_target(struct sway_seat *seat,
		struct sway_container *desk) {
	struct sway_container *view = seat_get_focus_inactive_view(seat, &desk->node);
	return view ? &view->node : &desk->node;
}

static struct sway_container *first_view(struct sway_container *con) {
	if (con->view) {
		return con;
	}
	for (int i = 0; i < con->pending.children->length; i++) {
		struct sway_container *view = first_view(con->pending.children->items[i]);
		if (view) {
			return view;
		}
	}
	return NULL;
}

const char *desk_get_name(struct sway_container *desk) {
	if (desk->desk_name) {
		return desk->desk_name;
	}
	struct sway_container *con = first_view(desk);
	if (!con) {
		return NULL;
	}
	const char *title = view_get_title(con->view);
	if (!title) {
		title = view_get_app_id(con->view);
	}
	if (!title) {
		title = view_get_class(con->view);
	}
	return title;
}

size_t desk_build_title(struct sway_container *desk, char *buffer) {
	const char *name = desk_get_name(desk);
	if (!name) {
		name = "new desk";
	}
	if (!config->pango_markup) {
		lenient_strcat(buffer, name);
		return strlen(name);
	}
	size_t len = escape_markup_text(name, NULL);
	if (buffer) {
		escape_markup_text(name, buffer + strlen(buffer));
	}
	return len;
}

void desk_update_title(struct sway_container *con) {
	struct sway_container *desk = container_get_desk(con);
	if (desk) {
		container_update_representation(desk);
	}
}

void desks_place_new_view(struct sway_seat *seat, struct sway_workspace *ws,
		struct sway_container *launch_desk, struct sway_container **sibling,
		struct sway_container **parent) {
	struct sway_container *desk = NULL;
	if (launch_desk && container_is_desk(launch_desk) &&
			launch_desk->pending.workspace == ws) {
		desk = launch_desk;
	} else if (container_is_desks(*sibling)) {
		struct sway_node *active =
			seat_get_active_tiling_child(seat, &(*sibling)->node);
		desk = active ? active->sway_container : NULL;
	} else if (container_is_desk(*sibling)) {
		desk = *sibling;
	}
	if (!desk) {
		return;
	}
	struct sway_container *view = seat_get_focus_inactive_view(seat, &desk->node);
	if (view) {
		*sibling = view;
		*parent = NULL;
	} else {
		*sibling = NULL;
		*parent = desk;
	}
}
