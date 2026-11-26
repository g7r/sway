#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "sway/config.h"
#include "sway/desktop/launcher.h"
#include "sway/input/input-manager.h"
#include "sway/input/seat.h"
#include "sway/server.h"
#include "sway/tree/arrange.h"
#include "sway/tree/container.h"
#include "sway/tree/desks.h"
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

struct sway_container *desk_create(struct sway_container *desks) {
	struct sway_container *desk = container_create(NULL);
	desk->pending.layout = L_TABBED;
	container_add_child(desks, desk);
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

bool desk_consider_destroy(struct sway_container *desk) {
	if (desk->node.destroying || desk->pending.children->length ||
			!container_is_desk(desk) || desk_is_kept(desk)) {
		return false;
	}
	struct sway_container *desks = desk->pending.parent;
	struct sway_workspace *ws = desk->pending.workspace;
	container_begin_destroy(desk);
	container_reap_empty(desks);
	if (!desks->node.destroying) {
		arrange_container(desks);
	} else if (ws && !ws->node.destroying) {
		arrange_workspace(ws);
	}
	return true;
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
