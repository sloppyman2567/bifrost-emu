#!/bin/sh
# install.sh — install bifrost-emu from this clone, with Asgard and a Linux rootfs if you want them.
#
# Usage:
#   sh install.sh                         # asks what to install
#   sh install.sh --emulator              # the emulator only
#   sh install.sh --asgard                # the emulator and Asgard (Android)
#   sh install.sh --reuse-build           # install existing emulator + Asgard; asks before building anything
#   sh install.sh --rootfs | --no-rootfs  # a Linux rootfs for the emulator (default: asked, except with --asgard)
#   sh install.sh --prefix DIR            # install under DIR instead of ~/.local
#   sh install.sh --skip-deps             # use the host packages already installed
#   sh install.sh --dry-run               # print the plan and change nothing
#   sh install.sh --help
#
# It runs the same steps as `make bootstrap`: Scripts/Setup/install-deps.sh installs the host packages,
# SDL3 comes from the distribution or is built from source by Tools/Fetch/fetch-sdl3.py, `make` builds the
# emulator and `make provision-asgard` sets up the Android runtime. The one question bootstrap does not ask
# is the Linux rootfs, which dynamically linked ARM64 programs need. Every download resumes, so an
# interrupted run can simply be started again. On an immutable system (Bazzite, Silverblue, SteamOS) it
# stops and shows the Distrobox commands instead of trying to install packages on the read-only host.
set -eu

usage() {
    sed -n '2,/^set -eu/p' "$0" | sed '$d; s/^# \{0,1\}//'
}

die() {
    printf 'error: %s\n' "$*" >&2
    exit 1
}

say() {
    printf '%s\n' "$*"
}

warn() {
    printf 'warning: %s\n' "$*" >&2
}

if [ -t 1 ]; then
    BOLD=$(printf '\033[1m'); DIM=$(printf '\033[2m'); RESET=$(printf '\033[0m')
else
    BOLD=; DIM=; RESET=
fi

step()  { printf '\n%s==> %s%s\n' "$BOLD" "$*" "$RESET"; }
note()  { printf '    %s%s%s\n' "$DIM" "$*" "$RESET"; }

run() {
    if [ "$DRY_RUN" = 1 ]; then
        printf '    would run: %s\n' "$*"
        return 0
    fi
    "$@"
}

MODE=""
WANT_ROOTFS=""
PREFIX=${BIFROST_PREFIX:-${HOME:?HOME is not set}/.local}
SKIP_DEPS=0
REUSE_BUILD=0
DRY_RUN=0

while [ $# -gt 0 ]; do
    case "$1" in
        --emulator)  MODE=emulator ;;
        --asgard)    MODE=asgard ;;
        --rootfs)    WANT_ROOTFS=1 ;;
        --no-rootfs) WANT_ROOTFS=0 ;;
        --prefix)    [ $# -ge 2 ] || die "--prefix needs a directory"
                     PREFIX=$2; shift ;;
        --skip-deps) SKIP_DEPS=1 ;;
        --reuse-build) REUSE_BUILD=1 ;;
        --dry-run)   DRY_RUN=1 ;;
        --help|-h)   usage; exit 0 ;;
        *)           die "unknown option: $1 (try --help)" ;;
    esac
    shift
done

# ── Where the source is ────────────────────────────────────────────────
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) || die "cannot find this script's directory"
if [ ! -f "$ROOT/Makefile" ] || [ ! -d "$ROOT/Scripts/Setup" ]; then
    die "run this from a bifrost-emu clone: git clone https://github.com/sloppyman2567/bifrost-emu && cd bifrost-emu && sh install.sh"
fi
INVOKED_FROM=$(pwd -P) || die "cannot find the directory where this installer was started"
cd "$ROOT" || die "cannot enter $ROOT"

case "$PREFIX" in
    /*) ;;
    *)  PREFIX=$(pwd)/$PREFIX ;;
esac

[ "$(id -u)" != 0 ] || die "run this as your own user; it builds as you and asks for sudo only for packages"

case "$(uname -s)" in
    Linux) ;;
    *) die "bifrost-emu runs on Linux only (this is $(uname -s))" ;;
esac
case "$(uname -m)" in
    x86_64|amd64) ;;
    *) die "bifrost-emu runs on x86_64 Linux only (this is $(uname -m))" ;;
esac
if ! grep -qw sse4_1 /proc/cpuinfo 2>/dev/null || ! grep -qw fma /proc/cpuinfo 2>/dev/null; then
    warn "this CPU has no SSE4.1 or FMA3: the JIT will refuse to start (--no-jit still runs, slowly)"
fi

DISTRO=""
OS_ID=""
OS_LIKE=""
if [ -r /etc/os-release ]; then
    DISTRO=$(. /etc/os-release; printf '%s' "${PRETTY_NAME:-${NAME:-}}")
    OS_ID=$(. /etc/os-release; printf '%s' "${ID:-}")
    OS_LIKE=$(. /etc/os-release; printf '%s' "${ID_LIKE:-}")
fi
MANAGER=""
for candidate in apt-get dnf zypper pacman; do
    if command -v "$candidate" >/dev/null 2>&1; then MANAGER=$candidate; break; fi
done

# A container is where an immutable host is meant to install packages; the host's root is read-only.
in_container() {
    [ -n "${container:-}" ] || [ -n "${DISTROBOX_ENTER_PATH:-}" ] || [ -n "${TOOLBOX_PATH:-}" ] \
        || [ -e /.dockerenv ] || [ -e /run/.containerenv ]
}

is_immutable() {
    [ -e /run/ostree-booted ] && return 0
    case "$OS_ID $OS_LIKE" in
        *steamos*|*bazzite*|*silverblue*|*kinoite*|*bluefin*|*aurora*|*microos*|*aeon*) return 0 ;;
    esac
    return 1
}

distrobox_image() {
    case "$OS_ID $OS_LIKE" in
        *steamos*|*arch*) echo "archlinux:latest" ;;
        *microos*|*aeon*|*opensuse*) echo "registry.opensuse.org/opensuse/tumbleweed:latest" ;;
        *)
            fedora=$(rpm -E %fedora 2>/dev/null || true)
            case "$fedora" in ''|*[!0-9]*) fedora=44 ;; esac
            echo "registry.fedoraproject.org/fedora-toolbox:$fedora"
            ;;
    esac
}

if is_immutable && ! in_container; then
    IMAGE=$(distrobox_image)
    step "Immutable system"
    say "${DISTRO:-This system} keeps its system files read-only, so packages cannot be installed on the host."
    say "Build and run bifrost-emu inside a Distrobox container instead:"
    say ""
    say "  distrobox create --name bifrost --image $IMAGE"
    say "  distrobox enter bifrost -- sh \"$ROOT/install.sh\""
    say ""
    say "Then start bifrost-emu from that container: distrobox enter bifrost"
    if ! command -v distrobox >/dev/null 2>&1; then
        say ""
        say "Distrobox is not installed: see https://distrobox.it, or run these steps in a container you already have."
    fi
    if [ "$DRY_RUN" = 1 ]; then
        exit 0
    fi
    die "nothing was installed"
fi

# ── What to install ────────────────────────────────────────────────────
ASKED=0
if [ -z "$MODE" ] && [ "$REUSE_BUILD" = 0 ]; then
    ASKED=1
    say ""
    say "${BOLD}What would you like to install?${RESET}"
    say "Everything goes under $PREFIX."
    say "  1) bifrost-emu              run ARM64 Linux programs (default)"
    say "  2) bifrost-emu + Asgard     also Android games and apps (about 1.3 GB of downloads)"
    say "  3) reuse existing build     install Bifrost + Asgard from what is already built"
    while :; do
        printf 'Choice [1/2/3, Enter = 1]: '
        read -r answer || die "no answer; run again with --emulator or --asgard"
        case "$answer" in
            1|'') MODE=emulator; break ;;
            2) MODE=asgard; break ;;
            3) MODE=asgard; REUSE_BUILD=1; break ;;
            *) say "Please type 1, 2 or 3." ;;
        esac
    done
fi

if [ "$REUSE_BUILD" = 1 ]; then
    MODE=${MODE:-asgard}
    [ "$WANT_ROOTFS" != 1 ] || die "--reuse-build cannot build a Linux rootfs; omit --rootfs"
    WANT_ROOTFS=0
fi

# The menu sets up the plain emulator the same way with or without Android. --asgard alone stays unattended.
if [ -z "$WANT_ROOTFS" ] && { [ "$MODE" = emulator ] || [ "$ASKED" = 1 ]; }; then
    say ""
    say "${BOLD}A Linux rootfs?${RESET}"
    say "Dynamically linked ARM64 programs need one (about 4 MB for guest glibc and musl)."
    say "Android apps do not use it; you can install it later with: bifrost-emu --setup-rootfs"
    printf 'Install it now? [Y/n]: '
    read -r answer || die "no answer; pass --rootfs or --no-rootfs"
    case "$answer" in
        n|N|no|NO) WANT_ROOTFS=0 ;;
        *)         WANT_ROOTFS=1 ;;
    esac
fi
[ -n "$WANT_ROOTFS" ] || WANT_ROOTFS=0

if [ "$REUSE_BUILD" = 1 ]; then
    step "Installing the existing build to $PREFIX"
    run make install-check INSTALL_EXISTING=1
    if [ "$MODE" = asgard ]; then
        # An offline install refuses Android files that are missing or out of date. Someone at the keyboard can have
        # them built instead: without --offline, install-asgard builds those first.
        OFFLINE=1
        if [ "$DRY_RUN" = 0 ] && { [ "$ASKED" = 1 ] || [ -t 0 ]; } \
            && ! report=$(python3 -B Scripts/Android/android_provisioning.py --check); then
            say ""
            printf '%s\n' "$report" | grep -v '^Run: ' || true
            printf 'Build them now? This may download files. [Y/n]: '
            read -r answer || die "nothing was installed"
            case "$answer" in
                n|N|no|NO) die "nothing was installed" ;;
                *)         OFFLINE=0 ;;
            esac
        fi
        run env BIFROST_INSTALL_PREFLIGHT_DONE=1 make install-asgard PREFIX="$PREFIX" ASGARD_OFFLINE="$OFFLINE" \
            || die "nothing was installed (the reason is above); 'make android-provision' brings the Android files up to date"
    fi
    run env BIFROST_INSTALL_PREFLIGHT_DONE=1 make install PREFIX="$PREFIX" INSTALL_EXISTING=1
else

# ── Host packages ──────────────────────────────────────────────────────
step "Host packages"
if [ "$SKIP_DEPS" = 1 ]; then
    note "skipped (--skip-deps)"
else
    note "${DISTRO:-this distribution}${MANAGER:+, using $MANAGER when something is missing}"
    if [ "$DRY_RUN" = 1 ]; then
        if [ "$MODE" = asgard ]; then
            run bash Scripts/Setup/install-deps.sh --dry-run
        else
            run bash Scripts/Setup/install-deps.sh --no-asgard --dry-run
        fi || die "could not work out the missing packages"
    else
        if [ "$MODE" = asgard ]; then
            run bash Scripts/Setup/install-deps.sh --yes
        else
            run bash Scripts/Setup/install-deps.sh --no-asgard --yes
        fi || die "installing the host packages failed"
    fi
fi

# ── SDL3, for the Android window ───────────────────────────────────────
have_sdl3() {
    PKG_CONFIG_PATH="${PKG_CONFIG_PATH:+$PKG_CONFIG_PATH:}$ROOT/Tools/sdl3/lib/pkgconfig" \
        pkg-config --exists 'sdl3 >= 3.2.0' 2>/dev/null
}

distro_has_sdl3() {
    case "$MANAGER" in
        apt-get) apt-cache show libsdl3-dev >/dev/null 2>&1 ;;
        dnf)     dnf -q info SDL3-devel >/dev/null 2>&1 ;;
        zypper)  zypper --non-interactive search --match-exact SDL3-devel >/dev/null 2>&1 ;;
        pacman)  pacman -Si sdl3 >/dev/null 2>&1 ;;
        *)       return 1 ;;
    esac
}

if [ "$MODE" = asgard ]; then
    step "SDL3 (the host window Android apps draw into)"
    if have_sdl3; then
        if pkg-config --exists 'sdl3 >= 3.2.0' 2>/dev/null; then
            note "SDL3 $(pkg-config --modversion sdl3 2>/dev/null) found on the system"
        else
            note "using the SDL3 $(PKG_CONFIG_PATH="${PKG_CONFIG_PATH:+$PKG_CONFIG_PATH:}$ROOT/Tools/sdl3/lib/pkgconfig" pkg-config --modversion sdl3 2>/dev/null) already built in Tools/sdl3"
        fi
    else
        if [ "$SKIP_DEPS" = 1 ] && distro_has_sdl3; then
            say "    SDL3 is packaged on this distribution but not installed, and --skip-deps leaves packages alone."
        elif distro_has_sdl3; then
            warn "the distribution packages SDL3 but pkg-config cannot find it; building it from source instead"
        else
            say "    This distribution has no SDL3 package: building SDL3 3.4.18 from source with X11/Wayland support."
        fi
        command -v cmake >/dev/null 2>&1 || die "building SDL3 needs CMake: install cmake (and the X11/Wayland development packages) and run this again"
        command -v python3 >/dev/null 2>&1 || die "building SDL3 needs Python 3: install python3 and run this again"
        run python3 Tools/Fetch/fetch-sdl3.py || die "SDL3 could not be built; Android apps would have no host window"
        if [ "$DRY_RUN" = 0 ]; then
            have_sdl3 || die "SDL3 is still missing after the build"
        fi
    fi
else
    step "SDL3 (the host window Android apps draw into)"
    note "not needed: only Android apps use it"
fi

# ── The emulator ───────────────────────────────────────────────────────
step "Building bifrost-emu"
JOBS=$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
run make -j"$JOBS" || die "the build failed; the compiler errors are above"
step "Installing bifrost-emu to $PREFIX"
run make install PREFIX="$PREFIX" || die "installing to $PREFIX failed (is it writable?)"

# ── Asgard ─────────────────────────────────────────────────────────────
if [ "$MODE" = asgard ]; then
    step "Installing Asgard (the Android layer)"
    note "about 1.3 GB of pinned downloads the first time; an interrupted run resumes"
    run make provision-asgard PREFIX="$PREFIX" || die "Asgard setup failed; run this again to resume the downloads"
fi

# ── Linux rootfs ───────────────────────────────────────────────────────
if [ "$WANT_ROOTFS" = 1 ]; then
    step "Installing the Linux rootfs"
    note "about 4 MB of pinned guest libraries; reruns keep verified downloads"
    run bash Scripts/Setup/install-rootfs.sh --prefix "$PREFIX" || die "the rootfs setup failed; run this again to resume"
fi

fi  # fresh setup

# ── Done ───────────────────────────────────────────────────────────────
step "Done"
if [ "$DRY_RUN" = 1 ]; then
    say "Would install under $PREFIX (nothing was changed)"
else
    say "Installed under $PREFIX"
fi
# Quote one path as a copyable command word in POSIX shells and fish.
quote_path() {
    printf "'"
    remainder=$1
    while :; do
        plain=${remainder%%[\'\\]*}
        printf '%s' "$plain"
        remainder=${remainder#"$plain"}
        case "$remainder" in
            \'*) printf '%s' "'\\''"; remainder=${remainder#?} ;;
            \\*) printf '%s' "'\\\\'"; remainder=${remainder#?} ;;
            *) printf "'"; return ;;
        esac
    done
}

show_path_selection() {
    expected=$PREFIX/bin/$1
    # Relative PATH entries are relative to the caller, not the source folder.
    selected=$(CDPATH= cd -- "$INVOKED_FROM" && command -v "$1") || selected=
    if [ -z "$selected" ]; then
        say "$1 is not on PATH. Use the full path below."
        return
    fi
    case "$selected" in
        /*) ;;
        *) selected=$INVOKED_FROM/$selected ;;
    esac
    if [ "$selected" != "$expected" ] && ! [ "$selected" -ef "$expected" ]; then
        say "$1 on PATH currently points to $(quote_path "$selected"). Use the full path below."
    fi
}

say ""
show_path_selection bifrost-emu
[ "$MODE" != asgard ] || show_path_selection asgard
emulator_command=$(quote_path "$PREFIX/bin/bifrost-emu")
say "  $emulator_command ./program-arm64  # run a Linux ARM64 program"
[ "$WANT_ROOTFS" = 1 ] || say "  $emulator_command --setup-rootfs  # add Linux guest libraries later"
if [ "$MODE" = asgard ]; then
    say "  $emulator_command game.apk  # install and run an Android app"
    say "  $(quote_path "$PREFIX/bin/asgard") launcher  # open the app library"
fi
if in_container; then
    say ""
    say "This install was built inside a container: start bifrost-emu from that same container."
fi
say ""
say "To update, run 'git pull' here and then 'sh install.sh' again."
