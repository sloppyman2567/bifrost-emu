#!/usr/bin/env bash
# What `bifrost-emu` prints with no arguments: its Status lines must report what a real launch would find, and name
# the command that fixes what is missing. --help-all must list every option the parser accepts.
set -euo pipefail

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-start-page.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
mkdir -p "$WORK/inst" "$WORK/xdg/bifrost" "$WORK/home"
# A host that sets XDG_CONFIG_HOME must not have its real config edited by --rootfs-default: it stays empty (checked at the end).
export XDG_CONFIG_HOME="$WORK/real-config"
cp "$EMU" "$WORK/inst/bifrost-emu"   # away from the checkout, so its rootfs and Asgard are not found by accident
cd "$WORK"
run() { env -u BIFROST_ROOT -u BIFROST_ROOTFS_PROFILE -u BIFROST_ASGARD -u BIFROST_CONFIG -u XDG_CONFIG_HOME HOME="$WORK/home" XDG_DATA_HOME="$WORK/xdg" "$WORK/inst/bifrost-emu" "$@" 2>&1; }

fail=0
expect() {  # name, pattern, text
    if grep -qE -- "$2" <<<"$3"; then echo "PASS $1"; else echo "FAIL $1: no match for '$2'"; echo "$3" | head -30; fail=1; fi
}
refuse() {  # name, pattern, text
    if grep -qE -- "$2" <<<"$3"; then echo "FAIL $1: '$2' should not appear"; fail=1; else echo "PASS $1"; fi
}

# A system-wide install is really there for a launch to find, so its "missing" cases cannot be tested on this host.
system_has() { [[ -e /usr/local/share/bifrost/$1 || -e /usr/share/bifrost/$1 ]]; }
page=$(run)
if system_has rootfs; then echo "SKIP rootfs missing (a system rootfs is installed)"
else expect "rootfs missing names its fix" 'Linux libraries +not installed +bifrost-emu --setup-rootfs$' "$page"; fi
if system_has rootfs.d/games; then echo "SKIP games missing (a system games profile is installed)"
else expect "games missing names its fix" 'Linux game libraries +not installed +bifrost-emu --setup-rootfs --games$' "$page"; fi
if system_has asgard; then echo "SKIP Asgard missing (a system Asgard is installed)"
else
    expect "Asgard missing is reported" 'Android \(Asgard\) +not installed' "$page"
    refuse "no library command without Asgard" 'open the app library' "$page"
fi
refuse "the page leaves out internal options" '--asgard-broker' "$page"
expect "the page shows how to set up libraries" '--setup-rootfs +install or update' "$page"

mkdir -p "$WORK/xdg/bifrost/rootfs/lib" "$WORK/xdg/bifrost/rootfs.d/games/lib"
touch "$WORK/xdg/bifrost/rootfs/lib/ld-musl-aarch64.so.1" "$WORK/xdg/bifrost/rootfs.d/games/lib/ld-musl-aarch64.so.1"
mkdir -p "$WORK/xdg/bifrost/asgard/Scripts/Android" "$WORK/xdg/bifrost/asgard/Tools/android-tools"
touch "$WORK/xdg/bifrost/asgard/Scripts/Android/asgard.py"
page=$(run)
expect "rootfs found" 'Linux libraries +installed' "$page"
expect "games profile found" 'Linux game libraries +installed' "$page"
if system_has asgard; then echo "SKIP a script without its toolchain (a system Asgard is installed)"
else expect "a script without its toolchain is not set up" 'Android \(Asgard\) +not installed' "$page"; fi
install -m 0755 /dev/null "$WORK/xdg/bifrost/asgard/Tools/android-tools/aapt2"
page=$(run)
expect "Asgard found" 'Android \(Asgard\) +installed' "$page"
expect "library command shown, clear of its description" 'asgard launcher +open the app library' "$page"

# --rootfs-default edits the user's own config, and only its one line.
conf="$WORK/home/.config/bifrost/config.toml"
in_use() { run --rootfs-list | sed -n 's/^\* *\([^ ]*\).*/\1/p'; }
expect "the normal rootfs is in use at first" '^default$' "$(in_use)"
out=$(run --rootfs-default games); expect "saying where it saved" "games rootfs \(saved in $conf\)" "$out"
expect "the games profile is in use" '^games$' "$(in_use)"
expect "the page says which is in use" 'Linux libraries +installed, using games' "$(run)"
printf '# mine\n[jit]\nthreshold = 7\n\n[paths]\n# about the rootfs\nprofile = "games"\n\n[log]\nquiet = true\n' > "$conf"
run --rootfs-default default > /dev/null
expect "default goes back" '^default$' "$(in_use)"
kept=$(cat "$conf")
expect "comments stay" '# about the rootfs' "$kept"; expect "other settings stay" 'threshold = 7' "$kept"; expect "other sections stay" 'quiet = true' "$kept"
refuse "the line is gone" '^profile' "$kept"
before=$(cat "$conf"); status=0; out=$(run --rootfs-default nothing-here) || status=$?
expect "a missing profile is refused" 'not installed; nothing changed' "$out"
[[ $status == 2 && "$before" == "$(cat "$conf")" ]] && echo "PASS it changes nothing" || { echo "FAIL a refused name changed the config or the status ($status)"; fail=1; }
status=0; run --rootfs-default '../evil' > /dev/null || status=$?
[[ $status == 2 ]] && echo "PASS a bad name is refused" || { echo "FAIL a bad name got status $status"; fail=1; }
mkdir -p "$WORK/dotfiles"; mv "$conf" "$WORK/dotfiles/config.toml"; ln -s "$WORK/dotfiles/config.toml" "$conf"
run --rootfs-default games > /dev/null
[[ -L "$conf" ]] && grep -q 'profile = "games"' "$WORK/dotfiles/config.toml" && echo "PASS a symlinked config stays a symlink" || { echo "FAIL symlinked config"; fail=1; }
run --rootfs-default default > /dev/null
mkdir -p "$WORK/other"; printf '[paths]\n' > "$WORK/other/bifrost.toml"
expect "a config that shadows it is named" 'bifrost.toml is read instead' "$(cd "$WORK/other" && run --rootfs-default games)"
expect "the environment is named" 'BIFROST_ROOTFS_PROFILE=x overrides' "$(env -u BIFROST_CONFIG -u XDG_CONFIG_HOME BIFROST_ROOTFS_PROFILE=x HOME="$WORK/home" XDG_DATA_HOME="$WORK/xdg" "$WORK/inst/bifrost-emu" --rootfs-default games 2>&1)"
run --rootfs-default default > /dev/null

# --jit-disk-cache-limit edits the same file, in its own section.
limit() { run --print-config | sed -n 's/^disk_cache_total = //p'; }
expect "the disk cache limit is 8 GiB at first" '^"8 GiB"$' "$(limit)"
expect "saying the new limit" "limit set to 20 GiB \(saved in " "$(run --jit-disk-cache-limit 20GiB)"
expect "the new limit is read" '^"20 GiB"$' "$(limit)"
expect "the other settings stay" 'threshold = 7' "$(cat "$conf")"
for size in '0 GiB' '1,072 MB' '65 GiB' '68,720 MB' '-3 GiB' '2.5 GiB' '20' 'lots' 'GiB' ''; do
    status=0; run --jit-disk-cache-limit "$size" > /dev/null || status=$?
    [[ $status == 2 && $(limit) == '"20 GiB"' ]] || { echo "FAIL a limit of '$size' got status $status and $(limit)"; fail=1; }
done
run --jit-disk-cache-limit '68,719 mb' > /dev/null; expect "68,719 MB is the most" '^"68719 MB"$' "$(limit)"
run --jit-disk-cache-limit 1073MB > /dev/null; expect "1,073 MB is the least" '^"1073 MB"$' "$(limit)"
run --jit-disk-cache-limit default > /dev/null; expect "default goes back to 8 GiB" '^"8 GiB"$' "$(limit)"

help=$(run --help); all=$(run --help-all)
expect "--help points to the full list" '--help-all' "$help"
refuse "--help leaves out internal options" '--asgard-broker' "$help"
expect "--help says options go first" 'Options go before the program' "$help"
# Every option the parser accepts, except the easter eggs and the prefixes it matches on.
if [[ -r "$REPO_ROOT/Source/Main.cpp" ]]; then
    while read -r option; do
        case "$option" in --bifrost|--rainbow|--|--no-|--window-stats-|--window-stats-mode=|--graphics-card=|--window_stats) continue ;; esac
        grep -qF -- "$option" <<<"$all" || { echo "FAIL --help-all omits $option"; fail=1; }
    done < <(grep -oE '"--?[a-zA-Z][a-zA-Z_-]*=?"' "$REPO_ROOT/Source/Main.cpp" | tr -d '"' | sort -u)
fi
[[ ! -e "$XDG_CONFIG_HOME" ]] && echo "PASS the real config directory was not touched" || { echo "FAIL --rootfs-default wrote to XDG_CONFIG_HOME:"; find "$XDG_CONFIG_HOME" -type f; fail=1; }
[[ $fail == 0 ]] && echo "test_start_page: ALL PASS"
exit "$fail"
