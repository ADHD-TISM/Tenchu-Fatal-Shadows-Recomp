# Scripted route run for bug hunting: boot -> new game -> mission 1 (Hagakure Village), then an optional suffix of
# PAD_SCRIPT inputs, headless and at full speed, with screenshots and a short report. Each run gets its own test
# game folder (tools/mkgame.sh; the memory card is a copy of disc/memcard, whose save the route expects).
# usage: sh tenchurecomp/tools/route_run.sh <name> <frames> [<suffix>]      e.g.
#   sh tenchurecomp/tools/route_run.sh m1 10400 "8300:lup,10300:-"     (run forward from the level start)
#   GS_THREAD=0 sh tenchurecomp/tools/route_run.sh m1_t0 10400 "..."   (the graphics on the EE thread)
# env: SHOT_FROM (8300), SHOT_EVERY (60). Output: work/<name>/game/{run.log, shots/s/*.ppm, sheet.png, report.txt}.
# Each press needs its release ("<frame>:-"); stick directions: lup ldown lleft lright (rup ... right stick);
# "+" joins inputs ("8300:r1+lup"). Suffix frames must be above 8006 and in ascending order (the last entry
# reached wins). Screenshots stop after 3000 (about 1 GB). --turbo runs open no sound output: the underrun count
# means something only with REALTIME=1 (paced, sound opened at SPU_VOLUME=0).
set -e
unset CDPATH
R=$(cd -- "$(dirname "$0")/../.." && pwd)
[ -n "$2" ] || { echo "usage: sh route_run.sh <name> <frames> [<suffix>]" >&2; exit 2; }
N=$1; F=$2; SUF=$3
# to the level: skip the opening movie, title, Initial Settings, new save, story pages, Item Select (frame ~8300)
PRE="1700:start,1706:-,2600:start,2606:-,3000:x,3006:-,3200:start,3206:-,3400:x,3406:-,3600:x,3606:-,3800:x,3806:-,4000:x,4006:-,4200:x,4206:-,4400:x,4406:-,4600:x,4606:-,4800:x,4806:-,5000:x,5006:-,5200:x,5206:-,5400:x,5406:-,5600:x,5606:-,5800:x,5806:-,6000:start,6006:-,8000:start,8006:-"
ROUTE=$PRE; [ -n "$SUF" ] && ROUTE="$PRE,$SUF"
G=$(sh "$R/tenchurecomp/tools/mkgame.sh" "$N")
cd "$G"; mkdir -p shots/s
printf '%s\n' "$ROUTE" > route.txt
ISO="$R/SLUS-21129 (1.00).iso"
[ -f "$ISO" ] || { echo "no disc image: $ISO" >&2; exit 2; }
EV=${SHOT_EVERY:-60}; FROM=${SHOT_FROM:-8300}
[ "$EV" -ge 1 ] || EV=1
TURBO=--turbo; [ -n "$REALTIME" ] && TURBO=
T0=$(date +%s)
set +e
DMRECOMP_GFX_TEST=nopad SPU_VOLUME=0 PAD_SCRIPT="$ROUTE" GS_SHOT="$(cygpath -m "$G")/shots/s" \
  GS_SHOT_FROM=$FROM GS_SHOT_EVERY=$EV GS_SHOT_TO=$((FROM + 3000 * EV)) \
  timeout 1800 "$R/tenchurecomp/build/tenchu.exe" $TURBO --no-window --frames "$F" --image "$ISO" . > run.log 2>&1
RC=$?
set -e
{
  echo "route run $N: $F frames, exit $RC, $(( $(date +%s) - T0 )) s, GS_THREAD=${GS_THREAD:-default}, ${TURBO:-real time}"
  [ -n "$REALTIME" ] && grep -i 'underrun' run.log | tail -1
  echo "warnings/errors:"; grep -i 'warn\|error\|unimpl\|unhandled\|interpret\|unknown\|missing\|not recompiled\|CRASH' run.log | sort | uniq -c | sort -rn | head -20
  echo "slow frames:"; grep -c 'slow frame' run.log || true
  echo "shots: $(ls shots/s | wc -l), $(du -sh shots | cut -f1)"
} > report.txt
ls shots/s/*.ppm 2>/dev/null | sort -V | tail -40 > list.txt
if [ -s list.txt ]; then python -I "$R/tenchurecomp/tools/sheet.py" sheet.png 5 $(cat list.txt) > /dev/null || echo "contact sheet failed" >&2; fi
cat report.txt
