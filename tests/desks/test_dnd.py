import time
import unittest

from swaytest import SwayTestCase, desk_names, desks_of, focused

SIDEBAR = 200


class DragTest(SwayTestCase):
	extra_config = ("workspace_layout tabbed\n"
		"hide_edge_borders --i3 none\n"
		"desk_sidebar_width %d\n" % SIDEBAR)

	def title_height(self):
		desk = desks_of(self.sway.tree())[0]["nodes"][0]
		return desk["deco_rect"]["height"]

	def settle(self):
		# Clicks hit the scene, which follows the tree once clients redraw
		time.sleep(0.2)

	def drag(self, start, end):
		self.settle()
		self.sway.cmd("seat seat0 cursor set %d %d" % start)
		self.sway.cmd("seat seat0 cursor press button1")
		# Get past the drag threshold first
		self.sway.cmd("seat seat0 cursor set %d %d" % (start[0], start[1] + 40))
		self.sway.cmd("seat seat0 cursor set %d %d" % end)
		self.sway.cmd("seat seat0 cursor release button1")

	def click(self, point):
		self.settle()
		self.sway.cmd("seat seat0 cursor set %d %d" % point)
		self.sway.cmd("seat seat0 cursor press button1")
		self.sway.cmd("seat seat0 cursor release button1")

	def two_desks(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.spawn("x")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("focus desk 1")

	def x_tab(self):
		# desk 1 shows the tabs of a and x side by side, x on the right
		return (SIDEBAR + 3 * (1280 - SIDEBAR) // 4, self.title_height() // 2)

	def test_tab_onto_desk_title(self):
		self.two_desks()
		th = self.title_height()
		self.drag(self.x_tab(), (SIDEBAR // 2, th + th // 2))
		self.assertEqual(self.ws_shape(), "tabbed[desks[tabbed[a] tabbed[b x]]]")
		self.assertEqual(focused(self.sway.tree())["name"], "x")

	def test_tab_onto_empty_sidebar(self):
		self.two_desks()
		self.drag(self.x_tab(), (SIDEBAR // 2, 400))
		self.assertEqual(self.ws_shape(),
			"tabbed[desks[tabbed[a] tabbed[b] tabbed[x]]]")

	def test_reorder_desks(self):
		self.two_desks()
		th = self.title_height()
		self.drag((SIDEBAR // 2, th // 2), (SIDEBAR // 2, 2 * th - 2))
		self.assertEqual(desk_names(self.sway.tree()), ["b", "a"])

	def test_click_below_titles_does_nothing(self):
		self.two_desks()
		self.sway.cmd("[title=x] focus")
		self.click((SIDEBAR // 2, 400))
		self.assertEqual(focused(self.sway.tree())["name"], "x")

	def test_window_from_outside(self):
		self.sway.spawn("w")
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("[title=w] focus")
		self.sway.cmd("layout splith")
		self.assertEqual(self.ws_shape(), "splith[w desks[tabbed[a]]]")
		th = self.title_height()
		self.drag((320, th // 2), (640 + SIDEBAR // 2, th // 2))
		self.assertEqual(self.ws_shape(), "splith[desks[tabbed[a w]]]")

	def test_drop_on_window_hidden_before_redraw(self):
		self.sway.spawn("a")
		self.sway.spawn("b")
		self.sway.cmd("layout splith")
		self.settle()
		a = self.sway.view("a")
		b = self.sway.view("b")
		title = (a["rect"]["x"] + a["rect"]["width"] // 2,
			a["rect"]["y"] - a["deco_rect"]["height"] // 2)
		center = (b["rect"]["x"] + b["rect"]["width"] // 2,
			b["rect"]["y"] + b["rect"]["height"] // 2)
		edge = (b["rect"]["x"] + b["rect"]["width"] - 5, center[1])
		for end in (center, edge):
			# One message, so the scene still shows b when the drag ends
			self.sway.cmd("[title=b] move scratchpad; "
				"seat seat0 cursor set %d %d; " % title +
				"seat seat0 cursor press button1; "
				"seat seat0 cursor set %d %d; " % (title[0], title[1] + 40) +
				"seat seat0 cursor set %d %d; " % end +
				"seat seat0 cursor release button1")
			self.assertEqual(self.ws_shape(), "splith[a]")
			self.sway.cmd("[title=b] scratchpad show; [title=b] floating disable")
			self.sway.cmd("[title=a] focus")
			self.assertEqual(self.ws_shape(), "splith[a b]")
			self.settle()

	def test_desk_does_not_swap_with_window(self):
		self.two_desks()
		th = self.title_height()
		before = self.ws_shape()
		self.drag((SIDEBAR // 2, th + th // 2), (800, 500))
		self.assertEqual(self.ws_shape(), before)


if __name__ == "__main__":
	unittest.main()
