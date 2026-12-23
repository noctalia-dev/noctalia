"""Saved passphrases: noctalia-pinentry and noctalia-askpass against a fake shell and a fake
secret-tool. The askpass cases need ssh-keygen, and are skipped without it.

Usage: secret_prompt_keyring_test.py <noctalia-pinentry> <noctalia-askpass>
"""

import json
import shutil
import os
import socket
import subprocess
import sys
import tempfile
import threading
import unittest

PINENTRY, ASKPASS = (os.path.abspath(path) for path in sys.argv[1:3])
SECRET = "sé %cret"

ALLOW = "OPTION allow-external-password-cache\n"
KEY = "SETKEYINFO n/ABCDEF\n"
GPG_ITEM = "xdg:schema org.gnupg.Passphrase keygrip n/ABCDEF"

FOUND = f"[ $1 = lookup ] && printf '%s' '{SECRET}'; exit 0"
NOT_FOUND = "[ $1 = store ]; exit"
BROKEN = "echo 'no keyring' >&2; exit 1"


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


class Case(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = os.path.realpath(temporary.name)
        self.shell = None

    def start_shell(self, *replies):
        self.shell = FakeShell(self.dir, replies)
        self.addCleanup(self.shell.socket.close)

    def keyring(self, body):
        with open(f"{self.dir}/secret-tool", "w") as file:
            file.write(
                f"#!/bin/sh\necho \"$*\" >> '{self.dir}/calls'\n"
                f"[ \"$1\" = store ] && cat > '{self.dir}/stored'\n{body}\n"
            )
        os.chmod(f"{self.dir}/secret-tool", 0o755)

    def run_client(self, args, stdin="", **env):
        # Never the real secret-tool: tests must not touch the user's keyring.
        environment = {
            **os.environ,
            "XDG_RUNTIME_DIR": self.dir,
            "WAYLAND_DISPLAY": "test",
            "NOCTALIA_SECRET_TOOL": f"{self.dir}/secret-tool",
            **env,
        }
        for name in ("SSH_ASKPASS_PROMPT", "NOCTALIA_ASKPASS_FALLBACK", "NOCTALIA_PINENTRY_FALLBACK"):
            if name not in env:
                environment.pop(name, None)
        return subprocess.run(
            args, input=stdin, env=environment, capture_output=True, text=True, timeout=30
        )

    def read(self, name):
        try:
            with open(f"{self.dir}/{name}") as file:
                return file.read()
        except FileNotFoundError:
            return None

    def calls(self):
        return (self.read("calls") or "").splitlines()


class Pinentry(Case):
    def pinentry(self, script, **env):
        result = self.run_client([PINENTRY], script, **env)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def test_saved_passphrase_answers_without_a_panel(self):
        self.start_shell()
        self.keyring(FOUND)
        out = self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n").stdout
        self.assertIn("S PASSWORD_FROM_CACHE\nD sé %25cret\nOK\n", out)
        self.assertEqual(self.shell.requests, [])
        self.assertEqual(self.calls(), [f"lookup -- {GPG_ITEM}"])

    def test_lookup_drains_diagnostics_before_secret(self):
        self.start_shell()
        self.keyring("head -c 262144 /dev/zero >&2; " + FOUND)
        out = self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n").stdout
        self.assertIn("S PASSWORD_FROM_CACHE\nD sé %25cret\nOK\n", out)
        self.assertEqual(self.shell.requests, [])

    def test_store_failure_preserves_keyring_diagnostic(self):
        self.start_shell(f"ok save\n{SECRET}")
        # On store, exit immediately with stderr diagnostic without reading stdin. The write may race the exit.
        with open(f"{self.dir}/secret-tool", "w") as file:
            file.write(
                f"#!/bin/sh\necho \"$*\" >> '{self.dir}/calls'\n"
                "[ \"$1\" = store ] && { echo 'collection locked' >&2; exit 1; }\n"
                "exit 1\n"
            )
        os.chmod(f"{self.dir}/secret-tool", 0o755)
        result = self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n")
        self.assertIn("D sé %25cret\nOK\n", result.stdout)
        self.assertIn("collection locked", result.stderr)

    def test_partial_lookup_failure_discards_secret(self):
        self.start_shell("ok\ntyped")
        self.keyring("printf partial-secret; echo 'lookup failed' >&2; exit 1")
        result = self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n")
        self.assertIn("D typed\nOK\n", result.stdout)
        self.assertNotIn("partial-secret", result.stdout + result.stderr)
        self.assertIn("lookup failed", result.stderr)

    def test_oversized_saved_passphrase_falls_back_to_panel(self):
        self.start_shell("ok\nfallback-secret")
        self.keyring("[ $1 = lookup ] && head -c 8192 /dev/zero | tr '\\0' x; exit 0")
        result = self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n")
        self.assertIn("D fallback-secret\nOK\n", result.stdout)
        self.assertIn("saved passphrase too long", result.stderr)
        self.assertEqual(len(self.shell.requests), 1)

    def test_wrong_saved_passphrase_is_tried_once(self):
        self.start_shell("ok\nx", "ok\ny")
        self.keyring(FOUND)
        out = self.pinentry(f"{ALLOW}{KEY}GETPIN\nSETERROR Bad\nGETPIN\nGETPIN\nBYE\n").stdout
        self.assertEqual(out.count("PASSWORD_FROM_CACHE"), 1)
        self.assertEqual(self.calls(), [f"lookup -- {GPG_ITEM}"])
        self.assertEqual(self.shell.requests[0]["error"], "Bad")
        self.assertTrue(self.shell.requests[0]["save"])

    def test_saved_when_the_session_ends_well(self):
        self.start_shell(f"ok save\n{SECRET}")
        self.keyring(NOT_FOUND)
        self.pinentry(f"{ALLOW}OPTION default-pwmngr=_Salvar\n{KEY}GETPIN\nBYE\n")
        self.assertEqual(self.shell.requests[0]["save_label"], "Salvar")
        self.assertEqual(
            self.calls(),
            [
                f"lookup -- {GPG_ITEM}",
                "store --label=GnuPG: n/ABCDEF --collection=default -- "
                f"{GPG_ITEM} stored-by GnuPG Pinentry",
            ],
        )
        self.assertEqual(self.read("stored"), SECRET)

    def test_reset_or_new_keyinfo_re_enables_keyring_lookup(self):
        self.start_shell()
        self.keyring(FOUND)
        out = self.pinentry(
            f"{ALLOW}{KEY}GETPIN\nRESET\nSETKEYINFO n/123456\nGETPIN\nBYE\n"
        ).stdout
        self.assertEqual(out.count("PASSWORD_FROM_CACHE"), 2)
        self.assertEqual(
            self.calls(),
            [
                f"lookup -- {GPG_ITEM}",
                "lookup -- xdg:schema org.gnupg.Passphrase keygrip n/123456",
            ],
        )

    def test_only_the_last_passphrase_and_only_if_still_asked_to(self):
        retry = "GETPIN\nSETERROR Bad\nGETPIN\nBYE\n"
        for replies, script, stored in (
            (["ok save\nwrong", "ok save\nright"], retry, "right"),
            (["ok save\nwrong", "ok\nright"], retry, None),
            (["ok save\nwrong", "cancel"], retry, None),
            (["ok\nx"], "GETPIN\nBYE\n", None),
            (["ok save\n"], "GETPIN\nBYE\n", None),
            (["ok save\nx"], "GETPIN\nRESET\nBYE\n", None),
            # gpg-agent went away without a goodbye.
            (["ok save\nx"], "GETPIN\n", None),
        ):
            with self.subTest(replies=replies, script=script):
                self.setUp()
                self.start_shell(*replies)
                self.keyring(NOT_FOUND)
                # The pinentry aborts a prompt when its input ends, so keep it open.
                self.pinentry_interactive(f"{ALLOW}{KEY}{script}")
                self.assertEqual(self.read("stored"), stored)

    def pinentry_interactive(self, script):
        env = {
            **os.environ,
            "XDG_RUNTIME_DIR": self.dir,
            "WAYLAND_DISPLAY": "test",
            "NOCTALIA_SECRET_TOOL": f"{self.dir}/secret-tool",
        }
        with subprocess.Popen(
            [PINENTRY], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, text=True
        ) as process:
            process.stdout.readline()
            for line in script.splitlines():
                process.stdin.write(line + "\n")
                process.stdin.flush()
                while not process.stdout.readline().startswith(("OK", "ERR")):
                    pass
            process.stdin.close()
            self.assertEqual(process.wait(30), 0)

    def test_left_alone_unless_allowed(self):
        for setup in (KEY, ALLOW, f"{ALLOW}SETKEYINFO --clear\n", f"{ALLOW}{KEY}RESET\n"):
            with self.subTest(setup=setup):
                self.setUp()
                # A panel that says "save" without being asked is not believed.
                self.start_shell("ok save\nx")
                self.keyring(FOUND)
                self.pinentry(f"{setup}GETPIN\nBYE\n")
                self.assertFalse(self.shell.requests[0]["save"])
                self.assertEqual(self.calls(), [])

    def test_an_error_or_a_new_passphrase_skips_the_lookup(self):
        for setup in ("SETERROR Bad\n", "SETREPEAT Again\n"):
            with self.subTest(setup=setup):
                self.setUp()
                self.start_shell("ok\nx")
                self.keyring(FOUND)
                self.pinentry(f"{ALLOW}{KEY}{setup}GETPIN\nBYE\n")
                self.assertTrue(self.shell.requests[0]["save"])
                self.assertEqual(self.calls(), [])

    def test_a_broken_keyring_leaves_the_panel(self):
        for tool, logged in ((None, True), ("/nonexistent/secret-tool", True), ("", False)):
            with self.subTest(tool=tool):
                self.setUp()
                self.start_shell("ok\ntyped")
                self.keyring(BROKEN)
                env = {} if tool is None else {"NOCTALIA_SECRET_TOOL": tool}
                result = self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n", **env)
                self.assertIn("\nD typed\nOK\n", result.stdout)
                self.assertFalse(self.shell.requests[0]["save"])
                self.assertEqual("in the keyring" in result.stderr, logged)

    def test_a_failed_save_stays_out_of_the_log(self):
        self.start_shell("ok save\nhunter2")
        self.keyring("[ $1 = lookup ] && exit 1; echo locked >&2; exit 1")
        result = self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n")
        self.assertIn("couldn't save", result.stderr)
        self.assertIn("locked", result.stderr)
        self.assertNotIn("hunter2", result.stderr)
        self.assertNotIn("hunter2", "\n".join(self.calls()))

    def test_an_oversized_saved_passphrase_is_ignored(self):
        self.start_shell("ok\ntyped")
        self.keyring("head -c 100000 /dev/zero | tr '\\0' x")
        self.assertIn("\nD typed\n", self.pinentry(f"{ALLOW}{KEY}GETPIN\nBYE\n").stdout)

    def test_clearpassphrase(self):
        self.start_shell()
        for body, arg, reply in (
            ("exit 0", "n/ABCDEF", "OK"),
            ("exit 1", "n/ABCDEF", "ERR 83886135 No saved passphrase"),
            (BROKEN, "n/ABCDEF", "ERR 83886081 Keyring error"),
            ("exit 0", "nonsense", "ERR 83886135 Invalid key"),
        ):
            with self.subTest(body=body, arg=arg):
                self.keyring(body)
                out = self.pinentry(f"CLEARPASSPHRASE {arg}\nBYE\n").stdout
                self.assertTrue(out.splitlines()[1].startswith(reply), out)
        self.assertEqual(self.calls(), [f"clear -- {GPG_ITEM}"] * 3)


@unittest.skipIf(shutil.which("ssh-keygen") is None, "needs ssh-keygen")
class Askpass(Case):
    def setUp(self):
        super().setUp()
        self.key = f"{self.dir}/id"
        subprocess.run(
            ["ssh-keygen", "-q", "-t", "ed25519", "-a", "1", "-N", SECRET, "-f", self.key], check=True
        )
        self.item = f"xdg:schema org.freedesktop.Secret.Generic unique ssh-store:{self.key}"
        self.keygen = {"NOCTALIA_SSH_KEYGEN": shutil.which("ssh-keygen")}

    def ask(self, prompt=None, **env):
        prompt = prompt or f"Enter passphrase for {self.key}: "
        return self.run_client([ASKPASS, prompt], **self.keygen, **env)

    def test_saved_passphrase_answers_without_the_shell(self):
        self.keyring(FOUND)
        for prompt in (
            f"Enter passphrase for key '{self.key}': ",
            f"Enter passphrase for {self.key}: ",
            f'Enter passphrase for "{self.key}": ',
        ):
            result = self.ask(prompt)
            self.assertEqual((result.returncode, result.stdout), (0, SECRET + "\n"), result.stderr)
        self.assertEqual(self.calls(), [f"lookup -- {self.item}"] * 3)

    def test_wrong_saved_passphrase_is_replaced(self):
        self.start_shell(f"ok save\n{SECRET}")
        self.keyring("[ $1 = lookup ] && printf old; exit 0")
        result = self.ask()
        self.assertEqual(result.stdout, SECRET + "\n")
        self.assertIn("doesn't unlock", result.stderr)
        self.assertTrue(self.shell.requests[0]["save"])
        self.assertEqual(
            self.calls(),
            [
                f"lookup -- {self.item}",
                f"clear -- {self.item}",
                f"store --label=Unlock password for: {self.key} --collection=default -- {self.item}",
            ],
        )
        self.assertEqual(self.read("stored"), SECRET)

    def test_unencrypted_key_is_never_saved_as_unlocked(self):
        plain_key = f"{self.dir}/id_plain"
        subprocess.run(
            ["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", plain_key], check=True
        )
        self.start_shell("ok save\narbitrary-secret")
        self.keyring(NOT_FOUND)
        result = self.ask(f"Enter passphrase for {plain_key}: ")
        self.assertEqual(result.stdout, "arbitrary-secret\n")
        self.assertIsNone(self.read("stored"))

    def test_saved_only_when_asked_and_right(self):
        for reply, out in (
            (f"ok\n{SECRET}", SECRET + "\n"),
            ("ok save\ntypo", "typo\n"),
            ("cancel", ""),
        ):
            with self.subTest(reply=reply):
                self.setUp()
                self.start_shell(reply)
                self.keyring(NOT_FOUND)
                self.assertEqual(self.ask().stdout, out)
                self.assertEqual(self.calls(), [f"lookup -- {self.item}"])

    def test_asking_again_skips_the_lookup(self):
        self.start_shell("ok\nx")
        self.keyring(FOUND)
        self.ask(f"Bad passphrase, try again for {self.key}: ")
        self.assertTrue(self.shell.requests[0]["save"])
        self.assertEqual(self.calls(), [])

    def test_nothing_but_a_key_passphrase_reaches_the_keyring(self):
        prompts = [
            (f"Enter PIN for ED25519-SK key {self.key}: ", {}),
            ("u@host's password: ", {}),
            (f"(u@host) Enter passphrase for key '{self.key}': ", {}),
            (f"Enter passphrase for {self.key}.missing: ", {}),
            (f"Enter passphrase for {self.key}: ", {"SSH_ASKPASS_PROMPT": "confirm"}),
        ]
        self.start_shell(*["ok save\nx"] * len(prompts))
        self.keyring(FOUND)
        for prompt, env in prompts:
            self.ask(prompt, **env)
        self.assertEqual([request["save"] for request in self.shell.requests], [False] * len(prompts))
        self.assertEqual(self.calls(), [])

    def test_a_keyring_that_fails_or_is_off_leaves_the_panel(self):
        self.start_shell("ok\nx", "ok\nx")
        self.keyring(BROKEN)
        self.assertEqual(self.ask().stdout, "x\n")
        self.assertEqual(self.ask(NOCTALIA_SECRET_TOOL="").stdout, "x\n")
        self.assertEqual([request["save"] for request in self.shell.requests], [False, False])
        self.assertEqual(len(self.calls()), 1)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
