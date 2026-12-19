#!/usr/bin/env bash
# Compile the core's sources with only the core's own include folders, so an include of a host (Bifrost) header fails
# here even when the host's build puts its own Source/ and Include/ on the path. The core has no `../` includes, so
# compiling in place cannot reach a file outside this folder.
# Usage: check_core_includes.sh GENERATED_DIR SOURCE...   (`make core-include-check` passes FROST_LIB_SOURCES, relative
# to make's directory)
set -euo pipefail
core=$(cd "$(dirname "$0")/../.." && pwd)
generated=$1
shift
printf '%s\n' "$@" | xargs -P "$(nproc)" -n 4 \
    "${CXX:-g++}" -std=c++20 -pthread -fsyntax-only -I"$core/Include" -I"$core/Source" -I"$generated"
echo "CPU core includes only core headers: PASS ($# sources)"
