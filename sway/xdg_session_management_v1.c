#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_xdg_shell.h>
#include "list.h"
#include "log.h"
#include "util.h"
#include "sway/desktop/transaction.h"
#include "sway/input/input-manager.h"
#include "sway/input/seat.h"
#include "sway/ipc-server.h"
#include "sway/output.h"
#include "sway/tree/arrange.h"
#include "sway/tree/container.h"
#include "sway/tree/desks.h"
#include "sway/tree/root.h"
#include "sway/tree/view.h"
#include "sway/tree/workspace.h"
#include "sway/xdg_session_management_v1.h"
#include "xdg-session-management-v1-protocol.h"

#define SESSION_MANAGER_VERSION 1
#define MAX_SESSIONS 64
#define MAX_TOPLEVELS 256
#define MAX_RENAMES 256
// Toplevels of a session that leave within this time of each other are
// remembered as they were laid out when the first of them left, so windows
// an application closes one by one on exit keep their order.
#define LEAVE_BATCH_MSEC 2000

// Where a view was, as the chain of its ancestors. Containers are named by
// node id, which sway never reuses.
struct placement_level {
	size_t parent_id; // 0 for the workspace
	size_t branch_id; // the child of the parent that holds the view
	size_t *siblings; // the children of the parent, branch_id among them
	int sibling_count;
	char *desk_name; // manual name of the branch if it is a desk
};

struct placement {
	char *workspace;
	char *output; // of the workspace, NULL if it had none
	bool floating;
	double x, y, width, height;
	list_t *levels; // struct placement_level, from the view's parent up
};

// A container that replaced a remembered one: a restored view or a desk
// recreated around it
struct id_rename {
	size_t from, to;
};

struct session {
	struct wl_list link;
	char *id;
	struct wl_resource *resource; // NULL while no client uses the session
	list_t *toplevels; // struct session_toplevel
	list_t *renames; // struct id_rename
	uint32_t snapshot_serial;
	uint32_t last_leave_msec;
	uint64_t last_used;
};

struct session_toplevel {
	struct session *session;
	char *name;
	struct placement *placement;
	uint32_t snapshot_serial;
	uint64_t last_used;

	// Set while a toplevel is bound to the name
	struct wl_resource *resource;
	struct wlr_xdg_toplevel *xdg_toplevel;
	struct sway_view *view;
	bool send_restored;
	bool place;
	struct wl_listener toplevel_destroy;
	struct wl_listener surface_commit;
};

static struct wl_list sessions;
static uint64_t use_counter;

static void placement_destroy(struct placement *placement) {
	if (!placement) {
		return;
	}
	for (int i = 0; i < placement->levels->length; i++) {
		struct placement_level *level = placement->levels->items[i];
		free(level->siblings);
		free(level->desk_name);
		free(level);
	}
	list_free(placement->levels);
	free(placement->workspace);
	free(placement->output);
	free(placement);
}

static struct placement *placement_create(struct sway_container *con) {
	struct sway_workspace *ws = con->pending.workspace;
	if (!ws) {
		return NULL;
	}
	struct placement *placement = calloc(1, sizeof(*placement));
	if (!placement) {
		return NULL;
	}
	placement->workspace = strdup(ws->name);
	if (ws->output) {
		placement->output = strdup(ws->output->wlr_output->name);
	}
	placement->levels = create_list();
	if (container_is_floating(con)) {
		placement->floating = true;
		placement->x = con->pending.x;
		placement->y = con->pending.y;
		placement->width = con->pending.width;
		placement->height = con->pending.height;
		return placement;
	}
	for (struct sway_container *child = con; child;
			child = child->pending.parent) {
		struct sway_container *parent = child->pending.parent;
		list_t *children = parent ? parent->pending.children :
			container_is_floating(child) ? ws->floating : ws->tiling;
		struct placement_level *level = calloc(1, sizeof(*level));
		if (!level) {
			break;
		}
		level->parent_id = parent ? parent->node.id : 0;
		level->branch_id = child->node.id;
		level->siblings = calloc(children->length, sizeof(size_t));
		if (level->siblings) {
			level->sibling_count = children->length;
			for (int i = 0; i < children->length; i++) {
				struct sway_container *sibling = children->items[i];
				level->siblings[i] = sibling->node.id;
			}
		}
		if (container_is_desk(child) && child->desk_name) {
			level->desk_name = strdup(child->desk_name);
		}
		list_add(placement->levels, level);
	}
	return placement;
}

static size_t session_translate(struct session *session, size_t id) {
	for (int step = 0; step < MAX_RENAMES; step++) {
		bool renamed = false;
		for (int i = session->renames->length - 1; i >= 0; i--) {
			struct id_rename *rename = session->renames->items[i];
			if (rename->from == id) {
				id = rename->to;
				renamed = true;
				break;
			}
		}
		if (!renamed) {
			break;
		}
	}
	return id;
}

static void session_add_rename(struct session *session, size_t from,
		size_t to) {
	if (from == to) {
		return;
	}
	if (session->renames->length >= MAX_RENAMES) {
		free(session->renames->items[0]);
		list_del(session->renames, 0);
	}
	struct id_rename *rename = malloc(sizeof(*rename));
	if (rename) {
		rename->from = from;
		rename->to = to;
		list_add(session->renames, rename);
	}
}

static bool has_node_id(struct sway_container *con, void *data) {
	return con->node.id == *(size_t *)data;
}

static struct sway_container *find_container(struct session *session,
		size_t id) {
	id = session_translate(session, id);
	struct sway_container *con = root_find_container(has_node_id, &id);
	if (!con || con->view || con->node.destroying ||
			!con->pending.workspace) {
		return NULL;
	}
	return con;
}

static int find_child(list_t *children, size_t id) {
	for (int i = 0; i < children->length; i++) {
		struct sway_container *child = children->items[i];
		if (child->node.id == id) {
			return i;
		}
	}
	return -1;
}

// Where to insert the branch among the current children: right after the
// nearest remembered sibling on its left that still exists, else right
// before the nearest one on its right.
static int placement_index(struct session *session,
		struct placement_level *level, list_t *children) {
	int self = level->sibling_count;
	for (int i = 0; i < level->sibling_count; i++) {
		if (level->siblings[i] == level->branch_id) {
			self = i;
			break;
		}
	}
	for (int i = self - 1; i >= 0; i--) {
		int index = find_child(children,
			session_translate(session, level->siblings[i]));
		if (index >= 0) {
			return index + 1;
		}
	}
	for (int i = self + 1; i < level->sibling_count; i++) {
		int index = find_child(children,
			session_translate(session, level->siblings[i]));
		if (index >= 0) {
			return index;
		}
	}
	return self < children->length ? self : children->length;
}

static bool view_is_mapped(struct sway_view *view) {
	return view->surface && view->container &&
		!view->container->node.destroying;
}

static void toplevel_snapshot(struct session_toplevel *toplevel) {
	if (!toplevel->view || !view_is_mapped(toplevel->view)) {
		return;
	}
	struct placement *placement = placement_create(toplevel->view->container);
	if (!placement) {
		return;
	}
	placement_destroy(toplevel->placement);
	toplevel->placement = placement;
	toplevel->snapshot_serial = toplevel->session->snapshot_serial;
	toplevel->last_used = ++use_counter;
}

static void toplevel_leave(struct session_toplevel *toplevel) {
	struct session *session = toplevel->session;
	uint32_t now = get_current_time_in_msec();
	if (session->snapshot_serial == 0 ||
			now - session->last_leave_msec > LEAVE_BATCH_MSEC) {
		session->snapshot_serial++;
		for (int i = 0; i < session->toplevels->length; i++) {
			toplevel_snapshot(session->toplevels->items[i]);
		}
	} else if (toplevel->snapshot_serial != session->snapshot_serial) {
		toplevel_snapshot(toplevel);
	}
	session->last_leave_msec = now;
}

static void toplevel_unbind(struct session_toplevel *toplevel) {
	if (!toplevel->resource) {
		return;
	}
	wl_list_remove(&toplevel->toplevel_destroy.link);
	if (toplevel->send_restored) {
		wl_list_remove(&toplevel->surface_commit.link);
	}
	wl_resource_set_user_data(toplevel->resource, NULL);
	toplevel->resource = NULL;
	toplevel->xdg_toplevel = NULL;
	toplevel->view = NULL;
	toplevel->send_restored = false;
	toplevel->place = false;
}

static void toplevel_free(struct session_toplevel *toplevel) {
	toplevel_unbind(toplevel);
	placement_destroy(toplevel->placement);
	free(toplevel->name);
	free(toplevel);
}

static struct session_toplevel *session_find_toplevel(struct session *session,
		const char *name) {
	for (int i = 0; i < session->toplevels->length; i++) {
		struct session_toplevel *toplevel = session->toplevels->items[i];
		if (strcmp(toplevel->name, name) == 0) {
			return toplevel;
		}
	}
	return NULL;
}

static void session_remove_toplevel(struct session *session,
		struct session_toplevel *toplevel) {
	int index = list_find(session->toplevels, toplevel);
	if (index >= 0) {
		list_del(session->toplevels, index);
	}
	toplevel_free(toplevel);
}

static struct session_toplevel *toplevel_from_view(struct sway_view *view) {
	struct session *session;
	wl_list_for_each(session, &sessions, link) {
		for (int i = 0; i < session->toplevels->length; i++) {
			struct session_toplevel *toplevel = session->toplevels->items[i];
			if (toplevel->resource && toplevel->view == view) {
				return toplevel;
			}
		}
	}
	return NULL;
}

static bool toplevel_is_bound(struct wlr_xdg_toplevel *xdg_toplevel) {
	struct session *session;
	wl_list_for_each(session, &sessions, link) {
		for (int i = 0; i < session->toplevels->length; i++) {
			struct session_toplevel *toplevel = session->toplevels->items[i];
			if (toplevel->resource && toplevel->xdg_toplevel == xdg_toplevel) {
				return true;
			}
		}
	}
	return false;
}

static void session_release(struct session *session) {
	for (int i = 0; i < session->toplevels->length; i++) {
		struct session_toplevel *toplevel = session->toplevels->items[i];
		if (toplevel->resource) {
			toplevel_leave(toplevel);
			toplevel_unbind(toplevel);
		}
	}
	if (session->resource) {
		wl_resource_set_user_data(session->resource, NULL);
		session->resource = NULL;
	}
}

static void session_destroy(struct session *session) {
	session_release(session);
	for (int i = 0; i < session->toplevels->length; i++) {
		toplevel_free(session->toplevels->items[i]);
	}
	list_free(session->toplevels);
	list_free_items_and_destroy(session->renames);
	wl_list_remove(&session->link);
	free(session->id);
	free(session);
}

static struct session *session_find(const char *id) {
	struct session *session;
	wl_list_for_each(session, &sessions, link) {
		if (strcmp(session->id, id) == 0) {
			return session;
		}
	}
	return NULL;
}

static char *generate_session_id(void) {
	uint8_t bytes[16];
	if (getrandom(bytes, sizeof(bytes), 0) != sizeof(bytes)) {
		return NULL;
	}
	char *id = malloc(sizeof(bytes) * 2 + 1);
	if (!id) {
		return NULL;
	}
	for (size_t i = 0; i < sizeof(bytes); i++) {
		snprintf(id + 2 * i, 3, "%02x", bytes[i]);
	}
	return id;
}

static struct session *session_create(void) {
	int count = wl_list_length(&sessions);
	while (count >= MAX_SESSIONS) {
		struct session *oldest = NULL, *session;
		wl_list_for_each(session, &sessions, link) {
			if (!session->resource &&
					(!oldest || session->last_used < oldest->last_used)) {
				oldest = session;
			}
		}
		if (!oldest) {
			break;
		}
		session_destroy(oldest);
		count--;
	}

	struct session *session = calloc(1, sizeof(*session));
	if (!session) {
		return NULL;
	}
	session->id = generate_session_id();
	if (!session->id) {
		free(session);
		return NULL;
	}
	session->toplevels = create_list();
	session->renames = create_list();
	wl_list_insert(&sessions, &session->link);
	return session;
}

static struct session_toplevel *toplevel_create(struct session *session,
		const char *name) {
	if (session->toplevels->length >= MAX_TOPLEVELS) {
		struct session_toplevel *oldest = NULL;
		for (int i = 0; i < session->toplevels->length; i++) {
			struct session_toplevel *toplevel = session->toplevels->items[i];
			if (!toplevel->resource &&
					(!oldest || toplevel->last_used < oldest->last_used)) {
				oldest = toplevel;
			}
		}
		if (oldest) {
			session_remove_toplevel(session, oldest);
		}
	}
	struct session_toplevel *toplevel = calloc(1, sizeof(*toplevel));
	if (!toplevel) {
		return NULL;
	}
	toplevel->session = session;
	toplevel->name = strdup(name);
	toplevel->last_used = ++use_counter;
	list_add(session->toplevels, toplevel);
	return toplevel;
}

static void toplevel_handle_destroy(struct wl_listener *listener, void *data) {
	struct session_toplevel *toplevel =
		wl_container_of(listener, toplevel, toplevel_destroy);
	// wlroots unmaps the surface before it destroys the toplevel, so there
	// is nothing left to remember, and the view may be gone already
	toplevel_unbind(toplevel);
}

static void toplevel_handle_surface_commit(struct wl_listener *listener,
		void *data) {
	struct session_toplevel *toplevel =
		wl_container_of(listener, toplevel, surface_commit);
	if (!toplevel->xdg_toplevel->base->initial_commit) {
		return;
	}
	// The configure for the initial commit goes out from an idle callback,
	// after this event
	xdg_toplevel_session_v1_send_restored(toplevel->resource);
	wl_list_remove(&toplevel->surface_commit.link);
	toplevel->send_restored = false;
}

static void toplevel_session_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void toplevel_session_handle_rename(struct wl_client *client,
		struct wl_resource *resource, const char *name) {
	struct session_toplevel *toplevel = wl_resource_get_user_data(resource);
	if (!toplevel || strcmp(toplevel->name, name) == 0) {
		return;
	}
	struct session *session = toplevel->session;
	struct session_toplevel *other = session_find_toplevel(session, name);
	if (other && other->resource) {
		wl_resource_post_error(session->resource,
			XDG_SESSION_V1_ERROR_NAME_IN_USE,
			"toplevel name '%s' is in use", name);
		return;
	}
	if (other) {
		session_remove_toplevel(session, other);
	}
	char *new_name = strdup(name);
	if (!new_name) {
		wl_client_post_no_memory(client);
		return;
	}
	free(toplevel->name);
	toplevel->name = new_name;
}

static const struct xdg_toplevel_session_v1_interface toplevel_session_impl = {
	.destroy = toplevel_session_handle_destroy,
	.rename = toplevel_session_handle_rename,
};

static void toplevel_session_handle_resource_destroy(
		struct wl_resource *resource) {
	struct session_toplevel *toplevel = wl_resource_get_user_data(resource);
	if (!toplevel) {
		return;
	}
	toplevel_leave(toplevel);
	toplevel_unbind(toplevel);
}

static void restore_desk_name(struct sway_container *desk, const char *name) {
	if (!name || !container_is_desk(desk) || desk->desk_name) {
		return;
	}
	desk->desk_name = strdup(name);
	container_update_representation(desk);
}

// A workspace goes away with the last window on it unless it is visible, so
// it is created again, on the same output if that is still enabled
static struct sway_workspace *placement_workspace(struct placement *placement) {
	struct sway_workspace *ws = workspace_by_name(placement->workspace);
	if (ws) {
		return ws;
	}
	struct sway_output *output = placement->output ?
		output_by_name_or_id(placement->output) : NULL;
	if (output && !output->enabled) {
		output = NULL;
	}
	return workspace_create(output, placement->workspace);
}

struct placement_target {
	int level;
	struct sway_container *parent; // NULL for the workspace
	struct sway_workspace *workspace;
};

// The nearest remembered ancestor that still exists
static bool placement_find_target(struct session *session,
		struct placement *placement, struct placement_target *target) {
	for (int i = 0; i < placement->levels->length; i++) {
		struct placement_level *level = placement->levels->items[i];
		if (level->parent_id == 0) {
			struct sway_workspace *ws = placement_workspace(placement);
			if (!ws) {
				return false;
			}
			*target = (struct placement_target){ .level = i, .workspace = ws };
			return true;
		}
		struct sway_container *parent =
			find_container(session, level->parent_id);
		if (parent) {
			*target = (struct placement_target){ .level = i, .parent = parent };
			return true;
		}
	}
	return false;
}

static void placement_insert(struct session *session,
		struct placement *placement, struct placement_target *target,
		struct sway_container *con) {
	struct placement_level *level = placement->levels->items[target->level];
	// The container that took the place of the branch when it is gone:
	// the workspace layout or a desks container wraps the view
	struct sway_container *wrapper = NULL;
	if (target->workspace) {
		struct sway_workspace *ws = target->workspace;
		struct sway_container *top = workspace_insert_tiling(ws, con,
			placement_index(session, level, ws->tiling));
		if (top != con) {
			wrapper = top;
		}
	} else {
		struct sway_container *parent = target->parent;
		container_insert_child(parent, con,
			placement_index(session, level, parent->pending.children));
		if (con->pending.parent != parent) {
			wrapper = con->pending.parent;
		}
	}
	if (target->level > 0 && wrapper) {
		session_add_rename(session, level->branch_id, wrapper->node.id);
		restore_desk_name(wrapper, level->desk_name);
		if (container_is_desk(wrapper)) {
			ipc_event_desk(wrapper, "new");
		}
	}
	struct placement_level *first = placement->levels->items[0];
	session_add_rename(session, first->branch_id, con->node.id);
}

static void toplevel_relocate(struct session_toplevel *toplevel) {
	struct sway_view *view = toplevel->view;
	struct placement *placement = toplevel->placement;
	if (!view || !view_is_mapped(view) || placement->floating) {
		return;
	}
	struct sway_container *con = view->container;
	struct sway_workspace *old_ws = con->pending.workspace;
	if (!old_ws || container_is_floating(con) ||
			con->pending.fullscreen_mode != FULLSCREEN_NONE) {
		return;
	}
	struct placement_target target;
	if (!placement_find_target(toplevel->session, placement, &target)) {
		return;
	}
	struct sway_container *old_parent = con->pending.parent;
	struct sway_seat *seat = input_manager_current_seat();
	bool had_focus = seat_get_focus(seat) == &con->node;

	container_detach(con);
	placement_insert(toplevel->session, placement, &target, con);

	// The window took focus when it was shown in the wrong place; give it
	// back to where the user was
	if (had_focus) {
		struct sway_node *node = old_parent && !old_parent->node.destroying ?
			&old_parent->node : &old_ws->node;
		struct sway_node *focus = seat_get_focus_inactive(seat, node);
		if (focus && focus != &con->node) {
			seat_set_focus(seat, focus);
		}
	}
	if (old_parent) {
		container_reap_empty(old_parent);
	} else {
		workspace_consider_destroy(old_ws);
	}
	desks_schedule_sweep();
	if (!old_ws->node.destroying) {
		arrange_workspace(old_ws);
	}
	if (con->pending.workspace && con->pending.workspace != old_ws) {
		arrange_workspace(con->pending.workspace);
	}
	ipc_event_window(con, "move");
	transaction_commit_dirty();
}

static void session_bind_toplevel(struct wl_client *client,
		struct wl_resource *session_resource, uint32_t id,
		struct wl_resource *toplevel_resource, const char *name, bool restore) {
	struct wl_resource *resource = wl_resource_create(client,
		&xdg_toplevel_session_v1_interface,
		wl_resource_get_version(session_resource), id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &toplevel_session_impl, NULL,
		toplevel_session_handle_resource_destroy);

	struct session *session = wl_resource_get_user_data(session_resource);
	struct wlr_xdg_toplevel *xdg_toplevel =
		wlr_xdg_toplevel_from_resource(toplevel_resource);
	if (!session || !xdg_toplevel) {
		return;
	}
	if (toplevel_is_bound(xdg_toplevel)) {
		wl_resource_post_error(session_resource,
			XDG_SESSION_V1_ERROR_ALREADY_ADDED, "toplevel was already added");
		return;
	}
	struct session_toplevel *toplevel = session_find_toplevel(session, name);
	if (toplevel && toplevel->resource) {
		wl_resource_post_error(session_resource,
			XDG_SESSION_V1_ERROR_NAME_IN_USE,
			"toplevel name '%s' is in use", name);
		return;
	}
	if (!toplevel) {
		toplevel = toplevel_create(session, name);
		if (!toplevel) {
			wl_client_post_no_memory(client);
			return;
		}
	}

	toplevel->resource = resource;
	toplevel->xdg_toplevel = xdg_toplevel;
	toplevel->view = view_from_wlr_xdg_surface(xdg_toplevel->base);
	toplevel->last_used = ++use_counter;
	wl_resource_set_user_data(resource, toplevel);
	toplevel->toplevel_destroy.notify = toplevel_handle_destroy;
	wl_signal_add(&xdg_toplevel->events.destroy, &toplevel->toplevel_destroy);

	if (!toplevel->placement) {
		return;
	}
	// The protocol makes add_toplevel with a remembered name an error.
	// Firefox sends it for windows it shows before it restores them, so a
	// remembered name brings the window back to its place either way, only
	// without the restored event.
	if (xdg_toplevel->base->initialized) {
		toplevel_relocate(toplevel);
		return;
	}
	toplevel->place = true;
	if (!restore) {
		return;
	}
	toplevel->send_restored = true;
	toplevel->surface_commit.notify = toplevel_handle_surface_commit;
	wl_signal_add(&xdg_toplevel->base->surface->events.commit,
		&toplevel->surface_commit);
}

static void session_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void session_handle_remove(struct wl_client *client,
		struct wl_resource *resource) {
	struct session *session = wl_resource_get_user_data(resource);
	if (session) {
		session_destroy(session);
	}
	wl_resource_destroy(resource);
}

static void session_handle_add_toplevel(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *toplevel, const char *name) {
	session_bind_toplevel(client, resource, id, toplevel, name, false);
}

static void session_handle_restore_toplevel(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *toplevel, const char *name) {
	session_bind_toplevel(client, resource, id, toplevel, name, true);
}

static void session_handle_remove_toplevel(struct wl_client *client,
		struct wl_resource *resource, const char *name) {
	struct session *session = wl_resource_get_user_data(resource);
	if (!session) {
		return;
	}
	struct session_toplevel *toplevel = session_find_toplevel(session, name);
	if (toplevel) {
		session_remove_toplevel(session, toplevel);
	}
}

static const struct xdg_session_v1_interface session_impl = {
	.destroy = session_handle_destroy,
	.remove = session_handle_remove,
	.add_toplevel = session_handle_add_toplevel,
	.restore_toplevel = session_handle_restore_toplevel,
	.remove_toplevel = session_handle_remove_toplevel,
};

static void session_handle_resource_destroy(struct wl_resource *resource) {
	struct session *session = wl_resource_get_user_data(resource);
	if (session) {
		session_release(session);
	}
}

static void manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void manager_handle_get_session(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id, uint32_t reason,
		const char *session_id) {
	if (reason < XDG_SESSION_MANAGER_V1_REASON_LAUNCH ||
			reason > XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE) {
		wl_resource_post_error(manager_resource,
			XDG_SESSION_MANAGER_V1_ERROR_INVALID_REASON,
			"invalid reason %u", reason);
		return;
	}

	struct session *session = session_id ? session_find(session_id) : NULL;
	if (session && session->resource) {
		if (wl_resource_get_client(session->resource) == client) {
			wl_resource_post_error(manager_resource,
				XDG_SESSION_MANAGER_V1_ERROR_IN_USE,
				"session '%s' is in use", session_id);
			return;
		}
		xdg_session_v1_send_replaced(session->resource);
		session_release(session);
	}

	struct wl_resource *resource = wl_resource_create(client,
		&xdg_session_v1_interface, wl_resource_get_version(manager_resource),
		id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &session_impl, NULL,
		session_handle_resource_destroy);

	bool created = false;
	if (!session) {
		session = session_create();
		if (!session) {
			wl_client_post_no_memory(client);
			return;
		}
		created = true;
	}
	session->resource = resource;
	session->last_used = ++use_counter;
	wl_resource_set_user_data(resource, session);
	if (created) {
		xdg_session_v1_send_created(resource, session->id);
	} else {
		xdg_session_v1_send_restored(resource);
	}
}

static const struct xdg_session_manager_v1_interface manager_impl = {
	.destroy = manager_handle_destroy,
	.get_session = manager_handle_get_session,
};

static void manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
		&xdg_session_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, NULL, NULL);
}

bool xdg_session_manager_v1_create(struct wl_display *display) {
	wl_list_init(&sessions);
	return wl_global_create(display, &xdg_session_manager_v1_interface,
		SESSION_MANAGER_VERSION, NULL, manager_bind) != NULL;
}

bool xdg_session_place_view(struct sway_view *view) {
	struct session_toplevel *toplevel = toplevel_from_view(view);
	if (!toplevel || !toplevel->place) {
		return false;
	}
	toplevel->place = false;
	struct placement *placement = toplevel->placement;
	if (!placement) {
		return false;
	}
	if (placement->floating) {
		struct sway_workspace *ws = placement_workspace(placement);
		if (!ws) {
			return false;
		}
		workspace_add_tiling(ws, view->container);
		return true;
	}
	struct placement_target target;
	if (!placement_find_target(toplevel->session, placement, &target)) {
		return false;
	}
	placement_insert(toplevel->session, placement, &target, view->container);
	return true;
}

void xdg_session_restore_floating(struct sway_view *view) {
	struct session_toplevel *toplevel = toplevel_from_view(view);
	if (!toplevel || !toplevel->placement || !toplevel->placement->floating) {
		return;
	}
	struct placement *placement = toplevel->placement;
	struct sway_container *con = view->container;
	if (!con->pending.workspace) {
		return;
	}
	container_set_floating(con, true);
	double width_change = placement->width - con->pending.width;
	double height_change = placement->height - con->pending.height;
	con->pending.width += width_change;
	con->pending.height += height_change;
	con->pending.content_width += width_change;
	con->pending.content_height += height_change;
	container_floating_move_to(con, placement->x, placement->y);
}

void xdg_session_handle_unmap(struct sway_view *view) {
	struct session_toplevel *toplevel = toplevel_from_view(view);
	if (toplevel) {
		toplevel_leave(toplevel);
	}
}
