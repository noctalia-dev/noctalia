"""Runs noctalia-askpass against a fake shell: its IPC socket and the secret prompt queue.

Usage: secret_prompt_clients_test.py <noctalia-askpass>
"""

import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ASKPASS = os.path.abspath(sys.argv[1])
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
        if reply is os.mkfifo:
            os.mkfifo(f"{folder}/reply")
        elif reply is not None:
            self.write(folder, "reply", reply)

    @staticmethod
    def write(folder, name, text):
        with open(f"{folder}/{name}.tmp", "w") as file:
            file.write(text)
        os.rename(f"{folder}/{name}.tmp", f"{folder}/{name}")


class Case(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = os.path.realpath(temporary.name)

    def start_shell(self, *replies, known=True):
        self.shell = FakeShell(self.dir, replies, known)
        self.addCleanup(self.shell.socket.close)

    def environment(self, **env):
        environment = {**os.environ, "XDG_RUNTIME_DIR": self.dir, "WAYLAND_DISPLAY": "test", **env}
        for name in ("NOCTALIA_ASKPASS_FALLBACK", "SSH_ASKPASS_PROMPT"):
            if name not in env:
                environment.pop(name, None)
        return environment


class Askpass(Case):
    def askpass(self, prompt, **env):
        return subprocess.run(
            [ASKPASS, prompt], env=self.environment(**env), capture_output=True, text=True, timeout=30
        )

    def test_secret(self):
        self.start_shell(f"ok\n{SECRET}")
        result = self.askpass("Enter passphrase for key '/home/u/.ssh/id_ed25519': ")
        self.assertEqual((result.returncode, result.stdout), (0, f"{SECRET}\n"), result.stderr)
        request = self.shell.requests[0]
        self.assertEqual((request["origin"], request["kind"], request["visible"]), ("ssh", "pin", False))
        self.assertEqual(request["description"], "Enter passphrase for key '/home/u/.ssh/id_ed25519':")

    def test_unusable_reply_cancels_without_partial_secret(self):
        self.start_shell(os.mkfifo, "ok\n" + "x" * 65536)
        for _ in range(2):
            result = self.askpass("Password: ")
            self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertEqual(self.shell.cancelled, [r["id"] for r in self.shell.requests])

    def test_visible_answer_and_cancel(self):
        self.start_shell("ok\nyes", "cancel")
        result = self.askpass("Are you sure you want to continue connecting (yes/no/[fingerprint])? ")
        self.assertEqual((result.returncode, result.stdout), (0, "yes\n"))
        self.assertTrue(self.shell.requests[0]["visible"])
        result = self.askpass("Password for 'https://u@example.com': ")
        self.assertEqual((result.returncode, result.stdout), (1, ""))

    def test_git_username_only_is_visible(self):
        self.start_shell("ok\nme", f"ok\n{SECRET}")
        result = self.askpass("Username for 'https://github.com': ")
        self.assertEqual((result.returncode, result.stdout), (0, "me\n"))
        result = self.askpass("(me@host) Username: ")
        self.assertEqual((result.returncode, result.stdout), (0, f"{SECRET}\n"))
        self.assertEqual([r["visible"] for r in self.shell.requests], [True, False])

    def test_confirm(self):
        self.start_shell("ok", "notok")
        self.assertEqual(self.askpass("Allow use of key?", SSH_ASKPASS_PROMPT="confirm").returncode, 0)
        self.assertEqual(self.askpass("Allow use of key?", SSH_ASKPASS_PROMPT="confirm").returncode, 1)
        self.assertEqual(self.shell.requests[0]["kind"], "confirm")

    def test_notice_until_ssh_ends_it(self):
        self.start_shell(None)
        with subprocess.Popen(
            [ASKPASS, "Confirm user presence for key ED25519-SK SHA256:x"],
            env=self.environment(SSH_ASKPASS_PROMPT="none"),
        ) as notice:
            deadline = time.monotonic() + 10
            while not self.shell.requests and time.monotonic() < deadline:
                time.sleep(0.05)
            request = self.shell.requests[0]
            self.assertEqual((request["kind"], request["no_buttons"]), ("message", True))
            # ssh kills the notice once the key was touched: that is not a failure.
            notice.send_signal(signal.SIGTERM)
            self.assertEqual(notice.wait(timeout=10), 0)
        self.assertEqual(self.shell.cancelled, [request["id"]])

    def test_falls_back_without_the_shell(self):
        result = self.askpass("Password: ", NOCTALIA_ASKPASS_FALLBACK=ECHO)
        self.assertEqual(result.stdout, "Password: \n")
        result = self.askpass("Password: ")
        self.assertEqual(result.returncode, 1)
        self.assertIn("not reachable", result.stderr)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
