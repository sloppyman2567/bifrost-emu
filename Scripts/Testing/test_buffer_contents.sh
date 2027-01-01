#!/usr/bin/env bash
# What the OpenGL thunk remembers of a buffer between two maps (BufferContents.hpp), on this machine; gles_fuzz tries it with a driver.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
work=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-buffer-contents.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
"${CXX:-g++}" -O1 -std=c++20 -Wall -Wextra -ISource Tests/Unit/buffer_contents.cpp -o "$work/buffer_contents"
"$work/buffer_contents"
