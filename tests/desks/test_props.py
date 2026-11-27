import unittest

from swaytest import SwayTestCase, desks_of, focused, workspace

STYLES = """\
prop_style stage new N
prop_style stage recon R #3584e4
prop_style stage impl I #e5a50a
prop_style agent working W
prop_style agent waiting Q urgent
"""


class PropsTest(SwayTestCase):
	extra_config = ("workspace_layout tabbed\n"
		"hide_edge_borders --i3 none\n" + STYLES)

	def desk(self, index=0):
		return desks_of(self.sway.tree())[0]["nodes"][index]

	def test_desk_set_and_cycle(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk set stage impl")
		self.assertEqual(self.desk()["props"], {"stage": "impl"})
		self.sway.cmd("desk set stage next")
		self.assertEqual(self.desk()["props"], {"stage": "new"})
		self.sway.cmd("desk set stage next")
		self.assertEqual(self.desk()["props"], {"stage": "recon"})
		self.sway.cmd("desk set stage prev")
		self.assertEqual(self.desk()["props"], {"stage": "new"})
		self.sway.cmd("desk unset stage")
		self.assertNotIn("props", self.desk())

	def test_cycle_without_styles_fails(self):
		self.sway.cmd("desk new")
		result = self.sway.cmd_result("desk set color next")
		self.assertFalse(result[0]["success"])

	def test_urgent_window_prop(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("[title=a] prop set agent waiting")
		tree = self.sway.tree()
		self.assertTrue(self.sway.view("a")["urgent"])
		self.assertEqual(self.sway.view("a")["props"], {"agent": "waiting"})
		self.assertTrue(self.desk(0)["urgent"])
		self.assertFalse(self.desk(1)["urgent"])
		self.assertTrue(workspace(tree)["urgent"])
		self.sway.screenshot("urgent")
		self.sway.cmd("[title=a] prop set agent working")
		self.assertFalse(self.sway.view("a")["urgent"])
		self.assertFalse(workspace(self.sway.tree())["urgent"])

	def test_urgent_desk_prop(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk set agent waiting")
		self.assertTrue(self.desk()["urgent"])

	def test_props_survive_reload_of_styles(self):
		self.sway.cmd("desk new")
		self.sway.spawn("a")
		self.sway.cmd("desk set stage impl")
		self.sway.cmd("prop_style stage impl X #ff0000")
		self.assertEqual(self.desk()["props"], {"stage": "impl"})

	def test_underscore_props_do_not_show(self):
		self.sway.cmd("desk new Review")
		self.sway.spawn("a")
		with open(self.sway.screenshot("plain"), "rb") as f:
			plain = f.read()
		self.sway.cmd("desk set _id 1234; [title=a] prop set _note hidden")
		with open(self.sway.screenshot("hidden"), "rb") as f:
			self.assertEqual(plain, f.read())
		self.sway.cmd("desk set note shown")
		with open(self.sway.screenshot("shown"), "rb") as f:
			self.assertNotEqual(plain, f.read())

	def test_screenshot(self):
		self.sway.cmd("desk new Review")
		self.sway.spawn("a")
		self.sway.spawn("b")
		self.sway.cmd("desk set stage impl")
		self.sway.cmd("[title=a] prop set agent working")
		self.sway.cmd("[title=b] prop set note free text")
		self.sway.cmd("desk new Release")
		self.sway.spawn("c")
		self.sway.cmd("desk set stage recon")
		self.sway.cmd("focus desk 1")
		self.sway.screenshot("props")


if __name__ == "__main__":
	unittest.main()
