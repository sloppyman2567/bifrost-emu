#!/usr/bin/env bash
# Compile the CPU core (libfrostjit.a's sources) against a tree that holds only the core's own headers, so an include of a
# Bifrost header from FrostJIT, the interpreter or guest memory fails even though -ISource finds it in a normal build.
# `make core-include-check` passes the lists (FROST_LIB_SOURCES, FROST_LIB_HEADERS) and the generated-header directory.
# Usage: check_core_includes.sh GENERATED_DIR "SOURCES..." "HEADERS..."
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cd "$repo"
generated=$1
read -r -a sources <<< "$2"
read -r -a headers <<< "$3"
tree=$(mktemp -d)
trap 'rm -rf -- "$tree"' EXIT
# Files are linked one by one (never a directory), so a relative `..` include cannot reach the real tree.
for file in "${sources[@]}" "${headers[@]}"; do
    mkdir -p "$tree/$(dirname "$file")"
    ln -s "$repo/$file" "$tree/$file"
done
mkdir -p "$tree/generated"
cp "$generated/JitCodegenSwitches.inc" "$tree/generated/"
printf '%s\n' "${sources[@]}" | sed "s|^|$tree/|" | xargs -P "$(nproc)" -n 4 \
    "${CXX:-g++}" -std=c++20 -pthread -fsyntax-only -I"$tree/Include" -I"$tree/Source" -I"$tree/generated"
echo "CPU core includes only core headers: PASS (${#sources[@]} sources, ${#headers[@]} headers)"
