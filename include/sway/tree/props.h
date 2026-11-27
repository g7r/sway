#ifndef _SWAY_TREE_PROPS_H
#define _SWAY_TREE_PROPS_H
#include <stdbool.h>
#include <stddef.h>
#include "sway/tree/container.h"

/**
 * Containers carry key-value properties, such as the stage of a desk or the
 * state of an agent in a window. How a value looks is up to the prop_style
 * config: an icon prefixed to the title, an optional color for the stripe of
 * a desk in the sidebar, and whether the value makes the container urgent.
 */
struct sway_container_prop {
	char *key;
	char *value;
};

struct prop_style {
	char *key;
	char *value;
	char *icon;
	float color[4];
	bool has_color;
	bool urgent;
};

void prop_style_free(struct prop_style *style);

struct prop_style *prop_style_find(const char *key, const char *value);

/**
 * The value styled after (or before) `current` for the key, in config order,
 * wrapping around. NULL if no style has this key.
 */
const char *prop_style_cycle(const char *key, const char *current,
		bool forward);

const char *container_get_prop(struct sway_container *con, const char *key);

/**
 * Sets the property, or removes it if value is NULL. Returns true if the
 * properties changed.
 */
bool container_set_prop(struct sway_container *con, const char *key,
		const char *value);

void container_free_props(struct sway_container *con);

/**
 * Refreshes all containers after the prop_style config changed.
 */
void prop_styles_changed(void);

/**
 * Refreshes everything that shows the properties: titles, colors, urgency.
 */
void container_props_changed(struct sway_container *con);

/**
 * Refreshes the container after one of its properties changed and reports
 * the change over IPC.
 */
void container_prop_changed(struct sway_container *con, const char *key);

bool container_props_urgent(struct sway_container *con);

/**
 * The color of the first property whose style has one, or NULL.
 */
const float *container_props_color(struct sway_container *con);

/**
 * The icons of the properties followed by a space, as they prefix the title.
 */
size_t container_build_props_prefix(struct sway_container *con, char *buffer);

#endif
