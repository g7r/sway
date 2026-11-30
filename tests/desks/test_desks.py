import time
import unittest

from swaytest import (SwayTestCase, desk_names, desks_of, find_by_id,
	focused, parent_of, workspace)

SIDEBAR = 200


class DesksTest(SwayTestCase):
	extra_config = ("workspace_layout tabbed\n"
		"hide_edge_borders --i3 none\n"
		"desk_sidebar_width %d\n" % SIDEBAR)

	def focused_desk_name(self):
		tree = self.sway.tree()
		node = focused(tree)
		while "desk" not in node:
			node = parent_of(tree, node["id"])
		return node["desk"]["name"]

	def test_layout_desks_wraps_each_window(self):
		self.sway.spawn("a")
		self.sway.spawn("b")
		self.sway.cmd("layout desks")
		self.assertEqual(self.ws_shape(), "desks[tabbed[a] tabbed[b]]")
		self.assertEqual(desk_names(self.sway.tree()), ["a", "b"])

	def test_desk_new_on_empty_workspace(self):
		self.sway.cmd("desk new")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[]]]")
		self.assertEqual(desk_names(self.sway.tree()), [None])
		self.sway.spawn("a")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[a]]]")
		self.sway.spawn("b")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[a b]]]")

	def test_desk_new_goes_next_to_focused_window(self):
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.assertEqual(self.ws_shape(), "tabbed[a desks[tabbed[b]]]")

	def test_desk_new_appends_to_existing_desks(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("focus desk 1")
		self.sway.cmd("desk new")
		self.sway.spawn("c")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a] tabbed[b] tabbed[c]]]")

	def test_desk_new_top_puts_desk_first(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("desk new --top")
		self.sway.spawn("c")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[c] tabbed[a] tabbed[b]]]")
		self.assertEqual(self.focused_desk_name(), "c")

	def test_desk_new_top_with_name(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new --top Review")
		self.assertEqual(desk_names(self.sway.tree()), ["Review", "a"])
		self.assertEqual(self.focused_desk_name(), "Review")

	def test_empty_desk_disappears_when_left(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.assertEqual(len(desk_names(self.sway.tree())), 2)
		self.sway.cmd("focus desk prev")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[a]]]")

	def test_last_window_closed_keeps_desk_until_left(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("[title=b] kill")
		self.sway.wait_for(lambda t: len(desk_names(t)) == 2
			and desk_names(t)[1] is None, "desk b to empty")
		self.assertEqual(focused(self.sway.tree()).get("desk"),
			{"name": None, "name_is_manual": False})
		self.sway.cmd("focus desk 1")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[a]]]")

	def test_exec_lands_in_desk_it_was_launched_from(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.exec_window("late")
		self.sway.cmd("focus desk 1")
		tree = self.sway.wait_for(lambda t: "late" in str(desk_names(t)),
			"window to map")
		self.assertEqual(desk_names(tree), ["a", "late"])
		self.assertEqual(self.focused_desk_name(), "a")

	def test_rename(self):
		self.sway.cmd("desk new Review")
		self.sway.spawn("a")
		self.assertEqual(desk_names(self.sway.tree()), ["Review"])
		self.sway.cmd("desk rename")
		self.assertEqual(desk_names(self.sway.tree()), ["a"])
		self.sway.cmd("desk rename Release prep")
		desk = desks_of(self.sway.tree())[0]["nodes"][0]
		self.assertEqual(desk["desk"],
			{"name": "Release prep", "name_is_manual": True})

	def test_focus_directions(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a1")
		self.sway.spawn("a2")
		self.sway.cmd("desk new")
		self.sway.spawn("b1")
		self.sway.cmd("focus up")
		self.assertEqual(focused(self.sway.tree())["name"], "a2")
		self.sway.cmd("focus left")
		self.assertEqual(focused(self.sway.tree())["name"], "a1")
		self.sway.cmd("focus down")
		self.assertEqual(focused(self.sway.tree())["name"], "b1")
		self.sway.cmd("focus desk 1")
		self.assertEqual(focused(self.sway.tree())["name"], "a1")
		self.sway.cmd("focus desk b1")
		self.assertEqual(focused(self.sway.tree())["name"], "b1")
		self.sway.cmd("focus desk next")
		self.assertEqual(focused(self.sway.tree())["name"], "a1")

	def test_focus_wraps_in_desks_before_another_output(self):
		self.sway.cmd("create_output")
		self.sway.cmd("output HEADLESS-1 pos 0 1080; output HEADLESS-2 pos 0 0")
		self.sway.cmd("focus output HEADLESS-1")
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("focus desk 1")
		self.sway.cmd("focus up")
		self.assertEqual(focused(self.sway.tree())["name"], "b")
		self.sway.cmd("focus down")
		self.assertEqual(focused(self.sway.tree())["name"], "a")

	def test_focus_wraps_through_desks_from_a_split(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.spawn("c")
		self.sway.cmd("layout splitv")
		self.sway.cmd("focus down")
		self.assertEqual(focused(self.sway.tree())["name"], "a")

	def test_focus_up_prefers_window_above_desks(self):
		self.sway.spawn("w")
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("[title=w] focus")
		self.sway.cmd("layout splitv")
		self.sway.cmd("[title=a] focus")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.assertEqual(self.ws_shape(),
			"splitv[w desks[tabbed[a] tabbed[b]]]")
		self.sway.cmd("focus desk 1")
		self.sway.cmd("focus up")
		self.assertEqual(focused(self.sway.tree())["name"], "w")

	def test_move_up_down_reorders_desks(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.spawn("x")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("[title=x] focus")
		self.sway.cmd("move down")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[b] tabbed[a x]]]")
		self.assertEqual(focused(self.sway.tree())["name"], "x")
		self.sway.cmd("move down")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[b] tabbed[a x]]]")
		self.sway.cmd("move up")
		self.sway.cmd("move up")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a x] tabbed[b]]]")
		self.sway.cmd("focus parent")
		self.sway.cmd("move up")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a x] tabbed[b]]]")

	def test_move_up_down_inside_split_desk(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.spawn("c")
		self.sway.cmd("layout splitv")
		self.sway.cmd("move up")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a] splitv[c b]]]")
		self.sway.cmd("move up")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[splitv[c b] tabbed[a]]]")

	def test_move_to_neighbour_desk(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.spawn("x")
		self.sway.cmd("desk new")
		self.sway.spawn("b1")
		self.sway.spawn("b2")
		self.sway.cmd("focus left")
		self.sway.cmd("[title=x] focus")
		self.sway.cmd("move container to desk next")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a] tabbed[b1 b2 x]]]")
		self.assertEqual(focused(self.sway.tree())["name"], "x")
		self.assertEqual(desk_names(self.sway.tree()), ["a", "b1"])
		self.sway.cmd("move container to desk prev")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a x] tabbed[b1 b2]]]")
		self.assertEqual(focused(self.sway.tree())["name"], "x")

	def test_focus_follows_only_focused_window_to_desk(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("[title=a] move container to desk b")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[b a]]]")
		self.assertEqual(focused(self.sway.tree())["name"], "b")

	def test_focus_follows_last_window_to_desk(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("move container to desk prev")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[a b]]]")
		self.assertEqual(focused(self.sway.tree())["name"], "b")
		self.assertTrue(focused(self.sway.tree())["visible"])

	def test_move_to_desk_from_hidden_tab(self):
		self.sway.spawn("o")
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("[title=o] focus")
		self.sway.cmd("move container to desk new")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a] tabbed[o]]]")
		tree = self.sway.tree()
		self.assertEqual(focused(tree)["name"], "o")
		self.assertTrue(focused(tree)["visible"])
		self.assertEqual(self.focused_desk_name(), "o")

	def test_move_left_out_of_desks(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.spawn("x")
		self.sway.cmd("focus left")
		self.sway.cmd("move left")
		self.assertEqual(self.ws_shape(), "tabbed[a desks[tabbed[x]]]")

	def test_move_to_desk(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.spawn("x")
		self.sway.cmd("move container to desk 1")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a x] tabbed[b]]]")
		self.sway.cmd("[title=x] move container to desk new")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a] tabbed[b] tabbed[x]]]")
		self.sway.cmd("[title=x] move container to desk a")
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a x] tabbed[b]]]")

	def test_last_window_moved_away_removes_desk(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("move container to desk 1")
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[a b]]]")

	def test_desks_do_not_nest(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		result = self.sway.cmd_result("layout desks")
		self.assertFalse(result[0]["success"])
		self.sway.cmd("focus parent")
		result = self.sway.cmd_result("move container to desk new")
		self.assertFalse(result[0]["success"])

	def test_sidebar_geometry(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.spawn("b")
		self.sway.cmd("desk new Second")
		self.sway.spawn("c")
		tree = self.sway.tree()
		desks = desks_of(tree)[0]
		for desk in desks["nodes"]:
			self.assertEqual(desk["rect"]["x"], desks["rect"]["x"] + SIDEBAR)
		self.sway.screenshot("sidebar")
		self.sway.cmd("desk sidebar toggle")
		desk = desks_of(self.sway.tree())[0]["nodes"][0]
		self.assertEqual(desk["rect"]["x"], desks["rect"]["x"])

	def test_click_on_desk_title_switches_desk(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		time.sleep(0.2)
		self.sway.cmd("seat seat0 cursor set 50 5")
		self.sway.cmd("seat seat0 cursor press button1")
		self.sway.cmd("seat seat0 cursor release button1")
		self.assertEqual(focused(self.sway.tree())["name"], "a")

	def test_reorder_desks(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("focus parent")
		self.sway.cmd("move up")
		self.assertEqual(desk_names(self.sway.tree()), ["b", "a"])

	def test_container_operations_on_desks_survive(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("focus parent")
		for command in ["floating toggle", "floating toggle",
				"fullscreen toggle", "fullscreen toggle",
				"move scratchpad", "scratchpad show", "floating toggle",
				"move container to workspace 2", "workspace 2",
				"focus child", "move container to workspace 1",
				"workspace 1", "focus parent", "focus parent", "kill"]:
			self.sway.cmd_result(command)
			self.assertIsNone(self.sway.proc.poll(), command)
		self.sway.wait_for(lambda t: not desks_of(t), "desks to close")


if __name__ == "__main__":
	unittest.main()
