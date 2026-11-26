import os
import random
import unittest

from swaytest import SwayTestCase

COMMANDS = [
	"desk new", "desk new named", "desk rename", "desk rename other",
	"focus up", "focus down", "focus left", "focus right",
	"focus parent", "focus child", "focus desk next", "focus desk prev",
	"focus desk 1", "focus desk 2",
	"move up", "move down", "move left", "move right",
	"move container to desk next", "move container to desk new",
	"move container to desk 1", "move container to workspace 2",
	"workspace 1", "workspace 2", "layout desks", "layout tabbed",
	"layout splith", "split none", "split v", "floating toggle",
	"fullscreen toggle", "move scratchpad", "scratchpad show", "kill",
	"desk sidebar toggle", "desk set stage next", "desk unset stage",
	"prop set agent waiting", "prop set agent working", "prop unset agent",
]


class FuzzTest(SwayTestCase):
	extra_config = ("workspace_layout tabbed\nhide_edge_borders --i3 none\n"
		"prop_style stage new N\nprop_style stage impl I #e5a50a\n"
		"prop_style agent waiting Q urgent\n")

	def test_random_commands(self):
		seed = int(os.environ.get("SWAYTEST_SEED", "1"))
		steps = int(os.environ.get("SWAYTEST_STEPS", "150"))
		rng = random.Random(seed)
		commands = COMMANDS
		if os.environ.get("SWAYTEST_STOCK_ONLY"):
			commands = [c for c in COMMANDS if "desk" not in c]
		else:
			self.sway.cmd("desk new")
		windows = 0
		for step in range(steps):
			if rng.random() < 0.25:
				windows += 1
				self.sway.exec_window("w%d" % windows)
			else:
				command = rng.choice(commands)
				self.sway.cmd_result(command)
			self.assertIsNone(self.sway.proc.poll(),
				"sway died at step %d (seed %d)" % (step, seed))
		self.sway.tree()


if __name__ == "__main__":
	unittest.main()
