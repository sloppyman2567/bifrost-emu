#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
task_tmp=$(mktemp -d)
trap 'rm -rf "$task_tmp"' EXIT
"${CXX:-g++}" -std=c++20 -O2 -pthread -IInclude -ISource -IExternal/frostjit/Include -IExternal/frostjit/Source \
    Tests/Unit/fallback_profile.cpp External/frostjit/Source/FrostJIT/Runtime/Profiling/FallbackProfile.cpp \
    -o "$task_tmp/test_fallback_profile"
"$task_tmp/test_fallback_profile" "$task_tmp/inventory.tsv"
