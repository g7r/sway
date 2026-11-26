import unittest

from swaytest import SwayTestCase, find_by_id, parent_of


def content_y(view):
	return view["rect"]["y"] + view["window_rect"]["y"]


class LoneTabTest(SwayTestCase):
	extra_config = "workspace_layout tabbed\nhide_edge_borders --i3 none\n"

	def test_lone_window_has_no_tab(self):
		a = self.sway.spawn("a")
		self.assertEqual(a["deco_rect"]["height"], 0)
		self.assertEqual(content_y(a), 2)

	def test_second_window_brings_tabs_back(self):
		self.sway.spawn("a")
		b = self.sway.spawn("b")
		self.assertGreater(content_y(b), 2)
		self.assertGreater(b["deco_rect"]["height"], 0)

	def test_lone_stacked_window_has_no_title(self):
		self.sway.spawn("a")
		self.sway.cmd("layout stacking")
		a = self.sway.view("a")
		self.assertEqual(a["deco_rect"]["height"], 0)
		self.assertEqual(content_y(a), 2)

	def test_lone_container_has_no_tab(self):
		self.sway.spawn("a")
		self.sway.cmd("split h")
		self.sway.spawn("b")
		self.assertEqual(self.ws_shape(), "tabbed[splith[a b]]")
		tree = self.sway.tree()
		a = self.sway.view("a")
		split = parent_of(tree, a["id"])
		self.assertEqual(split["rect"]["y"], 0)
		self.assertEqual(split["deco_rect"]["height"], 0)
		# Only a's own title bar sits above its content.
		self.assertEqual(content_y(a), a["deco_rect"]["height"])
		self.sway.screenshot("lone-container")


if __name__ == "__main__":
	unittest.main()
