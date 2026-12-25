// Config.hpp — bifrost-emu configuration system.
//
// bifrost-emu historically configured itself through CLI flags and a
// growing pile of BIFROST_* env vars (BIFROST_NO_THREAD_JIT,
// BIFROST_JIT_VERIFY, BIFROST_ENABLE_FWD, BIFROST_THUNK_GRAPHICS,
// …). The config system unifies all of these into a
// single Config struct that can be loaded from a TOML-ish file, set
// programmatically by C API consumers, or filled in from CLI flags by
// Source/Main.cpp.
//
// Resolution precedence (highest to lowest):
//   1. CLI flag (e.g. --no-jit, --fb-dump PATH)
//   2. Env var (e.g. BIFROST_NO_JIT=1)
//   3. Config file ([jit] enabled = false)
//   4. Built-in defaults (see Config::defaults())
//
// The config file is a tiny TOML subset:
//   - [section] headers
//   - key = value lines (value is string, int, bool, or float)
//   - # line comments and trailing # comments
//   - bare keys ([A-Za-z0-9_]+)
// We deliberately don't support arrays, inline tables, multi-line
// strings, or quoted keys — that's enough for our use case and the
// parser is <200 lines.
//
// Example .bifrost.toml:
//
//   # ~/.bifrost.toml — global user defaults
//   [jit]
//   enabled = true
//   threshold = 0           # 0 = use JIT from start
//   verify = false
//   fwd = true
//   thread_jit = true
//   no_chain = false        # BIFROST_NO_CHAIN
//   no_selfloop = false     # BIFROST_NO_SELFLOOP
//   no_wex = false          # BIFROST_NO_WEX (security vs perf)
//   no_fma3 = false         # BIFROST_NO_FMA3
//
//   [fb]
//   width = 1280
//   height = 720
//   bpp = 32
//   dump = ""               # PPM path on exit (empty = no dump)
//
//   [audio]
//   sample_rate = 44100
//   channels = 2
//   sample_size = 2         # bytes per sample (16-bit signed)
//   dump = ""               # WAV path on exit
//
//   [paths]
//   rootfs = ""             # BIFROST_ROOT
//   profile = ""            # BIFROST_ROOTFS_PROFILE: installed rootfs profile (empty = default)
//   cwd = "/"               # guest-side cwd
//
//   [signal]
//   forward_host = true     # forward SIGINT/SIGTERM/SIGCHLD to guest
//
//   [perf]
//   stats_interval = 0      # 0 = no periodic instruction statistics
//
//   [android]
//   back_key = "escape"     # BIFROST_ANDROID_BACK_KEY; "none" disables
//   offline = false         # BIFROST_ANDROID_OFFLINE; no IP traffic except loopback
#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace arm64emu {
// ── Config ─────────────────────────────────────────────────────────────
// All knobs that affect emulator behavior. Each field has a sensible
// default; only override what you need.
struct Config {
    // ── [jit] ────────────────────────────────────────────────────────
    bool     jit_enabled       = true;
    uint64_t jit_threshold     = 0;        // 0 = JIT from start
    bool     jit_verify        = false;    // BIFROST_JIT_VERIFY
    bool     jit_fwd           = true;     // BIFROST_NO_FWD (inverted)
    bool     jit_thread_jit    = true;     // BIFROST_NO_THREAD_JIT (inverted)
    bool     jit_no_chain      = false;    // BIFROST_NO_CHAIN
    bool     jit_no_selfloop   = false;    // BIFROST_NO_SELFLOOP
    bool     jit_no_wex        = false;    // BIFROST_NO_WEX
    bool     jit_no_fma3       = false;    // BIFROST_NO_FMA3
    std::string jit_disk_cache;           // BIFROST_JIT_DISK_CACHE: "", "1" or "verify" (experimental)
    uint64_t jit_disk_cache_mb = 0;       // BIFROST_JIT_DISK_CACHE_MB (0: the default 1024)
    // The most all applications' stored code may take together, as a size with its unit ("20 GiB", "68719 MB"); empty is the
    // default. Every process that opens the cache cleans up for all of them, so they must agree: it belongs in a config
    // file, not in one game's settings. Main.cpp passes it on as BIFROST_JIT_DISK_CACHE_TOTAL_KB (PersistentCache.cpp).
    std::string jit_disk_cache_total;
    // ── [fb] ─────────────────────────────────────────────────────────
    uint32_t fb_width          = 1280;
    uint32_t fb_height         = 720;
    uint8_t  fb_bpp            = 32;
    std::string fb_dump_path;             // PPM path on exit (empty = none)
    // ── [audio] ──────────────────────────────────────────────────────
    uint32_t audio_sample_rate = 44100;
    uint8_t  audio_channels    = 2;
    uint8_t  audio_sample_size = 2;
    std::string audio_dump_path;          // WAV path on exit
    // ── [paths] ──────────────────────────────────────────────────────
    std::string rootfs_path;              // BIFROST_ROOT (empty = no VFS root)
    std::string rootfs_profile;           // BIFROST_ROOTFS_PROFILE (empty = default rootfs)
    std::string guest_cwd     = "/";
    // ── [signal] ─────────────────────────────────────────────────────
    bool     forward_host_signals = true;
    // ── [perf] ───────────────────────────────────────────────────────
    // Per-CPU instruction counter is always on; this controls the
    // periodic stats printout interval (in instructions). 0 = silent.
    uint64_t perf_stats_interval = 0;
    // ── [log] ────────────────────────────────────────────────────────
    bool     log_verbose       = false;
    bool     log_trace         = false;    // instruction trace (-d)
    bool     log_brk_verbose   = true;     // BRK warnings (always on)
    // ── [android] ────────────────────────────────────────────────────
    // Host key sent to Android apps as KEYCODE_BACK ("none" disables);
    // names are those of frost::android_keycode_for_name.
    std::string android_back_key = "escape";  // BIFROST_ANDROID_BACK_KEY
    std::string android_enter_key = "enter";  // BIFROST_ANDROID_ENTER_KEY
    // How a gamepad drives a pointer for touch-only apps: auto (Start+Select toggles it), gamepad (never), cursor (on).
    std::string android_controller = "auto";  // BIFROST_ANDROID_CONTROLLER
    // Guest sockets may reach only loopback; connect/send elsewhere fail with ENETUNREACH.
    bool android_offline = false;             // BIFROST_ANDROID_OFFLINE
    // ── Methods ──────────────────────────────────────────────────────
    // Build a Config from the built-in defaults.
    static Config defaults();
    // Load a TOML-ish config file. Unknown sections / keys are silently
    // ignored (so old configs work after new keys are added). Returns
    // true on success, false on parse error (with `err` filled in).
    //
    // `path` is "-" for stdin, or a filesystem path. Missing files are
    // NOT an error — they just leave the Config unchanged.
    bool load_from_file(const std::string& path, std::string& err);
    // Load a config from a string (same format as the file). load_from_file
    // reads the file and calls this.
    bool load_from_string(const std::string& text, std::string& err);
    // Apply env vars on top of the current config. BIFROST_FOO=1 sets
    // the corresponding bool to true (or, for inverted knobs like
    // BIFROST_NO_THREAD_JIT, sets jit_thread_jit to false).
    void apply_env();
    // Dump the config to `out` in the same TOML-ish format the parser
    // accepts. Useful for `bifrost-emu --print-config` and for tests.
    void dump(std::string& out) const;
    // Validate the config: clamp out-of-range values, fix inconsistent
    // combinations (e.g. fb_width = 0 → default). Returns the number of
    // fixes applied (0 = clean config).
    int validate();
};
// The JIT disk cache's limit for all applications: a whole number with MB, GB, MiB or GiB, thousands separated by commas or
// not. Bytes, or 0 for anything else and for a size out of range; `text` becomes the way it is saved ("68719 MB").
constexpr const char* kDiskCacheTotalDefault = "8 GiB";
// 1,073 MB: about what one application may use by default. Less would keep deleting and rebuilding a big game's code.
constexpr uint64_t kDiskCacheTotalLeast = 1073ull * 1000 * 1000, kDiskCacheTotalMost = 64ull << 30;
uint64_t parse_disk_cache_total(std::string& text);
// ── Path helpers ───────────────────────────────────────────────────────
// Search these locations (in order) for a config file. Returns the first
// match, or "" if none found.
//   1. $BIFROST_CONFIG (if set and non-empty)
//   2. ./bifrost.toml
//   3. $XDG_CONFIG_HOME/bifrost/config.toml (or ~/.config/bifrost/config.toml)
//   4. ~/.bifrost.toml
//   5. /etc/bifrost.toml
std::string find_config_file();
// Saves `key = value` (value as TOML text) in [section] of the user's own config file (~/.bifrost.toml if that is the one in
// use, else the XDG path), changing only that line; "" removes it. Returns the path written, or "" with err set.
std::string save_config_value(const std::string& section, const std::string& key, const std::string& value, std::string& err);
// The same edit on a config file's text.
std::string with_config_value(const std::string& text, const std::string& section, const std::string& key, const std::string& value);
} // namespace arm64emu
