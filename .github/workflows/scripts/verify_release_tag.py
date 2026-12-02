#!/usr/bin/env python3
"""Verify release tags against a separately checked-out maintainer policy."""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import NamedTuple


TABLE_HEADER = [
    "Name", "Mail", "OpenPGP Key ID", "OpenPGP Key Fingerprint", "GitHub Username",
]
FINGERPRINT = re.compile(r"(?:[0-9A-F]{40}|[0-9A-F]{64})\Z")
OBJECT_ID = re.compile(r"(?:[0-9a-f]{40}|[0-9a-f]{64})\Z")
REJECTED_STATUS = {
    "BADSIG", "ERRSIG", "EXPSIG", "EXPKEYSIG", "REVKEYSIG", "KEYEXPIRED",
    "SIGEXPIRED", "KEYREVOKED", "NO_PUBKEY", "FAILURE", "NODATA",
}


class VerificationError(Exception):
    pass


class VerifiedTag(NamedTuple):
    commit: str
    tag_object: str
    signer: str


def table_cells(line: str) -> list[str]:
    return [cell.strip() for cell in line.strip().strip("|").split("|")]


def maintainer_fingerprints(text: str) -> set[str]:
    lines = text.splitlines()
    headers = [i for i, line in enumerate(lines) if table_cells(line) == TABLE_HEADER]
    if len(headers) != 1:
        raise VerificationError("MAINTAINERS.md must contain one canonical maintainer table")
    start = headers[0] + 1
    if start >= len(lines) or len(table_cells(lines[start])) != len(TABLE_HEADER) or not all(
        re.fullmatch(r":?-+:?", cell) for cell in table_cells(lines[start])
    ):
        raise VerificationError("invalid maintainer table separator")

    fingerprints: set[str] = set()
    for line in lines[start + 1:]:
        if not line.strip().startswith("|"):
            break
        cells = table_cells(line)
        if len(cells) != len(TABLE_HEADER) or not all(cells):
            raise VerificationError("maintainer rows must have five nonempty fields")
        key_id, fingerprint = cells[2:4]
        if not FINGERPRINT.fullmatch(fingerprint) or key_id != fingerprint[-16:]:
            raise VerificationError("maintainer key ID must match its full uppercase fingerprint")
        if fingerprint in fingerprints:
            raise VerificationError(f"duplicate maintainer fingerprint: {fingerprint}")
        fingerprints.add(fingerprint)
    if not fingerprints:
        raise VerificationError("the maintainer table is empty")
    return fingerprints


def run(arguments: list[str], env: dict[str, str]) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(arguments, env=env, capture_output=True, text=True, timeout=30)
    if result.returncode:
        raise VerificationError(f"{arguments[0]} failed: {result.stderr.strip()}")
    return result


def verification_environment(home: Path) -> dict[str, str]:
    return {
        **os.environ,
        "GNUPGHOME": str(home),
        "GIT_CONFIG_GLOBAL": os.devnull,
        "GIT_CONFIG_NOSYSTEM": "1",
        "GIT_NO_REPLACE_OBJECTS": "1",
    }


def import_policy(policy: Path, home: Path, env: dict[str, str]) -> set[str]:
    fingerprints = maintainer_fingerprints((policy / "MAINTAINERS.md").read_text())
    keys = policy / ".github" / "release_keys"
    expected_files = {f"{fingerprint.lower()}.asc" for fingerprint in fingerprints}
    if {path.name for path in keys.glob("*.asc")} != expected_files:
        raise VerificationError("release_keys must contain exactly one public key per listed fingerprint")
    (home / "gpg.conf").write_text("no-auto-key-retrieve\nno-auto-key-import\nno-autostart\n")
    gpg = ["gpg", "--no-options", "--homedir", str(home), "--batch", "--no-autostart"]
    for fingerprint in sorted(fingerprints):
        key = keys / f"{fingerprint.lower()}.asc"
        armor = key.read_text(encoding="ascii")
        if re.findall(r"-----BEGIN PGP (.*?)-----", armor) != ["PUBLIC KEY BLOCK"]:
            raise VerificationError(f"{key.name} must contain one armored public key")
        records = run(gpg + ["--with-colons", "--show-keys", "--fingerprint", str(key)], env).stdout
        primary_fingerprints = []
        primary = False
        for line in records.splitlines():
            fields = line.split(":")
            if fields[0] == "pub":
                primary = True
            elif fields[0] == "fpr" and primary:
                primary_fingerprints.append(fields[9])
                primary = False
        if primary_fingerprints != [fingerprint]:
            raise VerificationError(f"public key does not match listed fingerprint: {fingerprint}")
        run(gpg + ["--import-options", "import-minimal", "--import", str(key)], env)
    return fingerprints


def approved_signer(status: str, fingerprints: set[str]) -> str:
    records = [line.removeprefix("[GNUPG:] ").split() for line in status.splitlines()
               if line.startswith("[GNUPG:] ")]
    if any(record[0] in REJECTED_STATUS for record in records if record):
        raise VerificationError("tag has an invalid, expired, or revoked OpenPGP signature")
    valid = [record for record in records if record and record[0] == "VALIDSIG"]
    if len(valid) != 1 or len(valid[0]) != 11 or not any(
        record and record[0] == "GOODSIG" for record in records
    ):
        raise VerificationError("tag must have one valid OpenPGP signature")
    # VALIDSIG ends with the primary fingerprint, including for signing subkeys.
    primary = valid[0][10]
    if primary not in fingerprints:
        raise VerificationError(f"tag signer is not an approved maintainer: {primary}")
    return primary


def verify_tag(repository: Path, policy: Path, tag: str, expected_commit: str) -> VerifiedTag:
    if not OBJECT_ID.fullmatch(expected_commit):
        raise VerificationError("expected commit must be a full Git object ID")
    with tempfile.TemporaryDirectory(prefix="noctalia-release-verify-") as temporary:
        home = Path(temporary)
        env = verification_environment(home)
        git = ["git", "-C", str(repository)]
        ref = f"refs/tags/{tag}"
        run(git + ["check-ref-format", ref], env)
        if run(git + ["cat-file", "-t", ref], env).stdout.strip() != "tag":
            raise VerificationError("release tag must be an annotated, signed tag")
        raw_tag = run(git + ["cat-file", "tag", ref], env).stdout
        header = raw_tag.split("\n\n", 1)[0].splitlines()
        if f"tag {tag}" not in header or "type commit" not in header:
            raise VerificationError("signed tag name/target does not match the release tag")
        commit = run(git + ["rev-parse", "--verify", f"{ref}^{{commit}}"], env).stdout.strip()
        expected = run(git + ["rev-parse", "--verify", f"{expected_commit}^{{commit}}"], env).stdout.strip()
        if commit != expected:
            raise VerificationError("release tag no longer points to the triggering commit")
        version = run(git + ["show", f"{commit}:VERSION"], env).stdout.splitlines()
        if len(version) != 1 or not version[0] or tag != f"v{version[0]}":
            raise VerificationError("release tag does not match the commit's VERSION")
        fingerprints = import_policy(policy, home, env)
        gpg = shutil.which("gpg")
        if gpg is None:
            raise VerificationError("gpg is required")
        result = run(git + [
            "-c", "gpg.format=openpgp", "-c", f"gpg.openpgp.program={gpg}",
            "verify-tag", "--raw", ref,
        ], env)
        signer = approved_signer(result.stderr, fingerprints)
        tag_object = run(git + ["rev-parse", "--verify", ref], env).stdout.strip()
        return VerifiedTag(commit, tag_object, signer)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    check = commands.add_parser("check-policy")
    check.add_argument("--policy", type=Path, required=True)
    verify = commands.add_parser("verify")
    verify.add_argument("--policy", type=Path, required=True)
    verify.add_argument("--repository", type=Path, required=True)
    verify.add_argument("--tag", required=True)
    verify.add_argument("--expected-commit", required=True)
    verify.add_argument("--github-output", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "check-policy":
            with tempfile.TemporaryDirectory(prefix="noctalia-release-policy-") as temporary:
                home = Path(temporary)
                fingerprints = import_policy(args.policy, home, verification_environment(home))
            print(f"Validated {len(fingerprints)} maintainer public keys")
        else:
            result = verify_tag(args.repository, args.policy, args.tag, args.expected_commit)
            print(f"Verified {args.tag} at {result.commit} with maintainer key {result.signer}")
            if args.github_output:
                with args.github_output.open("a") as output:
                    output.write(f"commit={result.commit}\ntag_object={result.tag_object}\n")
    except (VerificationError, OSError, subprocess.TimeoutExpired) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
