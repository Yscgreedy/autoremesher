# dist/ — delivered binaries, by SHA256

Every delivery of `autoremesher.exe` is copied here under its own SHA256 and made
read-only, so a hash printed in a report `R19/R20` cannot be silently replaced by the
next build.  The snapshots themselves are `*.exe` and are not tracked by git; the
record that names them is.

| file | tracked | what it is |
| --- | --- | --- |
| `<sha256>.exe` | no (1.9 MB binary) | the delivered binary, read-only |
| `<sha256>.json` | yes | the manifest line for that binary, as a single object |
| `manifest.jsonl` | yes | one line per delivery, oldest first |
| `README.md` | yes | this file |

> **Runtime shared library dependency**: `autoremesher(.exe)` dynamically links oneTBB (`tbb12.dll` on Windows, `libtbb.so.12` on Linux, `libtbb.12.dylib` on macOS, plus optional `tbbbind*`). When recording a build whose sibling directory contains TBB shared libraries, `tools/build_manifest.py` records their `name`, `bytes`, and `sha256` under `runtime_deps` in the sidecar `<sha256>.json` and `manifest.jsonl`. Running a delivered `<sha256>.exe` requires a matching `tbb12.dll` beside it or on `PATH`.

A manifest line looks like this (fields spelled out, because the consumer parses it):

```json
{"sha256":"EDE125F3…","bytes":1907200,"describe":"1.2.0-83-g8a1dccb","commit":"8a1dccb…",
 "commit_subject":"feat(cli): …","built":"Nov 17 2026 17:31:55","dirty":false,
 "dirty_files":0,"recorded_at":"2026-11-17T18:06:00+08:00",
 "snapshot":"EDE125F3….exe","source":"build/cli/dist/autoremesher.exe","note":"…"}
```

`describe` and `built` are read **out of the binary itself** (`--version` prints
`<version>+<describe> <build date> <build time> <bytes> B`), not out of whatever
tree the packager happened to be standing in, so a line cannot describe a binary it
was not produced from.  `dirty` is recorded rather than hidden: a delivery cut from
an uncommitted tree says so.

## Recording and checking

```powershell
# record the current build (copy + hash + manifest line)
python tools\build_manifest.py --note "R19/R20 交付"

# re-hash every snapshot the manifest names (CI, or before quoting a hash)
python tools\build_manifest.py --verify
```

## Why not commit the .exe

The repository is the source of truth for the *behaviour* (`docs/cli-contract.json`
lists every flag, `docs/cli-help.txt` is the help text, the smoke tests assert both).
The binary is 1.9 MB per delivery and would bloat every clone; the manifest maps a
hash to a commit, and that commit plus `scripts/build_cli.bat` reproduces the tree.
On a host that has the snapshots, `dist/<sha256>.exe` is byte-identical to what the
report ran.
