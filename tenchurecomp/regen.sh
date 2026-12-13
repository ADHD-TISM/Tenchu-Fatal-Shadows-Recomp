#!/bin/sh
# Regenerate the EE C code.
cd "$(dirname "$0")"
touch extra_ee.txt
# 22ce80-22d7c0: C++ static initialisers (table at 22d7c0, called from fn 15a8xx).
# 21cdf8-22ce80 is code linked for other addresses (kernel patch at 8007xxxx, branches past the segment end)
python -I tools/recomp_ee.py ../disc/SLUS_211.29 gen --extra extra_ee.txt "$@"
