#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "sway/commands.h"
#include "sway/config.h"
#include "sway/ipc-server.h"
#include "sway/input/seat.h"
#include "sway/output.h"
#include "sway/tree/arrange.h"
#include "sway/tree/container.h"
#include "sway/tree/desks.h"
#include "sway/tree/props.h"
#include "sway/tree/root.h"
#include "sway/tree/workspace.h"
#include "stringop.h"

static const char expected_syntax[] =
	"Expected 'desk new [--top] [<name>]' or 'desk rename [<name>]' or "
	"'desk set <key> <value>|next|prev' or 'desk unset <key>' or "
	"'desk sidebar toggle|show|hide|width <px>'";

static void arrange_outputs(void) {
	for (int i = 0; i < root->outputs->length; ++i) {
		struct sway_output *output = root->outputs->items[i];
		struct sway_workspace *ws = output_get_active_workspace(output);
		if (ws) {
			arrange_workspace(ws);
		}
	}
}

static bool parse_width(const char *s, int *width) {
	char *end;
	long value = strtol(s, &end, 10);
	if (*s == '\0' || *end != '\0' || value < 0 || value > 10000) {
		return false;
	}
	*width = value;
	return true;
}

static struct sway_container *target_desk(void) {
	struct sway_container *con = config->handler_context.container;
	if (container_is_desks(con)) {
		return desks_get_active_desk(config->handler_context.seat, con);
	}
	return container_get_desk(con);
}

static struct cmd_results *desk_new(int argc, char **argv) {
	struct sway_seat *seat = config->handler_context.seat;
	struct sway_workspace *ws = config->handler_context.workspace;
	struct sway_container *con = config->handler_context.container;
	if (!ws) {
		return cmd_results_new(CMD_FAILURE, "No workspace for the desk");
	}
	bool top = argc > 0 && strcmp(argv[0], "--top") == 0;
	if (top) {
		--argc; ++argv;
	}

	struct sway_container *desks = container_get_desks(con);
	if (!desks) {
		desks = workspace_find_desks(ws);
	}
	if (!desks) {
		desks = container_create(NULL);
		desks->pending.layout = L_DESKS;
		struct sway_container *sibling = con;
		if (sibling && container_is_floating_or_child(sibling)) {
			sibling = seat_get_focus_inactive_tiling(seat, ws);
		}
		if (sibling) {
			container_add_sibling(sibling, desks, true);
		} else {
			workspace_add_tiling(ws, desks);
		}
	}

	struct sway_container *desk =
		desk_create(desks, top ? 0 : desks->pending.children->length);
	if (argc > 0) {
		desk->desk_name = join_args(argv, argc);
		container_update_representation(desk);
	}
	seat_set_focus(seat, &desk->node);
	arrange_workspace(ws);
	return cmd_results_new(CMD_SUCCESS, NULL);
}

static struct cmd_results *desk_rename(int argc, char **argv) {
	struct sway_container *desk = target_desk();
	if (!desk) {
		return cmd_results_new(CMD_FAILURE, "Not in a desk");
	}
	free(desk->desk_name);
	desk->desk_name = argc > 0 ? join_args(argv, argc) : NULL;
	container_update_representation(desk);
	ipc_event_desk(desk, "rename");
	return cmd_results_new(CMD_SUCCESS, NULL);
}

static struct cmd_results *desk_set(int argc, char **argv) {
	if (argc < 2) {
		return cmd_results_new(CMD_INVALID, "%s", expected_syntax);
	}
	struct sway_container *desk = target_desk();
	if (!desk) {
		return cmd_results_new(CMD_FAILURE, "Not in a desk");
	}
	const char *key = argv[0];
	char *value = join_args(argv + 1, argc - 1);
	if (strcasecmp(value, "next") == 0 || strcasecmp(value, "prev") == 0) {
		const char *cycled = prop_style_cycle(key,
			container_get_prop(desk, key), strcasecmp(value, "next") == 0);
		if (!cycled) {
			free(value);
			return cmd_results_new(CMD_FAILURE,
				"No prop_style for key '%s' to cycle through", key);
		}
		free(value);
		value = strdup(cycled);
	}
	if (container_set_prop(desk, key, value)) {
		container_prop_changed(desk, key);
	}
	free(value);
	return cmd_results_new(CMD_SUCCESS, NULL);
}

static struct cmd_results *desk_unset(int argc, char **argv) {
	if (argc != 1) {
		return cmd_results_new(CMD_INVALID, "%s", expected_syntax);
	}
	struct sway_container *desk = target_desk();
	if (!desk) {
		return cmd_results_new(CMD_FAILURE, "Not in a desk");
	}
	if (container_set_prop(desk, argv[0], NULL)) {
		container_prop_changed(desk, argv[0]);
	}
	return cmd_results_new(CMD_SUCCESS, NULL);
}

static struct cmd_results *desk_sidebar(int argc, char **argv) {
	if (argc == 0) {
		return cmd_results_new(CMD_INVALID, "%s", expected_syntax);
	}
	if (strcasecmp(argv[0], "toggle") == 0) {
		config->desk_sidebar_hidden = !config->desk_sidebar_hidden;
	} else if (strcasecmp(argv[0], "show") == 0) {
		config->desk_sidebar_hidden = false;
	} else if (strcasecmp(argv[0], "hide") == 0) {
		config->desk_sidebar_hidden = true;
	} else if (strcasecmp(argv[0], "width") == 0 && argc == 2) {
		if (!parse_width(argv[1], &config->desk_sidebar_width)) {
			return cmd_results_new(CMD_INVALID, "Invalid width '%s'", argv[1]);
		}
	} else {
		return cmd_results_new(CMD_INVALID, "%s", expected_syntax);
	}
	arrange_outputs();
	return cmd_results_new(CMD_SUCCESS, NULL);
}

struct cmd_results *cmd_desk(int argc, char **argv) {
	struct cmd_results *error = NULL;
	if ((error = checkarg(argc, "desk", EXPECTED_AT_LEAST, 1))) {
		return error;
	}
	if (strcasecmp(argv[0], "new") == 0) {
		return desk_new(argc - 1, argv + 1);
	} else if (strcasecmp(argv[0], "rename") == 0) {
		return desk_rename(argc - 1, argv + 1);
	} else if (strcasecmp(argv[0], "set") == 0) {
		return desk_set(argc - 1, argv + 1);
	} else if (strcasecmp(argv[0], "unset") == 0) {
		return desk_unset(argc - 1, argv + 1);
	} else if (strcasecmp(argv[0], "sidebar") == 0) {
		return desk_sidebar(argc - 1, argv + 1);
	}
	return cmd_results_new(CMD_INVALID, "%s", expected_syntax);
}

struct cmd_results *cmd_desk_sidebar_width(int argc, char **argv) {
	struct cmd_results *error = NULL;
	if ((error = checkarg(argc, "desk_sidebar_width", EXPECTED_EQUAL_TO, 1))) {
		return error;
	}
	if (!parse_width(argv[0], &config->desk_sidebar_width)) {
		return cmd_results_new(CMD_INVALID, "Invalid width '%s'", argv[0]);
	}
	arrange_outputs();
	return cmd_results_new(CMD_SUCCESS, NULL);
}
