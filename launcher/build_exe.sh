#!/bin/sh
# Build the program: launcher/dist/<program>.exe with its _internal folder (Python, ps2launcher.py, game.json and
# the version it installs) next to it. It has no window: RecompLauncher runs it (recomplauncher.json); it builds the
# game from the player's disc and starts it. One-folder mode: a one-file program unpacks itself at every start,
# which virus scanners read as a dropper.
# Needs Python 3 and PyInstaller 6 or later (python -m pip install pyinstaller).
# DIST=<folder> builds into another folder. RELEASE_TAG=<version> (release.sh sets it) packs that project version in:
# the setup step then installs exactly it. PYI_SRC=<a PyInstaller source tree with a bootloader built from source>
# builds with that PyInstaller (fewer false alarms from virus scanners than the prebuilt bootloader).
set -e
if [ -n "$PYI_SRC" ]; then
    SRC_DIR=$(CDPATH= cd -- "$PYI_SRC" 2>/dev/null && pwd) || { echo "no folder $PYI_SRC" >&2; exit 2; }
    PYI_SRC=$SRC_DIR
    [ -f "$PYI_SRC/PyInstaller/bootloader/Windows-64bit-intel/runw.exe" ] || { echo "no bootloader in $PYI_SRC" >&2; exit 2; }
    PYTHONPATH=$(cygpath -w "$PYI_SRC" 2>/dev/null || echo "$PYI_SRC")
    export PYTHONPATH
    "${PYTHON:-python}" -c 'import os, sys, PyInstaller; sys.exit(not os.path.samefile(os.path.dirname(PyInstaller.__file__), os.path.join(sys.argv[1], "PyInstaller")))' "$PYTHONPATH" \
      || { echo "PyInstaller is not taken from $PYI_SRC" >&2; exit 2; }
fi
OUT=${DIST:-$(dirname "$0")/dist}
mkdir -p "$OUT"
OUT=$(CDPATH= cd -- "$OUT" && pwd)
CDPATH= cd -- "$(dirname -- "$0")"
PROG=$("${PYTHON:-python}" -I -c 'import json, sys; print(json.load(open(sys.argv[1], encoding="utf-8"))["program"])' game.json)
"${PYTHON:-python}" -I mkmanifest.py --check     # the manifest the release ships must match the profile packed in
WORK=../work/launcher_pyi
mkdir -p "$WORK"
WORK=$(CDPATH= cd -- "$WORK" && pwd)
printf '%s\n' "$RELEASE_TAG" > "$WORK/release_tag.txt"   # empty without RELEASE_TAG: then the newest is taken
# the licence of the code in the program (Python), packed in and put next to it as THIRD_PARTY_NOTICES.txt
"${PYTHON:-python}" -I - "$WORK/THIRD_PARTY_NOTICES.txt" "$PROG" <<'EOF'
import os, sys
out, prog = sys.argv[1], sys.argv[2]
py = os.path.join(sys.base_prefix, "LICENSE.txt")
if not os.path.isfile(py):
    sys.exit("no %s: build with a full Python install, so its licence goes in the notices" % py)
with open(py, encoding="utf-8", errors="replace") as f:
    text = f.read().strip()
with open(out, "w", encoding="utf-8", newline="\r\n") as f:
    f.write("%s.exe and its _internal folder contain the following third-party code.\n" % prog)
    f.write("\n" + "=" * 78 + "\nPython %d.%d (the program runs on it)\n" % sys.version_info[:2] + "=" * 78 + "\n\n" + text + "\n")
EOF
cp "$WORK/THIRD_PARTY_NOTICES.txt" "$OUT/THIRD_PARTY_NOTICES.txt"
rm -rf "$WORK/onedir"
"${PYTHON:-python}" -m PyInstaller --onedir --windowed --noconfirm --clean --name "$PROG" \
  --add-data "$WORK/release_tag.txt:." --add-data "$WORK/THIRD_PARTY_NOTICES.txt:." --add-data "$(pwd)/game.json:." \
  --distpath "$WORK/onedir" --workpath "$WORK" --specpath "$WORK" ps2launcher.py
[ -f "$WORK/onedir/$PROG/$PROG.exe" ] && [ -d "$WORK/onedir/$PROG/_internal" ] || { echo "PyInstaller made no $PROG.exe with _internal" >&2; exit 2; }
rm -rf "$OUT/_internal" "$OUT/$PROG.exe"
mv "$WORK/onedir/$PROG/$PROG.exe" "$WORK/onedir/$PROG/_internal" "$OUT/"
echo "built $OUT/$PROG.exe with _internal"
