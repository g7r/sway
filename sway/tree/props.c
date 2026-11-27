#include <stdlib.h>
#include <string.h>
#include "sway/config.h"
#include "sway/ipc-server.h"
#include "sway/tree/container.h"
#include "sway/tree/props.h"
#include "sway/tree/root.h"
#include "sway/tree/view.h"
#include "sway/tree/workspace.h"
#include "list.h"
#include "pango.h"
#include "stringop.h"

void prop_style_free(struct prop_style *style) {
	if (!style) {
		return;
	}
	free(style->key);
	free(style->value);
	free(style->icon);
	free(style);
}

struct prop_style *prop_style_find(const char *key, const char *value) {
	if (!config->prop_styles) {
		return NULL;
	}
	for (int i = 0; i < config->prop_styles->length; i++) {
		struct prop_style *style = config->prop_styles->items[i];
		if (strcmp(style->key, key) == 0 && strcmp(style->value, value) == 0) {
			return style;
		}
	}
	return NULL;
}

const char *prop_style_cycle(const char *key, const char *current,
		bool forward) {
	list_t *values = create_list();
	for (int i = 0; config->prop_styles && i < config->prop_styles->length; i++) {
		struct prop_style *style = config->prop_styles->items[i];
		if (strcmp(style->key, key) == 0) {
			list_add(values, style->value);
		}
	}
	const char *result = NULL;
	if (values->length) {
		int index = -1;
		for (int i = 0; current && i < values->length; i++) {
			if (strcmp(values->items[i], current) == 0) {
				index = i;
				break;
			}
		}
		if (index == -1) {
			index = forward ? values->length - 1 : 0;
		}
		index = (index + (forward ? 1 : -1) + values->length) % values->length;
		result = values->items[index];
	}
	list_free(values);
	return result;
}

static int find_prop(struct sway_container *con, const char *key) {
	for (int i = 0; con->props && i < con->props->length; i++) {
		struct sway_container_prop *prop = con->props->items[i];
		if (strcmp(prop->key, key) == 0) {
			return i;
		}
	}
	return -1;
}

static void prop_free(struct sway_container_prop *prop) {
	free(prop->key);
	free(prop->value);
	free(prop);
}

const char *container_get_prop(struct sway_container *con, const char *key) {
	int index = find_prop(con, key);
	if (index == -1) {
		return NULL;
	}
	struct sway_container_prop *prop = con->props->items[index];
	return prop->value;
}

bool container_set_prop(struct sway_container *con, const char *key,
		const char *value) {
	int index = find_prop(con, key);
	if (!value) {
		if (index == -1) {
			return false;
		}
		prop_free(con->props->items[index]);
		list_del(con->props, index);
		return true;
	}
	if (index != -1) {
		struct sway_container_prop *prop = con->props->items[index];
		if (strcmp(prop->value, value) == 0) {
			return false;
		}
		free(prop->value);
		prop->value = strdup(value);
		return true;
	}
	struct sway_container_prop *prop = calloc(1, sizeof(*prop));
	if (!prop) {
		return false;
	}
	prop->key = strdup(key);
	prop->value = strdup(value);
	if (!con->props) {
		con->props = create_list();
	}
	list_add(con->props, prop);
	return true;
}

void container_free_props(struct sway_container *con) {
	if (!con->props) {
		return;
	}
	for (int i = 0; i < con->props->length; i++) {
		prop_free(con->props->items[i]);
	}
	list_free(con->props);
	con->props = NULL;
}

void container_props_changed(struct sway_container *con) {
	if (con->view) {
		view_update_title(con->view, true);
	} else {
		container_update_representation(con);
	}
	container_update_itself_and_parents(con);
	if (con->pending.workspace) {
		workspace_detect_urgent(con->pending.workspace);
	}
	node_set_dirty(&con->node);
}

void container_prop_changed(struct sway_container *con, const char *key) {
	container_props_changed(con);
	ipc_event_prop(con, key, container_get_prop(con, key));
}

static void refresh_props(struct sway_container *con, void *data) {
	if (con->props) {
		container_props_changed(con);
	}
}

void prop_styles_changed(void) {
	root_for_each_container(refresh_props, NULL);
}

bool container_props_urgent(struct sway_container *con) {
	for (int i = 0; con->props && i < con->props->length; i++) {
		struct sway_container_prop *prop = con->props->items[i];
		struct prop_style *style = prop_style_find(prop->key, prop->value);
		if (style && style->urgent) {
			return true;
		}
	}
	return false;
}

const float *container_props_color(struct sway_container *con) {
	for (int i = 0; con->props && i < con->props->length; i++) {
		struct sway_container_prop *prop = con->props->items[i];
		struct prop_style *style = prop_style_find(prop->key, prop->value);
		if (style && style->has_color) {
			return style->color;
		}
	}
	return NULL;
}

static size_t append_text(char *buffer, const char *text, bool escape) {
	if (!escape) {
		lenient_strcat(buffer, text);
		return strlen(text);
	}
	size_t len = escape_markup_text(text, NULL);
	if (buffer) {
		escape_markup_text(text, buffer + strlen(buffer));
	}
	return len;
}

size_t container_build_props_prefix(struct sway_container *con, char *buffer) {
	size_t len = 0;
	for (int i = 0; con->props && i < con->props->length; i++) {
		struct sway_container_prop *prop = con->props->items[i];
		struct prop_style *style = prop_style_find(prop->key, prop->value);
		if (prop->key[0] == '_' || (style && !style->icon[0])) {
			continue;
		} else if (style) {
			// Icons come from the config, so they may use pango markup
			len += append_text(buffer, style->icon, false);
		} else {
			len += append_text(buffer, prop->value, config->pango_markup);
		}
		len += append_text(buffer, " ", false);
	}
	return len;
}
