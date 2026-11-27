import os
import unittest

from swaytest import SwayTestCase, desks_of

WORKSPACE_EVENT = 0
WINDOW_EVENT = 3
DESK_EVENT = 30
PROP_EVENT = 29
SIDEBAR = 200

# What strict i3 IPC clients accept
I3_LAYOUTS = {"splith", "splitv", "stacked", "tabbed", "output", "none"}
I3_WINDOW_CHANGES = {"new", "close", "focus", "title", "fullscreen_mode",
	"move", "floating", "urgent", "mark"}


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
		self.assertEqual(self.desk_events(events.collect()), ["rename"])
		self.sway.cmd("focus desk 1")
		self.assertEqual(self.desk_events(events.collect()), ["focus", "close"])
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		events.collect()
		self.sway.cmd("focus parent")
		self.sway.cmd("move up")
		self.assertEqual(self.desk_events(events.collect()), ["move"])

	def test_prop_events(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		events = self.sway.subscribe(["prop"])
		self.sway.cmd("desk set stage impl")
		self.sway.cmd("[title=a] prop set agent waiting")
		self.sway.cmd("[title=a] prop set agent waiting")
		self.sway.cmd("[title=a] prop unset agent")
		got = [(e["change"], e["key"], e["value"], e["container"]["id"])
			for t, e in events.collect() if t == PROP_EVENT]
		desk = desks_of(self.sway.tree())[0]["nodes"][0]
		a = self.sway.view("a")
		self.assertEqual(got, [
			("set", "stage", "impl", desk["id"]),
			("set", "agent", "waiting", a["id"]),
			("unset", "agent", None, a["id"]),
		])

	def assert_i3_compatible(self, node):
		self.assertIn(node.get("layout"), I3_LAYOUTS | {None}, node.get("name"))
		for child in node.get("nodes", []) + node.get("floating_nodes", []):
			self.assert_i3_compatible(child)

	def test_standard_ipc_stays_i3_compatible(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		events = self.sway.subscribe(["window", "workspace"])
		self.sway.spawn("b")
		self.sway.cmd("desk new")
		self.sway.spawn("c")
		self.sway.cmd("desk rename Second; desk set stage impl")
		self.sway.cmd("[title=a] prop set agent waiting")
		self.sway.cmd("move up; move container to desk next; focus desk 1")
		self.sway.cmd("workspace 2; workspace 1")
		got = events.collect()
		self.assertTrue(got)
		for t, e in got:
			self.assertIn(t, (WINDOW_EVENT, WORKSPACE_EVENT))
			if t == WINDOW_EVENT:
				self.assertIn(e["change"], I3_WINDOW_CHANGES)
			for key in ("container", "current", "old"):
				if e.get(key):
					self.assert_i3_compatible(e[key])
		tree = self.sway.tree()
		self.assert_i3_compatible(tree)
		desks = desks_of(tree)[0]
		self.assertEqual(desks["layout"], "stacked")
		self.assertIs(desks["desks"], True)
		self.assertNotIn("desks", desks["nodes"][0])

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
