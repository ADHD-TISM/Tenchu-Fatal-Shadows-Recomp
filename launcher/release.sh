#!/bin/sh
# Pack a release: <Program>-<version>-Windows-x64.zip. With "runner": "python" in game.json (WRC): the official
# embeddable Python, ps2launcher.py and game.json (mkrelease.py). Otherwise: "<program>.exe" and its _internal folder
# (PyInstaller, build_exe.sh). Both with recomplauncher.json and THIRD_PARTY_NOTICES.txt at the top.
# Attach it to the GitHub release of the same tag.
# usage: sh launcher/release.sh v1.2.3 [out folder]      (out folder: launcher/dist)
# Players' setup step downloads the project at this tag, so the tag must be HEAD, here and on GitHub
# (TRY_RELEASE=1 skips those checks, for a test zip that is never published). Needs what build_exe.sh needs.
set -e
V=${1:?usage: sh launcher/release.sh <version, like v1.2.3> [out folder]}
if ! printf '%s\n' "$V" | grep -Eq '^v[0-9]+(\.[0-9]+)*$'; then
    echo "the version must look like v1.2.3, not $V" >&2; exit 2
fi
if [ "$TRY_RELEASE" != 1 ]; then
    REPO_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
    G() { git -C "$REPO_DIR" "$@"; }
    HEAD=$(G rev-parse HEAD)
    [ -z "$(G status --porcelain --untracked-files=no)" ] || { echo "the working tree has changes: commit them first" >&2; exit 2; }
    [ "$(G rev-parse "$V^{commit}" 2>/dev/null)" = "$HEAD" ] || { echo "tag $V is not on HEAD" >&2; exit 2; }
    # the repository players' setup downloads from (game.json "repo"), not whatever origin is (Codex)
    REPO=$("${PYTHON:-python}" -I -c 'import json, sys; print(json.load(open(sys.argv[1], encoding="utf-8"))["repo"])' "$REPO_DIR/launcher/game.json")
    REFS=$(G ls-remote --tags "https://github.com/$REPO.git")
    REMOTE=$(printf '%s\n' "$REFS" | awk -v r="refs/tags/$V^{}" '$2 == r { print $1 }')
    [ -n "$REMOTE" ] || REMOTE=$(printf '%s\n' "$REFS" | awk -v r="refs/tags/$V" '$2 == r { print $1 }')
    [ "$REMOTE" = "$HEAD" ] || { echo "tag $V on $REPO is ${REMOTE:-missing}, not HEAD: publish the tag there" >&2; exit 2; }
fi
OUT=${2:-$(dirname -- "$0")/dist}
mkdir -p "$OUT"
OUT=$(CDPATH= cd -- "$OUT" && pwd)
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
# "runner": "python" in game.json: no PyInstaller program; the release ships the official embeddable Python and
# runs ps2launcher.py with it (mkrelease.py). Give PY_EMBED_ZIP=<python.org embeddable zip> (SHA-256 checked) or
# PY_EMBED_DIR=<that zip unpacked by the launcher, tools/python>.
RUNNER=$("${PYTHON:-python}" -I -c 'import json, sys; print(json.load(open(sys.argv[1], encoding="utf-8")).get("runner", ""))' "$HERE/game.json")
if [ "$RUNNER" = python ]; then
    if [ -z "$PY_EMBED_ZIP" ] && [ -z "$PY_EMBED_DIR" ]; then
        echo "set PY_EMBED_ZIP or PY_EMBED_DIR (the embeddable Python to ship)" >&2; exit 2
    fi
    if [ -n "$PY_EMBED_ZIP" ]; then
        "${PYTHON:-python}" -I "$HERE/mkrelease.py" "$V" "$OUT" --python-zip "$PY_EMBED_ZIP"
    else
        "${PYTHON:-python}" -I "$HERE/mkrelease.py" "$V" "$OUT" --python-dir "$PY_EMBED_DIR"
    fi
    exit 0
fi
RELEASE_TAG="$V" DIST="$OUT" sh "$HERE/build_exe.sh"
PROG=$("${PYTHON:-python}" -I -c 'import json, sys; print(json.load(open(sys.argv[1], encoding="utf-8"))["program"])' "$HERE/game.json")
ZIP="$OUT/$(printf '%s' "$PROG" | tr -d ' :')-$V-Windows-x64.zip"
"${PYTHON:-python}" -I -c '
import os, sys, zipfile
out, internal, files = sys.argv[1], sys.argv[2], sys.argv[3:]
with zipfile.ZipFile(out + ".tmp", "w", zipfile.ZIP_DEFLATED) as z:
    for f in files:
        z.write(f, os.path.basename(f))
    n = 0
    for r, ds, fs in os.walk(internal):
        ds.sort()
        for f in sorted(fs):
            p = os.path.join(r, f)
            z.write(p, "_internal/" + os.path.relpath(p, internal).replace(os.sep, "/"))
            n += 1
if not n:
    os.remove(out + ".tmp")
    sys.exit("%s is empty" % internal)
os.replace(out + ".tmp", out)
' "$ZIP" "$OUT/_internal" "$OUT/$PROG.exe" "$HERE/../recomplauncher.json" "$OUT/THIRD_PARTY_NOTICES.txt"
echo "packed $ZIP"
