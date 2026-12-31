"""Runs noctalia-pinentry against a fake shell: its IPC socket and the secret prompt queue.

Usage: secret_prompt_pinentry_test.py <noctalia-pinentry>
"""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import unittest

PINENTRY = os.path.abspath(sys.argv[1])
SECRET = "sé %cret"
ECHO = shutil.which("echo")


class FakeShell:
    """Answers each secret-prompt-request with the next reply; None leaves it unanswered."""

    def __init__(self, runtime, replies, known=True):
        self.runtime = runtime
        self.replies = list(replies)
        self.known = known
        self.requests = []
        self.cancelled = []
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.bind(f"{runtime}/noctalia-test.sock")
        self.socket.listen()
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            try:
                client, _ = self.socket.accept()
            except OSError:
                return
            with client:
                data = b""
                while chunk := client.recv(65536):
                    data += chunk
                if not data:
                    continue  # a liveness probe
                _, _, line = data.decode().partition("\x1e")
                command, _, args = line.partition(" ")
                if not self.known:
                    response = "error: unknown command (try: noctalia msg --help)\n"
                elif command == "secret-prompt-request":
                    self.answer(json.loads(args))
                    response = "ok\n"
                elif command == "secret-prompt-cancel":
                    self.cancelled.append(args)
                    response = "ok\n"
                else:
                    response = "ok\n"
                try:
                    client.sendall(response.encode())
                except OSError:
                    pass

    def answer(self, request):
        self.requests.append(request)
        folder = f"{self.runtime}/noctalia-secret-prompts/{request['id']}"
        self.write(folder, "ack", "1")
        reply = self.replies.pop(0) if self.replies else "cancel"
        if reply is not None:
            self.write(folder, "reply", reply)

    @staticmethod
    def write(folder, name, text):
        with open(f"{folder}/{name}.tmp", "w") as file:
            file.write(text)
        os.rename(f"{folder}/{name}.tmp", f"{folder}/{name}")


class Pinentry(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = os.path.realpath(temporary.name)

    def start_shell(self, *replies, known=True):
        self.shell = FakeShell(self.dir, replies, known)
        self.addCleanup(self.shell.socket.close)

    def run_pinentry(self, script, **env):
        environment = {**os.environ, "XDG_RUNTIME_DIR": self.dir, "WAYLAND_DISPLAY": "test", **env}
        if "NOCTALIA_PINENTRY_FALLBACK" not in env:
            environment.pop("NOCTALIA_PINENTRY_FALLBACK", None)
        return subprocess.run(
            [PINENTRY, "--display", ":0"], input=script, env=environment, capture_output=True, text=True, timeout=30
        )

    def test_getpin(self):
        self.start_shell(f"ok\n{SECRET}")
        result = self.run_pinentry("SETDESC Unlock%0Athe key\nSETPROMPT Passphrase:\nGETPIN\nBYE\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            result.stdout,
            "OK Pleased to meet you\nOK\nOK\nD sé %25cret\nOK\nOK closing connection\n",
        )
        request = self.shell.requests[0]
        self.assertEqual((request["origin"], request["kind"]), ("gpg", "pin"))
        self.assertEqual(request["description"], "Unlock\nthe key")
        self.assertNotIn(SECRET, json.dumps(self.shell.requests))
        # The private directory is gone.
        self.assertEqual(os.listdir(f"{self.dir}/noctalia-secret-prompts"), [])

    def test_confirm_and_cancel(self):
        self.start_shell("notok", "cancel", "ok")
        result = self.run_pinentry("CONFIRM\nGETPIN\nMESSAGE\nBYE\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        lines = result.stdout.splitlines()
        self.assertTrue(lines[1].startswith("ERR 83886194 "), lines)
        self.assertTrue(lines[2].startswith("ERR 83886179 "), lines)
        self.assertEqual(lines[3], "OK")
        self.assertEqual([r["kind"] for r in self.shell.requests], ["confirm", "pin", "message"])

    def environment(self, **env):
        environment = {**os.environ, "XDG_RUNTIME_DIR": self.dir, "WAYLAND_DISPLAY": "test", **env}
        environment.pop("NOCTALIA_PINENTRY_FALLBACK", None)
        return environment

    def test_timeout_withdraws_the_prompt(self):
        self.start_shell(None)
        # gpg-agent keeps the pipe open while it waits: closing it would mean it gave up.
        with subprocess.Popen(
            [PINENTRY], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=self.environment(), text=True
        ) as pinentry:
            pinentry.stdin.write("SETTIMEOUT 1\nGETPIN\n")
            pinentry.stdin.flush()
            self.assertEqual(pinentry.stdout.readline(), "OK Pleased to meet you\n")
            self.assertEqual(pinentry.stdout.readline(), "OK\n")
            self.assertTrue(pinentry.stdout.readline().startswith("ERR 83886142 Timeout"))
            pinentry.stdin.write("BYE\n")
            pinentry.stdin.close()
            self.assertEqual(pinentry.wait(timeout=10), 0)
        self.assertEqual(self.shell.cancelled, [self.shell.requests[0]["id"]])

    def test_agent_giving_up_withdraws_the_prompt(self):
        self.start_shell(None)
        result = self.run_pinentry("GETPIN\n")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.shell.cancelled, [self.shell.requests[0]["id"]])

    def test_falls_back_without_the_shell(self):
        result = self.run_pinentry("", NOCTALIA_PINENTRY_FALLBACK=ECHO)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "--display :0\n")
        result = self.run_pinentry("")
        self.assertEqual(result.returncode, 1)
        self.assertIn("not reachable", result.stderr)

    def test_falls_back_on_a_shell_without_secret_prompts(self):
        self.start_shell(known=False)
        result = self.run_pinentry("", NOCTALIA_PINENTRY_FALLBACK=ECHO)
        self.assertEqual(result.stdout, "--display :0\n")


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
