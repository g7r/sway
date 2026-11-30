#ifndef _SWAY_TREE_DESKS_H
#define _SWAY_TREE_DESKS_H
#include <stdbool.h>
#include <stddef.h>
#include "sway/tree/container.h"

struct sway_seat;
struct sway_workspace;

/**
 * A desks container (layout L_DESKS) shows one child at a time, like a stacked
 * container, and lists the titles of all children in a sidebar on its left.
 * Its children are desks: they are always containers, a view put directly
 * into a desks container is wrapped into a new tabbed desk.
 */
bool container_is_desks(struct sway_container *con);

bool container_is_desk(struct sway_container *con);

/**
 * The desk that holds the container, or the container itself if it is a desk.
 */
struct sway_container *container_get_desk(struct sway_container *con);

struct sway_container *node_get_desk(struct sway_node *node);

/**
 * The desk that holds the node, or the node itself if it is an empty
 * container: an empty desk that left its desks container.
 */
struct sway_container *node_get_desk_or_empty(struct sway_node *node);

/**
 * The desks container that holds the container, or the container itself.
 */
struct sway_container *container_get_desks(struct sway_container *con);

/**
 * The first desks container of the workspace's tiling tree.
 */
struct sway_container *workspace_find_desks(struct sway_workspace *ws);

int desks_sidebar_width(int container_width);

bool desks_sidebar_contains(struct sway_container *desks, double lx, double ly);

struct sway_container *desks_get_active_desk(struct sway_seat *seat,
		struct sway_container *desks);

/**
 * Finds a desk of the desks container by `next`, `prev`, a 1-based number or
 * its name. `next` and `prev` are relative to `current` and wrap around.
 */
struct sway_container *desks_find_desk(struct sway_container *desks,
		struct sway_container *current, const char *spec);

/**
 * Wraps a view that is a direct child of a desks container into a desk.
 */
void desks_wrap_view(struct sway_container *con);

struct sway_container *desk_create(struct sway_container *desks, int index);

/**
 * An empty desk lives while a seat focuses it or a pending launch waits for
 * it. The same holds for an empty container a desk has turned into by
 * leaving its desks container. The check runs once the event at hand is
 * handled, so that callers in the middle of changing the tree don't lose
 * containers they hold.
 */
void desk_consider_destroy(struct sway_container *desk);

/**
 * Considers every empty container for destruction once the event at hand
 * is handled, which catches desks emptied or moved by any command.
 */
void desks_schedule_sweep(void);

bool desk_is_kept(struct sway_container *desk);

/**
 * The node to focus when switching to the desk: its last focused view, or
 * the desk itself when it is empty.
 */
struct sway_node *desk_get_focus_target(struct sway_seat *seat,
		struct sway_container *desk);

/**
 * The manual name of the desk, else the title of its first view. NULL for an
 * empty desk without a manual name.
 */
const char *desk_get_name(struct sway_container *desk);

size_t desk_build_title(struct sway_container *desk, char *buffer);

/**
 * Refreshes the title of the desk that holds the container.
 */
void desk_update_title(struct sway_container *con);

/**
 * Adjusts where view_map puts a new view on the workspace: into the desk the
 * view was launched from, or into the active desk when the seat focuses a
 * desk or a desks container. A NULL sibling with a non-NULL parent means
 * the view becomes the first child of parent.
 */
void desks_place_new_view(struct sway_seat *seat, struct sway_workspace *ws,
		struct sway_container *launch_desk, struct sway_container **sibling,
		struct sway_container **parent);

#endif
