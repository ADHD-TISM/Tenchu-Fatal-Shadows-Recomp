# Make a test game folder for scripted runs: work/<name>/game with copies of the disc files and the memory card.
# The game enters its game folder and writes tenchu.ini, tenchu.log and memcard there: never test in ../disc.
# usage (from anywhere): sh tenchurecomp/tools/mkgame.sh <name>   -> prints the folder
# then, from that folder: <repo>/tenchurecomp/build/tenchu.exe --image "<path to SLUS-21129 (1.00).iso>" .
set -e
unset CDPATH
R=$(cd -- "$(dirname "$0")/../.." && pwd)
case "$1" in
  ""|.*|*/*|*\\*|*:*) echo "usage: sh mkgame.sh <name> (letters, digits, - or _)" >&2; exit 2;;
esac
G="$R/work/$1/game"
rm -rf "$R/work/$1"; mkdir -p "$G"
cp "$R/disc/SYSTEM.CNF" "$R/disc/SLUS_211.29" "$R/disc/IOPRP300.IMG" "$G/"
cp -r "$R/disc/irx" "$G/irx"
cp -r "$R/disc/memcard" "$G/memcard"
echo "$G"
