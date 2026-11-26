"""Clipboard and CLI checks. Run through make check under Xvfb."""

import json
import os
import pathlib
import pty
import random
import select
import socket
import sqlite3
import struct
import subprocess as sp
import sys
import tempfile
import time
import zlib

CLIP, FIXTURE = [str(pathlib.Path(p).resolve()) for p in sys.argv[1:]]
TEXT = "text/plain;charset=utf-8"


def eventually(check, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = check()
        if value:
            return value
        time.sleep(0.025)
    raise AssertionError("condition timed out")


def png():
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    width, height = 1536, 1024
    noise = random.Random(12345).randbytes(width * height * 3)
    stride = width * 3
    pixels = b"".join(b"\0" + noise[i : i + stride] for i in range(0, len(noise), stride))
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(pixels))
        + chunk(b"IEND", b"")
    )


class Session:
    def __init__(self, root):
        self.root = root
        self.env = dict(
            os.environ,
            XDG_CONFIG_HOME=str(root / "config"),
            XDG_STATE_HOME=str(root / "state"),
            XDG_RUNTIME_DIR=str(root / "run"),
        )
        self.config = root / "config/clip/config.ini"
        self.config.parent.mkdir(parents=True)
        self.socket = root / "run/clip/clip.sock"
        self.db = root / "state/clip/history.sqlite3"
        self.processes = []
        self.log = (root / "daemon.log").open("w+b")
        self.daemon = None

    def close(self):
        for process in reversed(self.processes):
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=2)
                except sp.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=2)
            if process.stdout:
                process.stdout.close()
        self.log.close()

    def run(self, *args, data=None, ok=True):
        kwargs = {"input": data} if data is not None else {"stdin": sp.DEVNULL}
        result = sp.run(
            [CLIP, *map(str, args)], **kwargs, capture_output=True, env=self.env, timeout=12
        )
        assert (result.returncode == 0) == ok, (args, result.returncode, result.stderr)
        if ok:
            assert not result.stderr, result.stderr
            return result.stdout
        assert result.stderr and not result.stdout, (args, result)
        return result.stderr

    def start(self, settings=""):
        self.config.write_text(settings)
        self.daemon = sp.Popen([CLIP, "daemon"], env=self.env, stderr=self.log, stdin=sp.DEVNULL)
        self.processes.append(self.daemon)

        def ready():
            assert self.daemon.poll() is None, (self.root / "daemon.log").read_text()
            return sp.run(
                [CLIP, "list", "--json"], env=self.env, capture_output=True, timeout=2
            ).returncode == 0

        eventually(ready)
        for path in (self.db, self.socket):
            assert path.stat().st_mode & 0o777 == 0o600, path

    def stop(self):
        self.daemon.terminate()
        assert self.daemon.wait(timeout=5) == 0
        assert not self.socket.exists()

    def listing(self):
        return json.loads(self.run("list", "--json"))

    def confirm(self, *args, answer, prompt):
        master, slave = pty.openpty()
        try:
            os.write(master, answer)
            result = sp.run(
                [CLIP, *map(str, args)], stdin=slave, capture_output=True, env=self.env,
                timeout=8,
            )
            assert result.returncode == 0, result.stderr
            assert result.stdout == b"" and result.stderr.startswith(prompt), result
        finally:
            os.close(slave)
            os.close(master)

    def entry(self, format):
        def check():
            rows = self.listing()
            return next((r for r in rows if format in {f["type"] for f in r["formats"]}), None)

        return eventually(check)

    def files(self, pairings):
        args = []
        for i, (name, data) in enumerate(pairings.items()):
            path = self.root / f"payload-{i}"
            path.write_bytes(data)
            args += [name, str(path)]
        return args

    def owner(self, pairings, selection="CLIPBOARD", mode="normal"):
        process = sp.Popen(
            [FIXTURE, "owner", selection, mode, *self.files(pairings)],
            stdout=sp.PIPE, bufsize=0,
        )
        self.processes.append(process)
        self.await_owner(process, b"ready\n")
        return process

    @staticmethod
    def await_owner(process, expected):
        assert select.select([process.stdout], [], [], 5)[0], expected
        assert process.stdout.readline() == expected

    def assert_multiple(self, pairings):
        sp.run([FIXTURE, "multiple", *self.files(pairings)], check=True, timeout=10)

    def get_x(self, format):
        return sp.run(
            ["xclip", "-selection", "clipboard", "-out", "-target", format],
            check=True, capture_output=True, timeout=12,
        ).stdout


def workflow(root):
    root.mkdir()
    session = Session(root)
    try:
        session.start()
        assert session.listing() == []
        session.run("daemon", ok=False)
        assert session.run("restore", "--from-menu", data=b"") == b""
        assert session.run("restore", "--from-menu", data=b"\n") == b""
        assert session.run("restore", "--from-menu", data=b"unexpected", ok=False)
        key = int(session.run("push", data=b"Pushed only"))
        session.run(ok=False)
        assert session.run("get", key, "--type", TEXT) == b"Pushed only"
        session.run(data=b"ciao\n")
        assert session.run() == b"ciao\n"
        assert session.get_x("UTF8_STRING") == b"ciao\n"
        assert len(session.listing()) == 2

        rich = {"UTF8_STRING": "🙋 hello\nworld\t!".encode(), "text/html": b"<b>hello</b>"}
        session.owner(rich)
        captured = session.entry("text/html")
        assert captured["source"] == "clipboard"
        assert captured["preview"] == "🙋 hello world !"
        assert {f["type"]: f["size"] for f in captured["formats"]} == {
            f: len(data) for f, data in rich.items()
        }
        assert captured["size"] == sum(map(len, rich.values()))
        assert session.run() == rich["UTF8_STRING"]
        assert session.run("get", captured["id"], "--type", TEXT) == rich["UTF8_STRING"]
        menu = session.run("list", "--menu")
        assert menu.splitlines()[0] == f'{captured["id"]}\t🙋 hello world !'.encode()
        session.run("restore", "--from-menu", data=menu.splitlines()[0] + b"\n")
        session.assert_multiple(rich)
        assert len(session.listing()) == 3

        files = {
            "text/uri-list": b"file:///tmp/a%20b\r\nfile:///tmp/c\r\n",
            "x-special/gnome-copied-files": b"cut\nfile:///tmp/a%20b\nfile:///tmp/c",
            "application/x-kde-cutselection": b"1",
            "application/x-clip-test-u32": bytes.fromhex("ad be ce ff"),
        }
        session.owner(files)
        file_id = session.entry("x-special/gnome-copied-files")["id"]
        session.run("restore", file_id)
        session.assert_multiple(dict(list(files.items())[:2]))
        session.assert_multiple(dict(list(files.items())[2:]))
        for form, original in files.items():
            assert session.run("get", file_id, "--type", form) == original

        image = png()
        assert len(image) > 4 * 1024 * 1024
        session.owner({"image/png": image})
        image_id = session.entry("image/png")["id"]
        assert session.run("get", image_id, "--type", "image/png") == image

        image_file = root / "large.png"
        image_file.write_bytes(image)
        xclip = sp.Popen(
            ["xclip", "-quiet", "-selection", "clipboard", "-target", "image/png", "-in",
             str(image_file)],
            stderr=session.log,
        )
        session.processes.append(xclip)

        def xclip_entry():
            assert xclip.poll() is None, (root / "daemon.log").read_text()
            entry = session.listing()[0]
            return entry if entry["id"] > image_id else None

        xclip_id = eventually(xclip_entry)["id"]
        assert session.run("get", xclip_id, "--type", "image/png") == image
        assert session.get_x("image/png") == image
        assert session.run() == image

        session.run("restore", image_id)
        assert session.get_x("image/png") == image

        opaque = b"\x00\xff\x00\n\r\t" + bytes(range(256)) * 300
        identifier = int(session.run("push", "--type", "application/octet-stream", data=opaque))
        shell = sp.run(
            ["sh", "-ec", '"$1" get "$2" --type application/octet-stream | cat', "sh", CLIP,
             str(identifier)], check=True, capture_output=True, env=session.env, timeout=12,
        )
        assert shell.stdout == opaque
        session.run("copy", "--type", "application/octet-stream", data=opaque)
        assert session.get_x("application/octet-stream") == opaque

        before = session.listing()
        session.owner({"UTF8_STRING": b"DO_NOT_CAPTURE", "x-kde-passwordManagerHint": b"secret"})
        assert b"excluded" in session.run(ok=False)
        session.owner({"UTF8_STRING": b"primary-only"}, selection="PRIMARY")
        time.sleep(0.12)
        assert session.listing() == before
        assert b"DO_NOT_CAPTURE" not in (root / "daemon.log").read_bytes()

        old = session.owner(
            {"UTF8_STRING": b"incomplete", "application/x-withheld": b"hold"}, mode="hold"
        )
        session.await_owner(old, b"reading\n")
        session.owner({"application/x-replacement": b"replacement"})
        session.entry("application/x-replacement")
        assert len(session.listing()) == len(before) + 1
        assert all(r["preview"] != "incomplete" for r in session.listing())

        before = session.listing()
        session.stop()
        session.start()
        assert session.listing() == before
        assert session.run("get", image_id, "--type", "image/png") == image
        session.run("restore", file_id)
        session.assert_multiple(dict(list(files.items())[:2]))
        assert session.listing() == before

        with sqlite3.connect(session.db) as db:
            assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
            assert db.execute(
                "SELECT typeof(payload), length(payload) FROM formats WHERE clip_id=?",
                (image_id,),
            ).fetchone() == ("blob", len(image))
    finally:
        session.close()


def limits(root):
    root.mkdir()
    session = Session(root)
    settings = """[history]
max_entries=2
max_bytes=12
[capture]
primary=true
exclude_formats=application/x-omit
exclude_offers=application/x-private*
"""
    try:
        session.start(settings)
        ids = [int(session.run("push", data=v)) for v in (b"12", b"34", b"56")]
        assert [item["id"] for item in session.listing()] == ids[:0:-1]
        assert session.run("get", ids[0], "--type", TEXT, ok=False)
        big = int(session.run("push", data=b"01234567890"))
        assert [item["id"] for item in session.listing()] == [big]
        session.run("push", data=b"x" * 13, ok=False)
        assert [item["id"] for item in session.listing()] == [big]
        session.owner({"UTF8_STRING": b"yes", "application/x-omit": b"no"}, selection="PRIMARY")
        primary = session.entry("UTF8_STRING")
        assert primary["source"] == "primary" and len(primary["formats"]) == 1
        assert len(session.listing()) == 1  # byte eviction keeps a newest-first prefix

        session.owner({"UTF8_STRING": b"no", "application/x-private-marker": b"x"})
        time.sleep(0.1)
        assert session.listing() == [primary]
        # A v1 socket client can fetch JSON without invoking the CLI.
        with socket.socket(socket.AF_UNIX) as sock:
            sock.connect(str(session.socket))
            sock.sendall(struct.pack(">4sBBHQQ", b"CLP1", 3, 0, 0, 0, 0))
            stream = sock.makefile("rb")
            magic, status, body, name, ident, size = struct.unpack(">4sBBHQQ", stream.read(24))
            assert (magic, status, body, name, ident) == (b"CLP1", 0, 1, 0, 0)
            assert json.loads(stream.read(size)) == [primary]
            stream.close()
        session.stop()
        session.start(settings)
        assert session.listing() == [primary]
        assert int(session.run("push", data=b"new")) > primary["id"]
    finally:
        session.close()


def deletion(root):
    root.mkdir()
    session = Session(root)
    try:
        session.start()
        keep = int(session.run("push", data=b"Keep this"))
        session.owner({"UTF8_STRING": b"live", "text/html": b"<b>live</b>"})
        remove = session.entry("text/html")["id"]
        session.run("restore", remove)

        assert b"--yes" in session.run("clear", data=b"y\n", ok=False)
        assert b"--yes" in session.run("delete", remove, data=b"y\n", ok=False)
        session.confirm("clear", answer=b"\n", prompt=b"Delete all saved clips?")
        session.confirm("delete", remove, answer=b"n\n", prompt=b"Delete saved clip")
        assert [row["id"] for row in session.listing()] == [remove, keep]

        session.confirm("delete", remove, answer=b"yes\n", prompt=b"Delete saved clip")
        assert [row["id"] for row in session.listing()] == [keep]
        assert session.run("get", keep, "--type", TEXT) == b"Keep this"
        assert b"not found" in session.run("delete", remove, "-y", ok=False)
        session.run("restore", remove, ok=False)
        assert session.get_x("text/html") == b"<b>live</b>"
        with sqlite3.connect(session.db) as db:
            assert db.execute("SELECT DISTINCT clip_id FROM formats").fetchall() == [(keep,)]

        session.run("copy", data=b"current clipboard")
        last_id = session.listing()[0]["id"]
        session.confirm("clear", answer=b"y\n", prompt=b"Delete all saved clips?")
        assert session.listing() == []
        assert session.run("list", "--menu") == b""
        assert session.get_x("UTF8_STRING") == b"current clipboard"
        session.run("restore", keep, ok=False)
        with sqlite3.connect(session.db) as db:
            assert db.execute("SELECT count(*) FROM formats").fetchone() == (0,)

        held = session.owner({"text/html": b"not yet captured"}, mode="hold")
        session.await_owner(held, b"reading\n")
        session.run("clear", "-y")
        session.await_owner(held, b"cancelled\n")
        session.run("clear", "--yes")
        session.owner({"UTF8_STRING": b"new copy"})
        new = session.entry("UTF8_STRING")["id"]
        assert new > last_id
        session.run("delete", new, "--yes")
        session.stop()
        session.start()
        assert session.listing() == []
    finally:
        session.close()


with tempfile.TemporaryDirectory(prefix="clip-test-") as temp:
    workflow(pathlib.Path(temp) / "workflow")
    print("CLI, capture/restore, MULTIPLE, INCR PNG, binary pipe, privacy, restart: passed")
# Separate Xvfb runs aren't necessary because sessions release their selections.
with tempfile.TemporaryDirectory(prefix="clip-test-") as temp:
    limits(pathlib.Path(temp) / "limits")
    print("Entry and byte eviction, PRIMARY, exclusions, private v1 socket: passed")
with tempfile.TemporaryDirectory(prefix="clip-test-") as temp:
    deletion(pathlib.Path(temp) / "deletion")
    print("Delete, clear, confirmation, live clipboard, pending capture: passed")
