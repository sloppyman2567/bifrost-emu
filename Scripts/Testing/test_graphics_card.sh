#!/usr/bin/env bash
# The graphics card choice (--graphics-card, app setting graphics_card): the rules, and a Vulkan guest on a PC that seems to have
# two cards. Not covered: OpenGL on a real second card, which needs one.
set -euo pipefail
EMU=${BIFROST_EMU:-${EMU:-}}
[[ -z $EMU || $EMU = /* ]] || EMU="$PWD/$EMU"
cd "$(dirname "$0")/../.."
EMU=${EMU:-./bifrost-emu}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
flags=(-std=c++20 -pthread -IInclude -ISource -IExternal/frostjit/Include -IExternal/frostjit/Source -IThirdParty/VulkanHeaders/include)
"${CXX:-g++}" "${flags[@]}" Tests/Unit/graphics_card.cpp Source/System/Graphics/Display/GraphicsCard.cpp -ldl -o "$work/rules"
"$work/rules"
if "$EMU" --graphics-card fast true 2> "$work/bad.log"; then echo "FAIL: an unknown card was taken"; exit 1; fi
grep -q 'takes auto, dedicated or integrated' "$work/bad.log"

# The host's driver, and the same one again as an integrated card.
unset BIFROST_GRAPHICS_CARD VK_ICD_FILENAMES
manifest=
for file in /usr/share/vulkan/icd.d/*.json /etc/vulkan/icd.d/*.json; do
    if [[ -f $file && $(VK_DRIVER_FILES=$file "$work/rules" list) == dedicated* ]]; then manifest=$file; break; fi
done
if [[ -z $manifest ]]; then echo "SKIP: no dedicated card with a Vulkan driver"; exit 77; fi
library=$(python3 -c 'import json, os, sys
path = json.load(open(sys.argv[1]))["ICD"]["library_path"]
print(os.path.join(os.path.dirname(sys.argv[1]), path) if "/" in path else path)' "$manifest")
export BIFROST_TEST_VULKAN_DRIVER=$library
"${CXX:-g++}" "${flags[@]}" -shared -fPIC -DBIFROST_SECOND_CARD Tests/Unit/graphics_card.cpp -ldl -o "$work/second.so"
printf '{"file_format_version": "1.0.1", "ICD": {"library_path": "%s", "api_version": "1.4.0"}}\n' "$work/second.so" > "$work/second.json"
export VK_DRIVER_FILES=$manifest:$work/second.json
"$work/rules" list | cut -d'|' -f1,3
make cross CROSS_EXTRA=-IThirdParty/VulkanHeaders/include SRC=Tests/Apps/test_vulkan_graphics_card.c OUT=Tests/Apps/test_vulkan_graphics_card.elf > "$work/build.log" 2>&1 || { cat "$work/build.log"; exit 1; }
run() { timeout 30 "$EMU" "$@" Tests/Apps/test_vulkan_graphics_card.elf | tee "$work/run.log"; grep -q '^the queries agree' "$work/run.log"; }
run
[[ $(sed -n 's/^cards: //p' "$work/run.log" | wc -w) -ge 2 ]]
for kind in dedicated integrated; do run --graphics-card "$kind"; grep -qx "cards: $kind" "$work/run.log"; done
# A kind the PC does not have changes nothing.
export VK_DRIVER_FILES=$manifest
run --graphics-card integrated; grep -qx 'cards: dedicated' "$work/run.log"
echo "graphics card regression: ALL PASS"
