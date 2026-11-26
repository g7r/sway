#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "sway/commands.h"
#include "sway/config.h"
#include "sway/tree/props.h"
#include "util.h"

static const char expected_syntax[] =
	"Expected 'prop_style <key> <value> <icon> [<#RRGGBB[AA]>] [urgent]'";

struct cmd_results *cmd_prop_style(int argc, char **argv) {
	struct cmd_results *error = NULL;
	if ((error = checkarg(argc, "prop_style", EXPECTED_AT_LEAST, 3))) {
		return error;
	}
	struct prop_style *style = calloc(1, sizeof(*style));
	if (!style) {
		return cmd_results_new(CMD_FAILURE, "Unable to allocate prop style");
	}
	for (int i = 3; i < argc; i++) {
		uint32_t color;
		if (strcasecmp(argv[i], "urgent") == 0) {
			style->urgent = true;
		} else if (argv[i][0] == '#' && parse_color(argv[i], &color)) {
			color_to_rgba(style->color, color);
			style->has_color = true;
		} else {
			free(style);
			return cmd_results_new(CMD_INVALID, "%s", expected_syntax);
		}
	}
	style->key = strdup(argv[0]);
	style->value = strdup(argv[1]);
	style->icon = strdup(argv[2]);

	struct prop_style *old = prop_style_find(style->key, style->value);
	if (old) {
		int index = list_find(config->prop_styles, old);
		config->prop_styles->items[index] = style;
		prop_style_free(old);
	} else {
		list_add(config->prop_styles, style);
	}
	if (config->active) {
		prop_styles_changed();
	}
	return cmd_results_new(CMD_SUCCESS, NULL);
}
