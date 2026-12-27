#!/bin/sh
# Lint the hand-written code with clang-tidy (rules: .clang-tidy): sh lint.sh [files]
# The flags match the build. Exits non-zero only when a file does not compile: read the warnings.
cd "$(dirname "$0")" || exit 1
[ $# -gt 0 ] || set -- runtime/*.c
printf '%s\0' "$@" | xargs -0 -P "${JOBS:-8}" -I{} clang-tidy --quiet {} -- -O2 -fno-strict-aliasing -fwrapv -Wall -Wno-unused-but-set-variable -Wno-unused-function -Iruntime -Igen -Igen_vu
