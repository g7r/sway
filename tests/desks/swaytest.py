"""Run a headless sway from the build tree and drive it over IPC.

Run from this directory, after building sway into ../../build:

    python3 -m unittest

Needs foot and grim. SWAYTEST_SWAY picks another sway binary (for example an
ASan build), SWAYTEST_TMPDIR the directory for logs and screenshots, and
SWAYTEST_KEEP=1 keeps them for passing tests too. test_fuzz takes
SWAYTEST_SEED and SWAYTEST_STEPS.
"""

import json
import os
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE_ROOT = os.path.dirname(os.path.dirname(HERE))
SWAY = os.environ.get("SWAYTEST_SWAY",
	os.path.join(SOURCE_ROOT, "build", "sway", "sway"))

IPC_MAGIC = b"i3-ipc"
IPC_COMMAND = 0
IPC_SUBSCRIBE = 2
IPC_GET_TREE = 4

BASE_CONFIG = """\
xwayland disable
swaybg_command -
output HEADLESS-1 mode 1280x800 position 0 0
font pango:monospace 10
default_border normal 2
focus_follows_mouse no
"""


LOG_PROBLEMS = (
	"Refusing to focus a destroyed",
	"ERROR: AddressSanitizer",
	"runtime error:",
	"[ERROR] [sway/tree/",
)


class IpcError(Exception):
	pass


class Ipc:
	def __init__(self, path):
		self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
		self.sock.connect(path)

	def close(self):
		self.sock.close()

	def _recv_exact(self, n):
		data = b""
		while len(data) < n:
			chunk = self.sock.recv(n - len(data))
			if not chunk:
				raise IpcError("connection closed")
			data += chunk
		return data

	def send(self, msg_type, payload=""):
		body = payload.encode()
		self.sock.sendall(IPC_MAGIC + struct.pack("=II", len(body), msg_type)
			+ body)

	def recv(self):
		header = self._recv_exact(len(IPC_MAGIC) + 8)
		length, msg_type = struct.unpack("=II", header[len(IPC_MAGIC):])
		return msg_type, json.loads(self._recv_exact(length))

	def request(self, msg_type, payload=""):
		self.send(msg_type, payload)
		return self.recv()[1]

	def collect(self, timeout=0.3):
		"""Events received until none arrives for `timeout` seconds."""
		self.sock.settimeout(timeout)
		events = []
		try:
			while True:
				msg_type, payload = self.recv()
				events.append((msg_type & 0x7fffffff, payload))
		except socket.timeout:
			pass
		finally:
			self.sock.settimeout(None)
		return events


class Sway:
	"""A headless sway instance with its own sockets and config."""

	def __init__(self, tmpdir, extra_config=""):
		self.tmpdir = tmpdir
		# sun_path is limited to 108 bytes, too short for a nested tmpdir.
		self.sock_dir = tempfile.mkdtemp(prefix="swaytest-",
			dir=os.environ.get("XDG_RUNTIME_DIR"))
		self.sock_path = os.path.join(self.sock_dir, "sway.sock")
		self.log_path = os.path.join(tmpdir, "sway.log")
		config_path = os.path.join(tmpdir, "config")
		with open(config_path, "w") as f:
			f.write(BASE_CONFIG + extra_config)

		env = dict(os.environ)
		for var in ("WAYLAND_DISPLAY", "DISPLAY", "SWAYSOCK", "I3SOCK"):
			env.pop(var, None)
		env.update({
			"WLR_BACKENDS": "headless",
			"WLR_RENDERER": "pixman",
			"WLR_LIBINPUT_NO_DEVICES": "1",
			"WLR_HEADLESS_OUTPUTS": "1",
			"SWAYSOCK": self.sock_path,
			# Each instance gets the first free wayland-N name, the one the
			# previous instance had. A window that instance's exec opened late
			# would connect to this one if both lived in the same directory.
			"XDG_RUNTIME_DIR": self.sock_dir,
			# Keeps the saved XDG sessions inside the test
			"XDG_STATE_HOME": os.path.join(tmpdir, "state"),
		})
		self.log = open(self.log_path, "w")
		self.proc = subprocess.Popen([SWAY, "-d", "-c", config_path],
			env=env, stdout=self.log, stderr=subprocess.STDOUT)
		self.wayland_display = self._wait_for_display()
		self.ipc = Ipc(self.sock_path)
		self.client_env = dict(env)
		self.client_env["WAYLAND_DISPLAY"] = self.wayland_display
		self.clients = []
		self.subscriptions = []

	def _wait_for_display(self):
		pattern = re.compile(r"Running compositor on wayland display '([^']+)'")
		deadline = time.monotonic() + 10
		while time.monotonic() < deadline:
			if self.proc.poll() is not None:
				raise RuntimeError("sway exited, see " + self.log_path)
			with open(self.log_path) as f:
				m = pattern.search(f.read())
			if m and os.path.exists(self.sock_path):
				return m.group(1)
			time.sleep(0.05)
		raise RuntimeError("sway did not start, see " + self.log_path)

	def stop(self):
		for c in self.clients:
			if c.poll() is None:
				c.terminate()
		for c in self.clients:
			try:
				c.wait(timeout=5)
			except subprocess.TimeoutExpired:
				c.kill()
		self.ipc.close()
		for ipc in self.subscriptions:
			ipc.close()
		self.proc.terminate()
		try:
			self.proc.wait(timeout=5)
		except subprocess.TimeoutExpired:
			self.proc.kill()
		self.log.close()
		shutil.rmtree(self.sock_dir, ignore_errors=True)

	def subscribe(self, events):
		ipc = Ipc(self.sock_path)
		reply = ipc.request(IPC_SUBSCRIBE, json.dumps(events))
		if not reply.get("success"):
			raise IpcError("subscribe failed")
		self.subscriptions.append(ipc)
		return ipc

	def cmd(self, command):
		"""Run a command, raise if any part of it fails."""
		results = self.ipc.request(IPC_COMMAND, command)
		for r in results:
			if not r.get("success"):
				raise IpcError("%r: %s" % (command, r.get("error")))
		return results

	def cmd_result(self, command):
		return self.ipc.request(IPC_COMMAND, command)

	def tree(self):
		return self.ipc.request(IPC_GET_TREE)

	def spawn(self, title, app_id="swaytest"):
		"""Open a foot window titled `title` and wait for it to map."""
		before = len(find_all(self.tree(), lambda n: n.get("pid")))
		proc = subprocess.Popen(["foot", "-a", app_id, "-T", title,
			"-o", "font=monospace:size=8", "sh", "-c", "sleep 1000"],
			env=self.client_env, stdout=subprocess.DEVNULL,
			stderr=subprocess.DEVNULL)
		self.clients.append(proc)
		# foot asks for server-side decorations right after it maps
		self.wait_for(lambda t: any(n.get("name") == title
			and n.get("border") != "csd" for n in find_all(t,
			lambda n: n.get("pid"))) and len(find_all(t,
			lambda n: n.get("pid"))) > before, "window %r to map" % title)
		return self.view(title)

	def exec_window(self, title, app_id="swaytest"):
		"""Like spawn(), but through sway's exec, without waiting."""
		self.cmd("exec foot -a %s -T %s -o font=monospace:size=8 "
			"sh -c 'sleep 1000'" % (app_id, title))

	def view(self, title):
		views = find_all(self.tree(), lambda n: n.get("name") == title
			and n.get("pid"))
		if len(views) != 1:
			raise AssertionError("expected one view %r, got %d"
				% (title, len(views)))
		return views[0]

	def wait_for(self, pred, what, timeout=5):
		deadline = time.monotonic() + timeout
		while time.monotonic() < deadline:
			tree = self.tree()
			if pred(tree):
				return tree
			time.sleep(0.05)
		raise AssertionError("timed out waiting for " + what)

	def eventually(self, check, timeout=5):
		"""Retry check() until it stops raising AssertionError."""
		deadline = time.monotonic() + timeout
		while True:
			try:
				return check()
			except AssertionError:
				if time.monotonic() > deadline:
					raise
				time.sleep(0.05)

	def screenshot(self, name):
		path = os.path.join(self.tmpdir, name + ".png")
		# Let the last transaction reach the screen.
		time.sleep(0.2)
		subprocess.run(["grim", path], env=self.client_env, check=True)
		return path


def find_all(node, pred):
	found = []
	stack = [node]
	while stack:
		n = stack.pop()
		if pred(n):
			found.append(n)
		stack.extend(reversed(n.get("nodes", []) + n.get("floating_nodes", [])))
	return found


def find_one(node, pred):
	found = find_all(node, pred)
	if len(found) != 1:
		raise AssertionError("expected one node, got %d" % len(found))
	return found[0]


def find_by_id(node, con_id):
	return find_one(node, lambda n: n.get("id") == con_id)


def parent_of(tree, con_id):
	return find_one(tree, lambda n: any(c.get("id") == con_id
		for c in n.get("nodes", []) + n.get("floating_nodes", [])))


def focused(tree):
	return find_one(tree, lambda n: n.get("focused"))


def workspace(tree, name="1"):
	return find_one(tree, lambda n: n.get("type") == "workspace"
		and n.get("name") == name)


def desks_of(tree, ws="1"):
	return find_all(workspace(tree, ws), lambda n: n.get("desks"))


def desk_names(tree, ws="1"):
	(desks,) = desks_of(tree, ws)
	return [d["desk"]["name"] for d in desks["nodes"]]


def shape(node):
	"""Compact layout string, e.g. "desks[tabbed[a b] tabbed[c]]"."""
	if node.get("pid"):
		return node.get("name")
	children = " ".join(shape(c) for c in node.get("nodes", []))
	layout = "desks" if node.get("desks") else node.get("layout")
	return "%s[%s]" % (layout, children)


class SwayTestCase(unittest.TestCase):
	extra_config = ""

	def setUp(self):
		base = os.environ.get("SWAYTEST_TMPDIR")
		if base:
			os.makedirs(base, exist_ok=True)
		self.tmpdir = tempfile.mkdtemp(prefix=self.id().split(".")[-1] + "-",
			dir=base)
		self.sway = Sway(self.tmpdir, self.extra_config)

	def tearDown(self):
		self.sway.stop()
		with open(self.sway.log_path, errors="replace") as f:
			problems = [line for line in f if any(p in line for p in LOG_PROBLEMS)]
		if problems:
			self.fail("sway reported problems, see %s:\n%s"
				% (self.sway.log_path, "".join(problems[:5])))
		passed = getattr(self._outcome, "success", True)
		if passed and not os.environ.get("SWAYTEST_KEEP"):
			shutil.rmtree(self.tmpdir, ignore_errors=True)

	def ws_shape(self, name="1"):
		ws = workspace(self.sway.tree(), name)
		return " ".join(shape(c) for c in ws.get("nodes", []))
