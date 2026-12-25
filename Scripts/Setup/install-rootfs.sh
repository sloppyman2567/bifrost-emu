#!/usr/bin/env bash
# install-rootfs.sh — install a standard AArch64 guest rootfs where bifrost-emu
# finds it without flags (see Docs/Development/ROOTFS.md).
#
# Usage:
#   ./Scripts/Setup/install-rootfs.sh                # per user: ~/.local/share/bifrost/rootfs
#   ./Scripts/Setup/install-rootfs.sh --glibc-2.44  # same runtime in a separate versioned profile
#   ./Scripts/Setup/install-rootfs.sh --toolchain-runtime # use the older SDK-based setup instead
#   ./Scripts/Setup/install-rootfs.sh --system       # /usr/local/share/bifrost/rootfs (needs root)
#   ./Scripts/Setup/install-rootfs.sh --prefix DIR   # DIR/share/bifrost/rootfs
#   ./Scripts/Setup/install-rootfs.sh --full         # also real-world and curl libraries
#   ./Scripts/Setup/install-rootfs.sh --profile NAME # a named rootfs: <data>/rootfs.d/NAME (bifrost-emu --rootfs-profile NAME)
#   ./Scripts/Setup/install-rootfs.sh --games        # also Linux game libraries (OpenAL, SDL2_ttf, Vorbis, ...); profile "games"
#   ./Scripts/Setup/install-rootfs.sh --library NAME # add one library and what it needs, e.g. libfluidsynth.so.3 (repeatable);
#                                                    # bifrost-emu --setup-rootfs --for PROGRAM finds the names for you
#   ./Scripts/Setup/install-rootfs.sh --into DIR     # with --library: the installed rootfs to add it to
#   ./Scripts/Setup/install-rootfs.sh --rebuild      # with --games: rebuild from scratch instead of updating an existing install
#   ./Scripts/Setup/install-rootfs.sh --no-fetch     # use cached runtime archives or local toolchains; extras may still download
#   ./Scripts/Setup/install-rootfs.sh --uninstall    # remove the rootfs at the chosen location
#   ./Scripts/Setup/install-rootfs.sh --help
#
# The rootfs is built next to its destination and renamed into place. If publication
# fails, the installer tries to restore the previous tree. If restoration also fails,
# it keeps the backup and prints its path. Run setup as your own user.
# By default this downloads about 4 MB for pinned guest glibc 2.44 and musl; it does not change host libc.
# --glibc-2.44 selects the older named destination glibc-2.44 (or games-glibc-2.44 with --games).
# --toolchain-runtime or AARCH64_SYSROOT selects setup from a local or downloaded AArch64 SDK.
# --no-fetch skips the base runtime downloads; --full and --games can still fetch libraries.
# --games gets the game libraries from Debian (fetch-game-libs.py). When the
# destination already is a rootfs, --games checks its game libraries against the Debian index, exits if they are
# current, and otherwise updates a copy of it in place of rebuilding (no toolchains needed); --rebuild forces a rebuild.
# --library adds to an existing rootfs in place, and builds one first when there is none.
set -euo pipefail

PROJECT_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$PROJECT_ROOT"

DEST=""
PROFILE=""
GAMES=0
FULL=0
FETCH=1
REBUILD=0
UNINSTALL=0
NAMED_244=0
INTO=""
LIBRARIES=()
TOOLCHAIN_RUNTIME=0
while [ $# -gt 0 ]; do
    case "$1" in
        --user)      BASE="${XDG_DATA_HOME:-${HOME:?HOME is not set}/.local/share}/bifrost" ;;
        --system)    BASE="/usr/local/share/bifrost" ;;
        --prefix)    [ $# -ge 2 ] || { echo "--prefix needs a directory" >&2; exit 2; }
                     BASE="${2%/}/share/bifrost"; shift ;;
        --profile)   [ $# -ge 2 ] || { echo "--profile needs a name" >&2; exit 2; }
                     PROFILE="$2"; shift ;;
        --library)   [ $# -ge 2 ] || { echo "--library needs a name" >&2; exit 2; }
                     LIBRARIES+=(--library "$2"); shift ;;
        --into)      [ $# -ge 2 ] || { echo "--into needs a directory" >&2; exit 2; }
                     INTO="${2%/}"; shift ;;
        --games)     GAMES=1 ;;
        --glibc-2.44) NAMED_244=1 ;;
        --toolchain-runtime) TOOLCHAIN_RUNTIME=1 ;;
        --full)      FULL=1 ;;
        --rebuild)   REBUILD=1 ;;
        --no-fetch)  FETCH=0 ;;
        --uninstall) UNINSTALL=1 ;;
        --help|-h)   sed -n '2,/^set /p' "$0" | sed '$d; s/^# \?//'; exit 0 ;;
        *)           echo "unknown option: $1 (try --help)" >&2; exit 2 ;;
    esac
    shift
done
# Preserve the existing versioned destination of --glibc-2.44.
if [ -z "$PROFILE" ]; then
    if [ "$NAMED_244" = 1 ]; then
        PROFILE=glibc-2.44
        [ "$GAMES" = 0 ] || PROFILE=games-glibc-2.44
    elif [ "$GAMES" = 1 ]; then
        PROFILE=games
    fi
fi
if [ -n "$PROFILE" ] && ! [[ "$PROFILE" =~ ^[A-Za-z0-9_][A-Za-z0-9._-]{0,63}$ ]]; then
    echo "error: invalid profile name '$PROFILE' (letters, digits, '.', '_', '-'; max 64)" >&2; exit 2
fi
[ -n "${BASE:-}" ] || BASE="${XDG_DATA_HOME:-${HOME:?HOME is not set}/.local/share}/bifrost"
if [ -n "$PROFILE" ]; then DEST="$BASE/rootfs.d/$PROFILE"; else DEST="$BASE/rootfs"; fi
[ -z "$INTO" ] || DEST="$INTO"

has_loader() {
    [ -e "$1/lib/ld-linux-aarch64.so.1" ] || [ -e "$1/lib/ld-musl-aarch64.so.1" ]
}

if [ -n "$INTO" ] && { [ "${#LIBRARIES[@]}" = 0 ] || [ "$UNINSTALL$REBUILD$GAMES$FULL" != 0000 ]; }; then
    echo "--into only goes with --library" >&2; exit 2
fi
if [ -n "$INTO" ] && ! has_loader "$INTO"; then echo "error: $INTO is not a rootfs" >&2; exit 1; fi

# Adds LIBRARIES to a rootfs. Status 4: some could not be added, and the script said which.
add_libraries() {
    local status=0 count=$((${#LIBRARIES[@]} / 2)) noun=libraries
    [ "$count" != 1 ] || noun=library
    echo "Looking up $count $noun in Debian's package lists (about 22 MB)..."
    python3 -I Scripts/Setup/fetch-game-libs.py "$1" "${LIBRARIES[@]}" || status=$?
    [ "$status" = 0 ] || [ "$status" = 4 ] || return "$status"
    python3 -I Scripts/Setup/make-ld-cache.py "$1" >/dev/null || return 1
    return "$status"
}
if [ "${#LIBRARIES[@]}" != 0 ] && [ "$UNINSTALL$REBUILD$GAMES$FULL" = 0000 ] && has_loader "$DEST"; then
    if [ ! -w "$DEST/usr/lib" ] || [ ! -w "$DEST/etc" ]; then
        echo "error: you can't write to $DEST. It belongs to the whole system: run the same command with sudo." >&2; exit 1
    fi
    add_libraries "$DEST" || exit $?
    exit 0
fi

if [ "$UNINSTALL" = 1 ]; then
    if [ ! -e "$DEST" ]; then
        echo "nothing to remove at $DEST"
        # The same rootfs in the other standard places. make uses /usr/local unless PREFIX is set, and under sudo
        # HOME may be root's, so the invoking user's home counts too.
        REL="${DEST#"$BASE"/}"
        homes=("${HOME:?HOME is not set}")
        if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
            sudo_home=$(getent passwd "$SUDO_USER" | cut -d: -f6) && [ -n "$sudo_home" ] && homes+=("$sudo_home")
        fi
        seen=" $BASE "
        for cand in "${XDG_DATA_HOME:-$HOME/.local/share}/bifrost" "${homes[@]/%//.local/share/bifrost}" /usr/local/share/bifrost; do
            case "$seen" in *" $cand "*) continue ;; esac
            seen+="$cand "
            [ -e "$cand/$REL" ] || continue
            note=""
            [ "$cand" != /usr/local/share/bifrost ] && [ "$(id -u)" = 0 ] && note=" (as yourself, without sudo)"
            echo "  there is one at $cand/$REL: run $0 --uninstall --prefix ${cand%/share/bifrost}${PROFILE:+ --profile $PROFILE}$note"
        done
        exit 0
    fi
    # Only delete something that looks like a rootfs, never an arbitrary directory.
    has_loader "$DEST" || { echo "refusing to remove $DEST: no AArch64 loader inside" >&2; exit 1; }
    rm -rf -- "$DEST"
    echo "removed $DEST"
    exit 0
fi

# --games on a matching rootfs: refresh only the game libraries. An explicit 2.44 request on an
# older custom profile rebuilds that profile with 2.44 rather than leaving its old base in place.
if [ "$NAMED_244" = 1 ] && { [ "$TOOLCHAIN_RUNTIME" = 1 ] || [ -n "${AARCH64_SYSROOT:-}" ]; }; then
    echo 'error: --glibc-2.44 cannot be combined with --toolchain-runtime or AARCH64_SYSROOT.' >&2
    exit 2
fi
PINNED_RUNTIME=1
if [ "$TOOLCHAIN_RUNTIME" = 1 ] || [ -n "${AARCH64_SYSROOT:-}" ]; then
    PINNED_RUNTIME=0
fi
UPDATE=0
if [ "$GAMES" = 1 ] && [ "$FULL" = 0 ] && [ "$REBUILD" = 0 ] && has_loader "$DEST" &&
   { [ "$NAMED_244" = 0 ] || python3 -I Scripts/Setup/fetch-rootfs-runtime.py "$DEST" --matches; }; then
    if python3 -I Scripts/Setup/fetch-game-libs.py "$DEST" --check; then
        echo "$DEST is up to date."
        exit 0
    fi
    UPDATE=1
fi

if [ "$UPDATE" = 0 ] && [ "$PINNED_RUNTIME" = 0 ] && { [ ! -d Tools/aarch64-linux-gnu-cross ] || [ ! -d Tools/aarch64-linux-musl-cross ]; }; then
    if [ "$FETCH" = 0 ]; then
        echo "error: the glibc/musl toolchains are missing from Tools/." >&2
        echo "  Run ./Scripts/Setup/install-rootfs.sh --toolchain-runtime as your own user first," >&2
        echo "  or ./Tools/Fetch/fetch-glibc-toolchain.sh and ./Tools/Fetch/fetch-musl-toolchain.sh." >&2
        exit 1
    fi
    [ -d Tools/aarch64-linux-gnu-cross ] || bash ./Tools/Fetch/fetch-glibc-toolchain.sh
    [ -d Tools/aarch64-linux-musl-cross ] || bash ./Tools/Fetch/fetch-musl-toolchain.sh
fi

PARENT="$(dirname "$DEST")"
mkdir -p "$PARENT"
STAGE="$(mktemp -d "$PARENT/.rootfs-new.XXXXXX")"
OLD=""
# Never delete the previous rootfs on a failed publish or failed rollback.
cleanup() {
    rm -rf -- "$STAGE"
    if [ -n "$OLD" ] && { [ -d "$OLD" ] || [ -L "$OLD" ]; }; then
        if [ -e "$DEST" ] || [ -L "$DEST" ] || ! mv -T -- "$OLD" "$DEST"; then
            echo "error: previous rootfs retained at $OLD" >&2
        fi
    fi
}
trap cleanup EXIT

if [ "$UPDATE" = 1 ]; then
    echo "Updating a copy of $DEST in $STAGE"
    cp -a -- "$DEST/." "$STAGE/"
else
    echo "Building rootfs in $STAGE"
    if [ "$PINNED_RUNTIME" = 1 ]; then
        download_options=()
        [ "$FETCH" = 1 ] || download_options+=(--no-fetch)
        python3 -I Scripts/Setup/fetch-rootfs-runtime.py "$STAGE" "${download_options[@]}"
        BIFROST_ROOTFS_INSTALLER=1 bash ./Scripts/Setup/setup-rootfs.sh "$STAGE" --runtime-ready
    else
        BIFROST_ROOTFS_INSTALLER=1 bash ./Scripts/Setup/setup-rootfs.sh "$STAGE"
    fi
    # setup-rootfs.sh also supports single-toolchain development trees. A
    # standard install, however, promises both runtimes. Never publish a
    # partial rebuild over an existing installation if a toolchain is damaged.
    for lib in ld-linux-aarch64.so.1 libc.so.6 ld-musl-aarch64.so.1; do
        if [ ! -f "$STAGE/lib/$lib" ] || [ ! -s "$STAGE/lib/$lib" ]; then
            echo "error: incomplete rootfs: missing or empty /lib/$lib" >&2
            exit 1
        fi
    done
fi
if [ "$FULL" = 1 ]; then
    # Optional extras: a mirror problem must not cost the rootfs that was just built.
    for fetcher in fetch-realworld-libs.sh fetch-curl-deps.sh; do
        if ! bash ./Scripts/Setup/"$fetcher" "$STAGE"; then
            echo "warning: $fetcher failed (reason above); continuing without those optional libraries." >&2
            echo "  Run install-rootfs.sh --full again later to add them." >&2
        fi
    done
    python3 -I Scripts/Setup/make-ld-cache.py "$STAGE"
fi
if [ "$GAMES" = 1 ]; then
    python3 -I Scripts/Setup/fetch-game-libs.py "$STAGE"
    python3 -I Scripts/Setup/make-ld-cache.py "$STAGE"
fi
LIBRARY_STATUS=0
if [ "${#LIBRARIES[@]}" != 0 ]; then
    add_libraries "$STAGE" || LIBRARY_STATUS=$?
    [ "$LIBRARY_STATUS" = 0 ] || [ "$LIBRARY_STATUS" = 4 ] || exit "$LIBRARY_STATUS"
fi
# A rebuild starts from nothing, so what --library added before is gone.
DROPPED=0
[ "$UPDATE" = 1 ] || [ ! -f "$DEST/etc/bifrost-program-libs.txt" ] || DROPPED=1
has_loader "$STAGE" || { echo "error: the built rootfs has no AArch64 loader" >&2; exit 1; }
chmod 755 "$STAGE"   # mktemp creates 0700; other users must be able to read an installed rootfs

# A plain rename can replace an empty directory, but must not discard other
# data. Back up only a tree we would also accept for --uninstall.
if [ -d "$DEST" ] && has_loader "$DEST"; then
    # Rename the link itself, never its target. Keep relative links in their
    # original parent. mv -T needs a non-directory placeholder for a link.
    if [ -L "$DEST" ]; then
        OLD="$(mktemp "$PARENT/.rootfs-old.XXXXXX")"
    else
        OLD="$(mktemp -d "$PARENT/.rootfs-old.XXXXXX")"
    fi
    if ! mv -T -- "$DEST" "$OLD"; then
        if [ -d "$OLD" ]; then rmdir -- "$OLD"; else rm -f -- "$OLD"; fi
        OLD=""
        exit 1
    fi
fi
if ! mv -T -- "$STAGE" "$DEST"; then
    echo "error: cannot move the new rootfs to $DEST" >&2
    exit 1
fi
[ -z "$OLD" ] || rm -rf -- "$OLD"
echo "Installed rootfs: $DEST"
if [ -n "$PROFILE" ]; then
    echo "Use it with: bifrost-emu --rootfs-profile $PROFILE PROGRAM  (see bifrost-emu --rootfs-list)"
else
    echo "bifrost-emu finds it automatically (see Docs/Development/ROOTFS.md for the search order)."
fi
[ "$DROPPED" = 0 ] || echo "Libraries you had added for single programs are not in it: run bifrost-emu --setup-rootfs --for PROGRAM again."
exit "$LIBRARY_STATUS"
