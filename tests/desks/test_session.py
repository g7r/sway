import json
import os
import selectors
import shutil
import subprocess
import tempfile
import time
import unittest

from swaytest import (SwayTestCase, HERE, LOG_PROBLEMS, Sway, desk_names,
	desks_of, find_all, find_one, focused)

CLIENT = None
BUILD_DIR = None
PROTOCOLS = ("stable/xdg-shell/xdg-shell.xml",
	"staging/xdg-session-management/xdg-session-management-v1.xml")


def setUpModule():
	global CLIENT, BUILD_DIR
	BUILD_DIR = tempfile.mkdtemp(prefix="session-client-")
	pkgdatadir = subprocess.run(["pkg-config", "--variable=pkgdatadir",
		"wayland-protocols"], check=True, capture_output=True,
		text=True).stdout.strip()
	sources = [os.path.join(HERE, "session_client.c")]
	for xml in PROTOCOLS:
		path = os.path.join(pkgdatadir, xml)
		base = os.path.join(BUILD_DIR,
			os.path.basename(xml)[:-len(".xml")])
		subprocess.run(["wayland-scanner", "client-header", path,
			base + "-client-protocol.h"], check=True)
		subprocess.run(["wayland-scanner", "private-code", path,
			base + "-protocol.c"], check=True)
		sources.append(base + "-protocol.c")
	flags = subprocess.run(["pkg-config", "--cflags", "--libs",
		"wayland-client"], check=True, capture_output=True,
		text=True).stdout.split()
	CLIENT = os.path.join(BUILD_DIR, "session_client")
	subprocess.run(["cc", "-o", CLIENT, "-I", BUILD_DIR] + sources + flags,
		check=True)


def tearDownModule():
	shutil.rmtree(BUILD_DIR, ignore_errors=True)


class Client:
	def __init__(self, sway, args):
		self.proc = subprocess.Popen([CLIENT] + list(args),
			env=sway.client_env, stdout=subprocess.PIPE, bufsize=0)
		sway.clients.append(self.proc)
		self.selector = selectors.DefaultSelector()
		self.selector.register(self.proc.stdout, selectors.EVENT_READ)
		self.pending = b""
		self.lines = []

	def expect(self, prefix, timeout=5):
		deadline = time.monotonic() + timeout
		while True:
			for line in self.lines:
				if line.startswith(prefix):
					return line
			left = deadline - time.monotonic()
			if left <= 0 or not self.selector.select(left):
				raise AssertionError("client did not print %r, got %r"
					% (prefix, self.lines))
			# Unbuffered, so that select() sees every line not read yet
			data = os.read(self.proc.stdout.fileno(), 4096)
			if not data:
				raise AssertionError("client exited, got %r" % self.lines)
			*complete, self.pending = (self.pending + data).split(b"\n")
			self.lines.extend(line.decode() for line in complete)

	def session_id(self):
		return self.expect("created ").split()[1]

	def kill(self):
		self.proc.kill()
		self.proc.wait()


def views(tree):
	return find_all(tree, lambda n: n.get("app_id") == "sessiontest")


class SessionTest(SwayTestCase):
	def start(self, *args):
		return Client(self.sway, args)

	def kill(self, client):
		client.kill()
		self.sway.wait_for(lambda t: not views(t), "the client's windows to go")

	def assert_shape(self, expected):
		self.sway.eventually(lambda: self.assertEqual(expected, self.ws_shape()))

	def state_path(self):
		return os.path.join(self.tmpdir, "state", "sway", "xdg-sessions.json")

	def restart_sway(self):
		# sway goes first, with the windows still shown, as on a reboot
		self.sway.proc.terminate()
		self.sway.proc.wait(timeout=5)
		self.sway.stop()
		with open(self.sway.log_path, errors="replace") as f:
			problems = [line for line in f if any(p in line for p in LOG_PROBLEMS)]
		self.assertEqual([], problems)
		os.rename(self.sway.log_path, self.sway.log_path + ".before-restart")
		self.sway = Sway(self.tmpdir, self.extra_config)

	def desk_ids(self):
		(desks,) = desks_of(self.sway.tree())
		return {d["desk"]["name"]: d.get("props", {}).get("_id")
			for d in desks["nodes"]}

	def test_restores_toplevels_into_their_desks_in_order(self):
		self.sway.cmd("desk new A")
		self.sway.spawn("a")
		self.sway.cmd("desk new B")
		self.sway.spawn("b")
		client = self.start("w1", "w2", "w3")
		session = client.session_id()
		client.expect("mapped w3")
		self.sway.cmd("[title=^w1$] move container to desk A")
		self.sway.cmd("[title=^w3$] move container to desk A")
		self.assert_shape("desks[tabbed[a w1 w3] tabbed[b w2]]")
		self.kill(client)
		self.sway.cmd("[title=^b$] focus")

		client = self.start("-s", session, "w3:restore", "w2:restore",
			"w1:restore")
		client.expect("restored")
		for name in ("w3", "w2", "w1"):
			client.expect("toplevel-restored " + name)
		self.assert_shape("desks[tabbed[a w1 w3] tabbed[b w2]]")
		self.assertEqual("b", focused(self.sway.tree())["name"])

	def test_recreates_a_desk_that_left_with_its_windows(self):
		self.sway.cmd("desk new A")
		self.sway.spawn("a")
		client = self.start("w1", "w2")
		session = client.session_id()
		client.expect("mapped w2")
		self.sway.cmd("desk new C")
		self.sway.cmd("[title=^w1$] move container to desk C")
		self.sway.cmd("[title=^w2$] move container to desk C")
		self.sway.cmd("desk new D")
		self.sway.spawn("d")
		self.assert_shape("desks[tabbed[a] tabbed[w1 w2] tabbed[d]]")
		self.kill(client)
		self.sway.eventually(lambda: self.assertEqual(["A", "D"],
			desk_names(self.sway.tree())))

		client = self.start("-s", session, "w2:restore", "w1:restore")
		client.expect("mapped w1")
		self.assert_shape("desks[tabbed[a] tabbed[w1 w2] tabbed[d]]")
		self.assertEqual(["A", "C", "D"], desk_names(self.sway.tree()))

	def test_moves_a_window_added_after_it_was_shown(self):
		self.sway.cmd("desk new A")
		self.sway.spawn("a")
		self.sway.cmd("desk new B")
		self.sway.spawn("b")
		client = self.start("w1")
		session = client.session_id()
		client.expect("mapped w1")
		self.sway.cmd("[title=^w1$] move container to desk A")
		self.kill(client)
		self.sway.cmd("[title=^b$] focus")

		client = self.start("-s", session, "w1:late")
		client.expect("mapped w1")
		self.assert_shape("desks[tabbed[a w1] tabbed[b]]")
		self.sway.eventually(lambda: self.assertEqual("b",
			focused(self.sway.tree())["name"]))
		self.assertNotIn("toplevel-restored w1", client.lines)

	def test_restores_a_floating_window(self):
		client = self.start("w1")
		session = client.session_id()
		client.expect("mapped w1")
		self.sway.cmd("[title=^w1$] floating enable, move position 100 120")
		rect = self.settled_floating_rect()
		self.kill(client)

		client = self.start("-s", session, "w1:restore")
		client.expect("toplevel-restored w1")
		self.assertEqual(rect, self.settled_floating_rect())

	def settled_floating_rect(self):
		# The client follows each configure with a new buffer
		def rect():
			found = views(self.sway.tree())
			self.assertEqual(1, len(found))
			self.assertEqual("user_on", found[0]["floating"])
			return found[0]["rect"]
		last = self.sway.eventually(rect)
		while True:
			time.sleep(0.3)
			current = rect()
			if current == last:
				return current
			last = current

	def test_recreates_a_workspace_that_left_with_its_windows(self):
		self.sway.spawn("a")
		client = self.start("w1", "w2")
		session = client.session_id()
		client.expect("mapped w2")
		self.sway.cmd("[title=^w1$] move container to workspace 9")
		self.sway.cmd("[title=^w2$] move container to workspace 9")
		self.assertEqual("w1 w2", self.ws_shape("9"))
		self.kill(client)
		self.sway.wait_for(lambda t: not find_all(t, lambda n:
			n.get("type") == "workspace" and n.get("name") == "9"),
			"workspace 9 to go")

		client = self.start("-s", session, "w2:restore", "w1:restore")
		client.expect("mapped w1")
		self.sway.eventually(lambda: self.assertEqual("w1 w2",
			self.ws_shape("9")))
		self.assertEqual("a", self.ws_shape("1"))

	def test_saves_the_sessions_once_windows_leave(self):
		client = self.start("w1")
		session = client.session_id()
		client.expect("mapped w1")
		self.kill(client)

		def saved():
			self.assertTrue(os.path.exists(self.state_path()))
			with open(self.state_path()) as f:
				state = json.load(f)
			self.assertEqual([session], [s["id"] for s in state["sessions"]])
			self.assertEqual(["w1"], [t["name"]
				for t in state["sessions"][0]["toplevels"]])
		self.sway.eventually(saved, timeout=5)

	def test_finds_recreated_desks_by_id_after_a_restart(self):
		self.sway.cmd("desk new A")
		self.sway.spawn("a")
		self.sway.cmd("desk set _id desk-a")
		self.sway.cmd("desk new B")
		self.sway.spawn("b")
		self.sway.cmd("desk set _id desk-b")
		client = self.start("w1", "w2", "w3")
		session = client.session_id()
		client.expect("mapped w3")
		self.sway.cmd("[title=^w1$] move container to desk A")
		self.assert_shape("desks[tabbed[a w1] tabbed[b w2 w3]]")
		self.restart_sway()

		# What a tool restoring desks with their properties does
		self.sway.cmd("desk new A; desk set _id desk-a")
		self.sway.spawn("a")
		self.sway.cmd("desk new B; desk set _id desk-b")
		self.sway.spawn("b")
		self.sway.cmd("[title=^b$] focus")
		client = self.start("-s", session, "w3:restore", "w1:restore",
			"w2:restore")
		client.expect("restored")
		client.expect("mapped w2")
		self.assert_shape("desks[tabbed[a w1] tabbed[b w2 w3]]")
		self.assertEqual("b", focused(self.sway.tree())["name"])

	def test_recreates_desks_after_a_restart(self):
		self.sway.cmd("desk new A")
		self.sway.spawn("a")
		self.sway.cmd("desk new")
		self.sway.spawn("b")
		self.sway.cmd("desk set stage impl")
		client = self.start("w1", "w2")
		session = client.session_id()
		client.expect("mapped w2")
		self.sway.cmd("[title=^w1$] move container to desk A")
		self.restart_sway()

		self.sway.spawn("other")
		client = self.start("-s", session, "w2:restore", "w1:restore")
		client.expect("mapped w1")
		self.assert_shape("other desks[tabbed[w1] tabbed[w2]]")
		(desks,) = desks_of(self.sway.tree())
		first, second = desks["nodes"]
		self.assertEqual({"name": "A", "name_is_manual": True}, first["desk"])
		self.assertFalse(second["desk"]["name_is_manual"])
		self.assertEqual("impl", second["props"]["stage"])
		self.assertTrue(first["props"]["_id"])
		self.assertNotEqual(first["props"]["_id"], second["props"]["_id"])

	def test_starts_a_new_session_for_an_unknown_id(self):
		self.sway.spawn("a")
		client = self.start("-s", "unknown", "w1:restore")
		self.assertNotEqual("unknown", client.session_id())
		client.expect("mapped w1")
		self.assertNotIn("toplevel-restored w1", client.lines)
		self.assert_shape("a w1")

	def test_another_client_takes_the_session_over(self):
		first = self.start("w1")
		session = first.session_id()
		first.expect("mapped w1")
		second = self.start("-s", session)
		second.expect("restored")
		first.expect("replaced")


if __name__ == "__main__":
	unittest.main()
