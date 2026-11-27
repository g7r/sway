#include <errno.h>
#include <fcntl.h>
#include <json.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_xdg_shell.h>
#include "list.h"
#include "log.h"
#include "stringop.h"
#include "util.h"
#include "sway/desktop/transaction.h"
#include "sway/input/input-manager.h"
#include "sway/input/seat.h"
#include "sway/ipc-server.h"
#include "sway/output.h"
#include "sway/tree/arrange.h"
#include "sway/tree/container.h"
#include "sway/tree/desks.h"
#include "sway/tree/props.h"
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
#define SAVE_DELAY_MSEC 2000
#define SNAPSHOT_INTERVAL_MSEC 60000
#define STATE_VERSION 1
// Hidden from titles by the leading underscore. Whatever recreates desks
// after a restart of sway with their properties brings it back too.
#define DESK_ID_PROP "_id"
#define TOPLEVEL_KEY "toplevel:"
#define DESK_KEY "desk:"

// A child of a remembered container. Node ids name containers while sway
// runs, which never reuses them; keys also outlive a restart of sway.
struct placement_sibling {
	size_t id; // 0 if unknown
	char *key; // TOPLEVEL_KEY and a name in the session, DESK_KEY and an _id
};

struct placement_prop {
	char *key;
	char *value;
};

struct placement_level {
	bool workspace; // the parent is the workspace
	size_t parent_id; // 0 if unknown
	int self; // the sibling that holds the view
	struct placement_sibling *siblings;
	int sibling_count;
	// What it takes to make the desk again if the branch is a desk
	bool desk;
	char *desk_name; // manual name
	list_t *desk_props; // struct placement_prop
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
static struct wl_event_source *save_timer;
static struct wl_event_source *snapshot_timer;
static bool save_pending;
static bool finished;

static void store_changed(void);

static char *generate_id(void) {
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

static bool view_is_mapped(struct sway_view *view) {
	return view->surface && view->container &&
		!view->container->node.destroying;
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

static void placement_level_destroy(struct placement_level *level) {
	for (int i = 0; i < level->sibling_count; i++) {
		free(level->siblings[i].key);
	}
	free(level->siblings);
	free(level->desk_name);
	if (level->desk_props) {
		for (int i = 0; i < level->desk_props->length; i++) {
			struct placement_prop *prop = level->desk_props->items[i];
			free(prop->key);
			free(prop->value);
			free(prop);
		}
		list_free(level->desk_props);
	}
	free(level);
}

static void placement_destroy(struct placement *placement) {
	if (!placement) {
		return;
	}
	for (int i = 0; i < placement->levels->length; i++) {
		placement_level_destroy(placement->levels->items[i]);
	}
	list_free(placement->levels);
	free(placement->workspace);
	free(placement->output);
	free(placement);
}

static void desk_ensure_id(struct sway_container *desk) {
	if (container_get_prop(desk, DESK_ID_PROP)) {
		return;
	}
	char *id = generate_id();
	if (id && container_set_prop(desk, DESK_ID_PROP, id)) {
		container_prop_changed(desk, DESK_ID_PROP);
	}
	free(id);
}

static char *container_key(struct session *session,
		struct sway_container *con) {
	if (con->view) {
		struct session_toplevel *toplevel = toplevel_from_view(con->view);
		return toplevel && toplevel->session == session ?
			format_str(TOPLEVEL_KEY "%s", toplevel->name) : NULL;
	}
	const char *id = container_get_prop(con, DESK_ID_PROP);
	return container_is_desk(con) && id ? format_str(DESK_KEY "%s", id) : NULL;
}

static bool container_has_key(struct session *session,
		struct sway_container *con, const char *key) {
	char *own = container_key(session, con);
	bool match = own && strcmp(own, key) == 0;
	free(own);
	return match;
}

static list_t *copy_props(struct sway_container *con) {
	list_t *props = create_list();
	for (int i = 0; con->props && i < con->props->length; i++) {
		struct sway_container_prop *prop = con->props->items[i];
		struct placement_prop *copy = calloc(1, sizeof(*copy));
		if (copy) {
			copy->key = strdup(prop->key);
			copy->value = strdup(prop->value);
			list_add(props, copy);
		}
	}
	return props;
}

static struct placement *placement_create(struct session *session,
		struct sway_container *con) {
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
		level->workspace = !parent;
		level->parent_id = parent ? parent->node.id : 0;
		if (parent && container_is_desks(parent)) {
			// Ids of the other desks keep the order of the desks
			for (int i = 0; i < children->length; i++) {
				desk_ensure_id(children->items[i]);
			}
		}
		if (container_is_desk(child)) {
			level->desk = true;
			level->desk_name = child->desk_name ? strdup(child->desk_name) : NULL;
			level->desk_props = copy_props(child);
		}
		level->siblings = calloc(children->length, sizeof(*level->siblings));
		if (level->siblings) {
			level->sibling_count = children->length;
		}
		level->self = level->sibling_count;
		for (int i = 0; i < level->sibling_count; i++) {
			struct sway_container *sibling = children->items[i];
			level->siblings[i].id = sibling->node.id;
			level->siblings[i].key = container_key(session, sibling);
			if (sibling == child) {
				level->self = i;
			}
		}
		list_add(placement->levels, level);
	}
	return placement;
}

static json_object *placement_to_json(struct placement *placement) {
	json_object *obj = json_object_new_object();
	json_object_object_add(obj, "workspace",
		json_object_new_string(placement->workspace));
	if (placement->output) {
		json_object_object_add(obj, "output",
			json_object_new_string(placement->output));
	}
	if (placement->floating) {
		json_object_object_add(obj, "floating", json_object_new_boolean(true));
		json_object_object_add(obj, "x", json_object_new_double(placement->x));
		json_object_object_add(obj, "y", json_object_new_double(placement->y));
		json_object_object_add(obj, "width",
			json_object_new_double(placement->width));
		json_object_object_add(obj, "height",
			json_object_new_double(placement->height));
	}
	json_object *levels = json_object_new_array();
	for (int i = 0; i < placement->levels->length; i++) {
		struct placement_level *level = placement->levels->items[i];
		json_object *level_obj = json_object_new_object();
		json_object_object_add(level_obj, "workspace",
			json_object_new_boolean(level->workspace));
		json_object_object_add(level_obj, "self",
			json_object_new_int(level->self));
		json_object *siblings = json_object_new_array();
		for (int j = 0; j < level->sibling_count; j++) {
			const char *key = level->siblings[j].key;
			json_object_array_add(siblings,
				key ? json_object_new_string(key) : NULL);
		}
		json_object_object_add(level_obj, "siblings", siblings);
		if (level->desk) {
			json_object *desk = json_object_new_object();
			if (level->desk_name) {
				json_object_object_add(desk, "name",
					json_object_new_string(level->desk_name));
			}
			json_object *props = json_object_new_object();
			for (int j = 0; j < level->desk_props->length; j++) {
				struct placement_prop *prop = level->desk_props->items[j];
				json_object_object_add(props, prop->key,
					json_object_new_string(prop->value));
			}
			json_object_object_add(desk, "props", props);
			json_object_object_add(level_obj, "desk", desk);
		}
		json_object_array_add(levels, level_obj);
	}
	json_object_object_add(obj, "levels", levels);
	return obj;
}

static const char *json_string_field(json_object *obj, const char *key) {
	json_object *value;
	if (!json_object_object_get_ex(obj, key, &value) ||
			!json_object_is_type(value, json_type_string)) {
		return NULL;
	}
	return json_object_get_string(value);
}

static double json_double_field(json_object *obj, const char *key) {
	json_object *value;
	return json_object_object_get_ex(obj, key, &value) ?
		json_object_get_double(value) : 0;
}

static bool json_bool_field(json_object *obj, const char *key) {
	json_object *value;
	return json_object_object_get_ex(obj, key, &value) &&
		json_object_get_boolean(value);
}

static struct placement_level *placement_level_from_json(json_object *obj) {
	json_object *siblings;
	if (!json_object_is_type(obj, json_type_object) ||
			!json_object_object_get_ex(obj, "siblings", &siblings) ||
			!json_object_is_type(siblings, json_type_array)) {
		return NULL;
	}
	struct placement_level *level = calloc(1, sizeof(*level));
	if (!level) {
		return NULL;
	}
	level->workspace = json_bool_field(obj, "workspace");
	int count = json_object_array_length(siblings);
	level->siblings = calloc(count, sizeof(*level->siblings));
	if (level->siblings) {
		level->sibling_count = count;
	}
	for (int i = 0; i < level->sibling_count; i++) {
		json_object *key = json_object_array_get_idx(siblings, i);
		if (json_object_is_type(key, json_type_string)) {
			level->siblings[i].key = strdup(json_object_get_string(key));
		}
	}
	json_object *self;
	level->self = json_object_object_get_ex(obj, "self", &self) ?
		json_object_get_int(self) : level->sibling_count;
	if (level->self < 0 || level->self > level->sibling_count) {
		level->self = level->sibling_count;
	}
	json_object *desk;
	if (json_object_object_get_ex(obj, "desk", &desk) &&
			json_object_is_type(desk, json_type_object)) {
		level->desk = true;
		const char *name = json_string_field(desk, "name");
		level->desk_name = name ? strdup(name) : NULL;
		level->desk_props = create_list();
		json_object *props;
		if (json_object_object_get_ex(desk, "props", &props) &&
				json_object_is_type(props, json_type_object)) {
			json_object_object_foreach(props, key, value) {
				struct placement_prop *prop = calloc(1, sizeof(*prop));
				if (prop && json_object_is_type(value, json_type_string)) {
					prop->key = strdup(key);
					prop->value = strdup(json_object_get_string(value));
					list_add(level->desk_props, prop);
				} else {
					free(prop);
				}
			}
		}
	}
	return level;
}

static struct placement *placement_from_json(json_object *obj) {
	const char *workspace = json_string_field(obj, "workspace");
	json_object *levels;
	if (!workspace || !json_object_object_get_ex(obj, "levels", &levels) ||
			!json_object_is_type(levels, json_type_array)) {
		return NULL;
	}
	struct placement *placement = calloc(1, sizeof(*placement));
	if (!placement) {
		return NULL;
	}
	placement->workspace = strdup(workspace);
	const char *output = json_string_field(obj, "output");
	placement->output = output ? strdup(output) : NULL;
	placement->floating = json_bool_field(obj, "floating");
	placement->x = json_double_field(obj, "x");
	placement->y = json_double_field(obj, "y");
	placement->width = json_double_field(obj, "width");
	placement->height = json_double_field(obj, "height");
	placement->levels = create_list();
	for (size_t i = 0; i < json_object_array_length(levels); i++) {
		struct placement_level *level =
			placement_level_from_json(json_object_array_get_idx(levels, i));
		if (!level) {
			placement_destroy(placement);
			return NULL;
		}
		list_add(placement->levels, level);
	}
	return placement;
}

static bool placement_equal(struct placement *a, struct placement *b) {
	if (!a || !b) {
		return a == b;
	}
	json_object *a_obj = placement_to_json(a), *b_obj = placement_to_json(b);
	bool equal = strcmp(json_object_to_json_string(a_obj),
		json_object_to_json_string(b_obj)) == 0;
	json_object_put(a_obj);
	json_object_put(b_obj);
	return equal;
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
	if (from == 0 || from == to) {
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

static bool is_usable(struct sway_container *con) {
	return con && !con->view && !con->node.destroying &&
		con->pending.workspace;
}

static bool has_node_id(struct sway_container *con, void *data) {
	return con->node.id == *(size_t *)data;
}

static struct sway_container *find_container(struct session *session,
		size_t id) {
	if (id == 0) {
		return NULL;
	}
	id = session_translate(session, id);
	struct sway_container *con = root_find_container(has_node_id, &id);
	return is_usable(con) ? con : NULL;
}

static bool is_desk_with_id(struct sway_container *con, void *data) {
	const char *id = container_get_prop(con, DESK_ID_PROP);
	return container_is_desk(con) && id && strcmp(id, data) == 0;
}

static struct sway_container *find_desk(const char *key) {
	if (!key || strncmp(key, DESK_KEY, strlen(DESK_KEY)) != 0) {
		return NULL;
	}
	struct sway_container *desk = root_find_container(is_desk_with_id,
		(void *)(key + strlen(DESK_KEY)));
	return is_usable(desk) ? desk : NULL;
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

static int find_sibling(struct session *session, list_t *children,
		struct placement_sibling *sibling) {
	if (sibling->id) {
		int index = find_child(children,
			session_translate(session, sibling->id));
		if (index >= 0) {
			return index;
		}
	}
	for (int i = 0; sibling->key && i < children->length; i++) {
		if (container_has_key(session, children->items[i], sibling->key)) {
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
	for (int i = level->self - 1; i >= 0; i--) {
		int index = find_sibling(session, children, &level->siblings[i]);
		if (index >= 0) {
			return index + 1;
		}
	}
	for (int i = level->self + 1; i < level->sibling_count; i++) {
		int index = find_sibling(session, children, &level->siblings[i]);
		if (index >= 0) {
			return index;
		}
	}
	return level->self < children->length ? level->self : children->length;
}

static void toplevel_snapshot(struct session_toplevel *toplevel) {
	if (!toplevel->view || !view_is_mapped(toplevel->view)) {
		return;
	}
	struct placement *placement =
		placement_create(toplevel->session, toplevel->view->container);
	if (!placement) {
		return;
	}
	if (!placement_equal(placement, toplevel->placement)) {
		store_changed();
	}
	placement_destroy(toplevel->placement);
	toplevel->placement = placement;
	toplevel->snapshot_serial = toplevel->session->snapshot_serial;
	toplevel->last_used = ++use_counter;
}

static bool session_leaving(struct session *session, uint32_t now) {
	return session->snapshot_serial != 0 &&
		now - session->last_leave_msec <= LEAVE_BATCH_MSEC;
}

static void toplevel_leave(struct session_toplevel *toplevel) {
	struct session *session = toplevel->session;
	uint32_t now = get_current_time_in_msec();
	if (!session_leaving(session, now)) {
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
	store_changed();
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
	store_changed();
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

static struct session *session_add(char *id, uint64_t last_used) {
	struct session *session = calloc(1, sizeof(*session));
	if (!session) {
		free(id);
		return NULL;
	}
	session->id = id;
	session->last_used = last_used;
	session->toplevels = create_list();
	session->renames = create_list();
	wl_list_insert(&sessions, &session->link);
	return session;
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
	char *id = generate_id();
	if (!id) {
		return NULL;
	}
	struct session *session = session_add(id, ++use_counter);
	store_changed();
	return session;
}

static struct session_toplevel *toplevel_add(struct session *session,
		const char *name, uint64_t last_used) {
	struct session_toplevel *toplevel = calloc(1, sizeof(*toplevel));
	if (!toplevel) {
		return NULL;
	}
	toplevel->session = session;
	toplevel->name = strdup(name);
	toplevel->last_used = last_used;
	list_add(session->toplevels, toplevel);
	return toplevel;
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
	struct session_toplevel *toplevel =
		toplevel_add(session, name, ++use_counter);
	store_changed();
	return toplevel;
}

static char *state_path(void) {
	const char *state_home = getenv("XDG_STATE_HOME");
	if (state_home && state_home[0] == '/') {
		return format_str("%s/sway/xdg-sessions.json", state_home);
	}
	const char *home = getenv("HOME");
	return home ? format_str("%s/.local/state/sway/xdg-sessions.json", home) :
		NULL;
}

static bool make_dirs(const char *path) {
	char *dir = strdup(path);
	if (!dir) {
		return false;
	}
	for (char *slash = strchr(dir + 1, '/'); slash;
			slash = strchr(slash + 1, '/')) {
		*slash = '\0';
		if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
			free(dir);
			return false;
		}
		*slash = '/';
	}
	free(dir);
	return true;
}

static json_object *store_to_json(void) {
	json_object *sessions_arr = json_object_new_array();
	struct session *session;
	wl_list_for_each_reverse(session, &sessions, link) {
		json_object *toplevels = json_object_new_array();
		for (int i = 0; i < session->toplevels->length; i++) {
			struct session_toplevel *toplevel = session->toplevels->items[i];
			json_object *obj = json_object_new_object();
			json_object_object_add(obj, "name",
				json_object_new_string(toplevel->name));
			json_object_object_add(obj, "last_used",
				json_object_new_int64(toplevel->last_used));
			if (toplevel->placement) {
				json_object_object_add(obj, "placement",
					placement_to_json(toplevel->placement));
			}
			json_object_array_add(toplevels, obj);
		}
		json_object *obj = json_object_new_object();
		json_object_object_add(obj, "id", json_object_new_string(session->id));
		json_object_object_add(obj, "last_used",
			json_object_new_int64(session->last_used));
		json_object_object_add(obj, "toplevels", toplevels);
		json_object_array_add(sessions_arr, obj);
	}
	json_object *root_obj = json_object_new_object();
	json_object_object_add(root_obj, "version",
		json_object_new_int(STATE_VERSION));
	json_object_object_add(root_obj, "sessions", sessions_arr);
	return root_obj;
}

static bool write_all(int fd, const char *data, size_t len) {
	while (len > 0) {
		ssize_t written = write(fd, data, len);
		if (written < 0) {
			if (errno == EINTR) {
				continue;
			}
			return false;
		}
		data += written;
		len -= written;
	}
	return true;
}

static void store_save(void) {
	char *path = state_path();
	if (!path) {
		return;
	}
	char *tmp_path = format_str("%s.tmp", path);
	json_object *obj = store_to_json();
	const char *text = json_object_to_json_string_ext(obj,
		JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED);
	int fd = -1;
	bool ok = tmp_path && make_dirs(path) &&
		(fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) >= 0 &&
		write_all(fd, text, strlen(text)) && write_all(fd, "\n", 1) &&
		fsync(fd) == 0;
	if (fd >= 0 && close(fd) != 0) {
		ok = false;
	}
	// The rename replaces the file whole, so a crash leaves the old or the
	// new state, never a partial one
	if (ok && rename(tmp_path, path) != 0) {
		ok = false;
	}
	if (!ok) {
		sway_log_errno(SWAY_ERROR, "Failed to save the XDG sessions to %s", path);
		if (tmp_path) {
			unlink(tmp_path);
		}
	}
	json_object_put(obj);
	free(tmp_path);
	free(path);
}

static bool store_load_session(json_object *obj) {
	const char *id = json_string_field(obj, "id");
	json_object *toplevels;
	if (!id || session_find(id) ||
			!json_object_object_get_ex(obj, "toplevels", &toplevels) ||
			!json_object_is_type(toplevels, json_type_array)) {
		return false;
	}
	uint64_t last_used = json_double_field(obj, "last_used");
	use_counter = last_used > use_counter ? last_used : use_counter;
	struct session *session = session_add(strdup(id), last_used);
	if (!session) {
		return false;
	}
	for (size_t i = 0; i < json_object_array_length(toplevels); i++) {
		json_object *toplevel_obj = json_object_array_get_idx(toplevels, i);
		const char *name = json_string_field(toplevel_obj, "name");
		if (!name || session_find_toplevel(session, name)) {
			return false;
		}
		last_used = json_double_field(toplevel_obj, "last_used");
		use_counter = last_used > use_counter ? last_used : use_counter;
		struct session_toplevel *toplevel =
			toplevel_add(session, name, last_used);
		json_object *placement;
		if (toplevel && json_object_object_get_ex(toplevel_obj, "placement",
				&placement)) {
			toplevel->placement = placement_from_json(placement);
			if (!toplevel->placement) {
				return false;
			}
		}
	}
	return true;
}

static void store_load(void) {
	char *path = state_path();
	if (!path || access(path, F_OK) != 0) {
		free(path);
		return;
	}
	json_object *obj = json_object_from_file(path);
	json_object *version, *sessions_arr;
	bool ok = obj &&
		json_object_object_get_ex(obj, "version", &version) &&
		json_object_get_int(version) == STATE_VERSION &&
		json_object_object_get_ex(obj, "sessions", &sessions_arr) &&
		json_object_is_type(sessions_arr, json_type_array);
	for (size_t i = 0; ok && i < json_object_array_length(sessions_arr); i++) {
		ok = store_load_session(json_object_array_get_idx(sessions_arr, i));
	}
	if (!ok) {
		char *bad_path = format_str("%s.bad", path);
		sway_log(SWAY_ERROR, "Ignoring unreadable XDG sessions in %s, "
			"moved to %s", path, bad_path);
		if (bad_path) {
			rename(path, bad_path);
		}
		free(bad_path);
		struct session *session, *tmp;
		wl_list_for_each_safe(session, tmp, &sessions, link) {
			session_destroy(session);
		}
	}
	json_object_put(obj);
	free(path);
}

static void store_changed(void) {
	if (finished || !save_timer || save_pending) {
		return;
	}
	save_pending = true;
	wl_event_source_timer_update(save_timer, SAVE_DELAY_MSEC);
}

static int handle_save_timer(void *data) {
	save_pending = false;
	store_save();
	return 0;
}

static int handle_snapshot_timer(void *data) {
	uint32_t now = get_current_time_in_msec();
	struct session *session;
	wl_list_for_each(session, &sessions, link) {
		if (session_leaving(session, now)) {
			continue;
		}
		for (int i = 0; i < session->toplevels->length; i++) {
			struct session_toplevel *toplevel = session->toplevels->items[i];
			if (toplevel->resource) {
				toplevel_snapshot(toplevel);
			}
		}
	}
	transaction_commit_dirty();
	wl_event_source_timer_update(snapshot_timer, SNAPSHOT_INTERVAL_MSEC);
	return 0;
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
	store_changed();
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

// The desks container of the workspace, as desk new makes it if there is none
static struct sway_container *placement_desks(struct placement *placement) {
	struct sway_workspace *ws = placement_workspace(placement);
	if (!ws) {
		return NULL;
	}
	struct sway_container *desks = workspace_find_desks(ws);
	if (!desks) {
		desks = container_create(NULL);
		desks->pending.layout = L_DESKS;
		workspace_add_tiling(ws, desks);
	}
	return desks;
}

// The remembered parent at the level, looked up by node id, then by key, the
// way it is still there after a restart of sway
static struct sway_container *placement_find_parent(struct session *session,
		struct placement *placement, int index) {
	struct placement_level *level = placement->levels->items[index];
	struct sway_container *parent = find_container(session, level->parent_id);
	if (parent) {
		return parent;
	}
	if (index + 1 < placement->levels->length) {
		struct placement_level *up = placement->levels->items[index + 1];
		if (up->self < up->sibling_count) {
			parent = find_desk(up->siblings[up->self].key);
			if (parent) {
				return parent;
			}
		}
	}
	return level->desk ? placement_desks(placement) : NULL;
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
		if (level->workspace) {
			struct sway_workspace *ws = placement_workspace(placement);
			if (!ws) {
				return false;
			}
			*target = (struct placement_target){ .level = i, .workspace = ws };
			return true;
		}
		struct sway_container *parent =
			placement_find_parent(session, placement, i);
		if (parent) {
			*target = (struct placement_target){ .level = i, .parent = parent };
			return true;
		}
	}
	return false;
}

static void restore_desk(struct sway_container *desk,
		struct placement_level *level) {
	if (level->desk_name && !desk->desk_name) {
		desk->desk_name = strdup(level->desk_name);
	}
	for (int i = 0; level->desk_props && i < level->desk_props->length; i++) {
		struct placement_prop *prop = level->desk_props->items[i];
		if (!container_get_prop(desk, prop->key)) {
			container_set_prop(desk, prop->key, prop->value);
		}
	}
	container_props_changed(desk);
	ipc_event_desk(desk, "new");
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
		if (level->self < level->sibling_count) {
			session_add_rename(session, level->siblings[level->self].id,
				wrapper->node.id);
		}
		if (level->desk && container_is_desk(wrapper)) {
			restore_desk(wrapper, level);
		}
	}
	struct placement_level *first = placement->levels->items[0];
	if (first->self < first->sibling_count) {
		session_add_rename(session, first->siblings[first->self].id,
			con->node.id);
	}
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
	store_load();
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	save_timer = wl_event_loop_add_timer(loop, handle_save_timer, NULL);
	snapshot_timer = wl_event_loop_add_timer(loop, handle_snapshot_timer, NULL);
	if (!save_timer || !snapshot_timer) {
		return false;
	}
	wl_event_source_timer_update(snapshot_timer, SNAPSHOT_INTERVAL_MSEC);
	return wl_global_create(display, &xdg_session_manager_v1_interface,
		SESSION_MANAGER_VERSION, NULL, manager_bind) != NULL;
}

void xdg_session_manager_v1_finish(void) {
	if (finished) {
		return;
	}
	finished = true;
	if (save_timer) {
		wl_event_source_remove(save_timer);
		save_timer = NULL;
	}
	if (snapshot_timer) {
		wl_event_source_remove(snapshot_timer);
		snapshot_timer = NULL;
	}
	struct session *session;
	wl_list_for_each(session, &sessions, link) {
		for (int i = 0; i < session->toplevels->length; i++) {
			struct session_toplevel *toplevel = session->toplevels->items[i];
			if (toplevel->resource) {
				toplevel_leave(toplevel);
			}
		}
	}
	store_save();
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
