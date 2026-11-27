#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "sway/commands.h"
#include "sway/config.h"
#include "sway/tree/props.h"
#include "stringop.h"

static const char expected_syntax[] =
	"Expected 'prop set <key> <value>' or 'prop unset <key>'";

struct cmd_results *cmd_prop(int argc, char **argv) {
	struct cmd_results *error = NULL;
	if ((error = checkarg(argc, "prop", EXPECTED_AT_LEAST, 2))) {
		return error;
	}
	struct sway_container *con = config->handler_context.container;
	if (!con) {
		return cmd_results_new(CMD_FAILURE, "No container to set a property on");
	}
	bool changed;
	if (strcasecmp(argv[0], "set") == 0 && argc >= 3) {
		char *value = join_args(argv + 2, argc - 2);
		changed = container_set_prop(con, argv[1], value);
		free(value);
	} else if (strcasecmp(argv[0], "unset") == 0 && argc == 2) {
		changed = container_set_prop(con, argv[1], NULL);
	} else {
		return cmd_results_new(CMD_INVALID, "%s", expected_syntax);
	}
	if (changed) {
		container_prop_changed(con, argv[1]);
	}
	return cmd_results_new(CMD_SUCCESS, NULL);
}
