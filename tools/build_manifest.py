#!/usr/bin/env python3
"""Record a delivered binary: git describe + build time + SHA256, plus a snapshot.

The consumer pins this CLI by SHA256 ("we can only pin the version by hash"),
which means a hash in a report has to resolve to the exact file it names.  This
tool is that resolution:

  * it reads the identity out of the binary itself (--version prints
    "<version>+<git describe> <build date> <build time> <bytes> B"), not out of
    the tree the packager happens to be standing in;
  * it copies the binary to dist/<sha256>.exe and makes that copy read-only, so
    the file a report cites cannot be replaced in place by the next build;
  * it appends one line per build to dist/manifest.jsonl - the tracked record
    that maps "SHA256 A1D2FFA5..." to a commit, a build time and a path;
  * --verify re-hashes every snapshot the manifest names and fails if a byte
    changed, which is the check CI (or the consumer) can run at any time.

Usage:
    python tools/build_manifest.py [BINARY] [--dist dist] [--note TEXT]
    python tools/build_manifest.py --verify [--dist dist]

Exit codes: 0 recorded/verified, 1 a snapshot does not match its hash.
"""

import argparse
import datetime
import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST_NAME = "manifest.jsonl"


def sha256_of(path, chunk=1 << 20):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            block = handle.read(chunk)
            if not block:
                break
            digest.update(block)
    return digest.hexdigest().upper()


def git(*arguments):
    try:
        # encoding is explicit: a commit subject with Chinese in it is not decodable
        # with the Windows console default (GBK), and a None here used to crash the
        # whole recording step with an AttributeError instead of failing loudly.
        finished = subprocess.run(["git"] + list(arguments), cwd=ROOT,
                                  capture_output=True, text=True,
                                  encoding="utf-8", errors="replace")
    except OSError:
        return ""
    if finished.returncode != 0:
        return ""
    return finished.stdout.strip()


def binary_identity(binary):
    """The identity the binary prints about itself."""
    finished = subprocess.run([binary, "--version"], capture_output=True, text=True,
                              encoding="utf-8", errors="replace")
    text = finished.stdout.strip()
    identity = {"line": text, "describe": "", "built": ""}
    if not text.startswith("AutoRemesher "):
        return identity
    body = text[len("AutoRemesher "):]
    # "1.2.0+<describe> <Mon dd yyyy> <HH:MM:SS> <bytes> B"
    if " " in body:
        version, rest = body.split(" ", 1)
        if "+" in version:
            identity["describe"] = version.split("+", 1)[1]
    parts = body.rsplit(" ", 2)
    if len(parts) == 3 and parts[2].endswith("B"):
        identity["built"] = parts[0]
    return identity


def discover_runtime_deps(binary):
    """Collect sibling oneTBB shared libraries shipped beside the binary."""
    directory = os.path.dirname(os.path.abspath(binary))
    if not os.path.isdir(directory):
        return []
    deps = []
    for name in sorted(os.listdir(directory)):
        lower = name.lower()
        is_tbb_shared = (
            (lower.startswith("tbb") and lower.endswith(".dll"))
            or (lower.startswith("libtbb") and (".so" in lower or lower.endswith(".dylib")))
        )
        if not is_tbb_shared:
            continue
        full = os.path.join(directory, name)
        if not os.path.isfile(full):
            continue
        deps.append({
            "name": name,
            "bytes": os.path.getsize(full),
            "sha256": sha256_of(full),
        })
    return deps


def read_manifest(path):
    entries = []
    if not os.path.isfile(path):
        return entries
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            line = line.strip()
            if not line:
                continue
            try:
                entries.append(json.loads(line))
            except ValueError:
                continue
    return entries


def write_manifest(path, entries):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        for entry in entries:
            handle.write(json.dumps(entry, sort_keys=True) + "\n")


def make_read_only(path):
    os.chmod(path, stat.S_IREAD | stat.S_IRGRP | stat.S_IROTH)
    if os.name == "nt":
        subprocess.run(["attrib", "+R", path], capture_output=True)


def main():
    parser = argparse.ArgumentParser(description="Record a delivered binary by SHA256.")
    parser.add_argument("binary", nargs="?",
                        default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    parser.add_argument("--dist", default=os.path.join("dist"))
    parser.add_argument("--note", default="")
    parser.add_argument("--verify", action="store_true",
                        help="re-hash every snapshot the manifest names instead of recording")
    options = parser.parse_args()

    dist = options.dist if os.path.isabs(options.dist) else os.path.join(ROOT, options.dist)
    manifest_path = os.path.join(dist, MANIFEST_NAME)
    entries = read_manifest(manifest_path)

    if options.verify:
        if not entries:
            print("manifest: nothing recorded in %s" % manifest_path, file=sys.stderr)
            return 1
        failures = 0
        for entry in entries:
            snapshot = os.path.join(dist, entry["snapshot"])
            if not os.path.isfile(snapshot):
                print("  MISSING %s (%s)" % (entry["snapshot"], entry["sha256"]))
                failures += 1
                continue
            actual = sha256_of(snapshot)
            state = "ok" if actual == entry["sha256"] else "MISMATCH"
            if actual != entry["sha256"]:
                failures += 1
            print("  %-9s %s %s %6d B" % (state, entry["sha256"][:16], entry["snapshot"],
                                          entry["bytes"]))
        print("manifest: %d snapshot(s), %d problem(s)" % (len(entries), failures))
        return 1 if failures else 0

    binary = options.binary if os.path.isabs(options.binary) else os.path.join(ROOT, options.binary)
    if not os.path.isfile(binary):
        print("manifest: binary not found: %s" % binary, file=sys.stderr)
        return 1

    digest = sha256_of(binary)
    size = os.path.getsize(binary)
    identity = binary_identity(binary)
    runtime_deps = discover_runtime_deps(binary)
    status = git("status", "--porcelain")
    record = {
        "sha256": digest,
        "bytes": size,
        "describe": identity["describe"],
        "built": identity["built"],
        "version_line": identity["line"],
        "commit": git("rev-parse", "HEAD"),
        "commit_subject": git("log", "-1", "--pretty=%s"),
        "dirty": bool(status),
        "dirty_files": len([line for line in status.splitlines() if line.strip()]),
        "recorded_at": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "snapshot": digest + ".exe",
        "source": os.path.relpath(binary, ROOT).replace(os.sep, "/"),
        "note": options.note,
    }
    if runtime_deps:
        record["runtime_deps"] = runtime_deps

    if not os.path.isdir(dist):
        os.makedirs(dist)
    snapshot = os.path.join(dist, record["snapshot"])
    if os.path.isfile(snapshot):
        os.chmod(snapshot, stat.S_IWRITE | stat.S_IREAD)
    shutil.copyfile(binary, snapshot)
    make_read_only(snapshot)

    entries = [entry for entry in entries if entry.get("sha256") != digest]
    entries.append(record)
    entries.sort(key=lambda entry: (entry.get("recorded_at", ""), entry.get("sha256", "")))
    write_manifest(manifest_path, entries)

    sidecar = os.path.join(dist, digest + ".json")
    with open(sidecar, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(json.dumps(record, indent=2, sort_keys=True) + "\n")

    print("sha256   : %s" % digest)
    print("bytes    : %d" % size)
    print("describe : %s" % record["describe"])
    print("built    : %s" % record["built"])
    print("commit   : %s %s" % (record["commit"][:12], record["commit_subject"]))
    print("dirty    : %s (%d file(s))" % (record["dirty"], record["dirty_files"]))
    print("snapshot : %s (read-only)" % os.path.relpath(snapshot, ROOT))
    print("manifest : %s (%d entries)" % (os.path.relpath(manifest_path, ROOT), len(entries)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
