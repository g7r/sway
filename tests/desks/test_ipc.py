import os
import unittest

from swaytest import SwayTestCase, desks_of

DESK_EVENT = 30
WINDOW_EVENT = 3
SIDEBAR = 200


def children_of(pid):
	found = []
	for entry in os.listdir("/proc"):
		if not entry.isdigit():
			continue
		try:
			with open("/proc/%s/stat" % entry) as f:
				stat = f.read()
		except OSError:
			continue
		ppid = int(stat.rsplit(")", 1)[1].split()[1])
		if ppid == pid:
			found.append(int(entry))
	return found


def descendant_of(pid):
	while True:
		children = children_of(pid)
		if not children:
			return pid
		pid = children[0]


class IpcTest(SwayTestCase):
	extra_config = ("workspace_layout tabbed\n"
		"hide_edge_borders --i3 none\n"
		"desk_sidebar_width %d\n"
		"prop_style stage impl I\n" % SIDEBAR)

	def desk_events(self, events):
		return [e["change"] for t, e in events if t == DESK_EVENT]

	def test_desk_events(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		events = self.sway.subscribe(["desk", "window"])
		self.sway.cmd("desk new")
		self.assertEqual(self.desk_events(events.collect()), ["new", "focus"])
		self.sway.cmd("desk rename Second")
		self.sway.cmd("desk set stage impl")
		self.assertEqual(self.desk_events(events.collect()), ["rename", "prop"])
		self.sway.cmd("focus desk 1")
		self.assertEqual(self.desk_events(events.collect()), ["focus", "close"])
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		events.collect()
		self.sway.cmd("focus parent")
		self.sway.cmd("move up")
		self.assertEqual(self.desk_events(events.collect()), ["move"])
		self.sway.cmd("[title=a] prop set agent waiting")
		changes = [(t, e["change"]) for t, e in events.collect()]
		self.assertIn((WINDOW_EVENT, "prop"), changes)

	def test_desk_deco_rect(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		desks = desks_of(self.sway.tree())[0]
		first, second = desks["nodes"]
		self.assertEqual(second["deco_rect"]["x"], 0)
		self.assertEqual(second["deco_rect"]["y"], first["deco_rect"]["height"])
		self.assertEqual(second["deco_rect"]["width"], SIDEBAR)
		self.assertEqual(second["rect"]["x"], desks["rect"]["x"] + SIDEBAR)
		self.assertEqual(second["rect"]["y"], desks["rect"]["y"])

	def test_pid_ancestor(self):
		self.sway.cmd("desk new")
		a = self.sway.spawn("a")
		self.sway.spawn("b")
		shell_child = descendant_of(a["pid"])
		self.assertNotEqual(shell_child, a["pid"])
		self.sway.cmd("[pid_ancestor=%d] prop set agent waiting" % shell_child)
		self.assertEqual(self.sway.view("a")["props"], {"agent": "waiting"})
		self.assertNotIn("props", self.sway.view("b"))
		self.sway.cmd("[pid_ancestor=%d] desk set stage impl" % shell_child)
		desk = desks_of(self.sway.tree())[0]["nodes"][0]
		self.assertEqual(desk["props"], {"stage": "impl"})
		result = self.sway.cmd_result(
			"[pid_ancestor=%d] prop set agent waiting" % os.getpid())
		self.assertFalse(result[0]["success"])


if __name__ == "__main__":
	unittest.main()
