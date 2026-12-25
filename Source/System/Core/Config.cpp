// Config.cpp — Config system implementation.
//
// Tiny TOML-subset parser (~200 LOC) + env-var bridge + validators.
// See Include/Bifrost/Config.hpp for the format spec.
#include "Bifrost/Config.hpp"
#include "Bifrost/Version.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <strings.h>
#include <unordered_map>
#include <vector>
namespace arm64emu {
// ── Helpers ────────────────────────────────────────────────────────────
static std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) a++;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
    return s.substr(a, b - a);
}
static std::string strip_comment(const std::string& s) {
    // Strip a trailing # comment, honoring that # inside a quoted string
    // is not a comment. (We don't currently allow # in unquoted values
    // without being a comment — same as TOML.)
    bool in_quote = false;
    char quote = 0;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (in_quote) {
            if (c == quote) in_quote = false;
            else if (c == '\\' && i + 1 < s.size()) i++;  // skip escaped char
        } else {
            if (c == '"' || c == '\'') { in_quote = true; quote = c; }
            else if (c == '#') return s.substr(0, i);
        }
    }
    return s;
}
static bool parse_bool(const std::string& v, bool& out) {
    std::string s = trim(v);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (s == "true" || s == "yes" || s == "on" || s == "1") { out = true; return true; }
    if (s == "false" || s == "no" || s == "off" || s == "0") { out = false; return true; }
    return false;
}
static bool parse_int(const std::string& v, int64_t& out) {
    std::string s = trim(v);
    if (s.empty()) return false;
    try {
        size_t pos = 0;
        int base = 10;
        if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            base = 16;
            pos = 2;
        }
        out = std::stoll(s.substr(pos), nullptr, base);
        return true;
    } catch (...) { return false; }
}
// (parse_float removed — no float config keys currently exist. If one is
// added later, reintroduce a std::stod-based parser here.)
// Strip surrounding quotes from a string value. Returns true if quotes
// were present and stripped; false (and leaves `v` unchanged) otherwise.
static bool unquote(std::string& v) {
    std::string s = trim(v);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\''))) {
        // Process common escape sequences for double-quoted strings.
        std::string inner = s.substr(1, s.size() - 2);
        if (s.front() == '"') {
            std::string out;
            out.reserve(inner.size());
            for (size_t i = 0; i < inner.size(); i++) {
                char c = inner[i];
                if (c == '\\' && i + 1 < inner.size()) {
                    char n = inner[++i];
                    switch (n) {
                        case 'n': out += '\n'; break;
                        case 't': out += '\t'; break;
                        case 'r': out += '\r'; break;
                        case '"': out += '"'; break;
                        case '\\': out += '\\'; break;
                        default:  out += '\\'; out += n; break;
                    }
                } else {
                    out += c;
                }
            }
            v = out;
        } else {
            // Single-quoted: literal, no escapes (TOML convention).
            v = inner;
        }
        return true;
    }
    return false;
}
// ── Config::defaults ───────────────────────────────────────────────────
Config Config::defaults() {
    Config c;
    // All fields already have their default values from the struct
    // definition. This method exists for explicitness and to give a
    // single point of truth if defaults change.
    return c;
}
// ── Config::load_from_string ───────────────────────────────────────────
// Parses a TOML-subset string and applies it to this Config. Unknown
// sections / keys are silently ignored (forward-compat). Malformed lines
// produce an error message in `err` and abort parsing.
bool Config::load_from_string(const std::string& text, std::string& err) {
    std::istringstream ss(text);
    std::string line;
    int lineno = 0;
    std::string section;
    auto set_field = [&](const std::string& key, const std::string& raw_val) -> bool {
        // [jit]
        if (section == "jit") {
            if (key == "enabled")     { bool v; if (!parse_bool(raw_val, v)) return false; jit_enabled = v; return true; }
            if (key == "threshold")   { int64_t v; if (!parse_int(raw_val, v)) return false; jit_threshold = static_cast<uint64_t>(v); return true; }
            if (key == "verify")      { bool v; if (!parse_bool(raw_val, v)) return false; jit_verify = v; return true; }
            if (key == "fwd")         { bool v; if (!parse_bool(raw_val, v)) return false; jit_fwd = v; return true; }
            if (key == "thread_jit")  { bool v; if (!parse_bool(raw_val, v)) return false; jit_thread_jit = v; return true; }
            if (key == "no_chain")    { bool v; if (!parse_bool(raw_val, v)) return false; jit_no_chain = v; return true; }
            if (key == "no_selfloop") { bool v; if (!parse_bool(raw_val, v)) return false; jit_no_selfloop = v; return true; }
            if (key == "no_wex")      { bool v; if (!parse_bool(raw_val, v)) return false; jit_no_wex = v; return true; }
            if (key == "no_fma3")     { bool v; if (!parse_bool(raw_val, v)) return false; jit_no_fma3 = v; return true; }
            if (key == "disk_cache")  {
                std::string v = raw_val; unquote(v);
                bool b;
                if (v == "verify") jit_disk_cache = v;
                else if (parse_bool(v, b)) jit_disk_cache = b ? "1" : "";
                else return false;
                return true;
            }
            if (key == "disk_cache_mb") {
                int64_t v; if (!parse_int(raw_val, v) || v < 1 || v > (1 << 20)) return false;
                jit_disk_cache_mb = static_cast<uint64_t>(v); return true;
            }
            if (key == "disk_cache_total") {
                std::string v = raw_val; unquote(v);
                if (!parse_disk_cache_total(v)) return false;
                jit_disk_cache_total = v; return true;
            }
        }
        // [fb]
        if (section == "fb") {
            if (key == "width")   { int64_t v; if (!parse_int(raw_val, v)) return false; fb_width = static_cast<uint32_t>(v); return true; }
            if (key == "height")  { int64_t v; if (!parse_int(raw_val, v)) return false; fb_height = static_cast<uint32_t>(v); return true; }
            if (key == "bpp")     { int64_t v; if (!parse_int(raw_val, v)) return false; fb_bpp = static_cast<uint8_t>(v); return true; }
            if (key == "dump")    { std::string v = raw_val; unquote(v); fb_dump_path = v; return true; }
        }
        // [audio]
        if (section == "audio") {
            if (key == "sample_rate") { int64_t v; if (!parse_int(raw_val, v)) return false; audio_sample_rate = static_cast<uint32_t>(v); return true; }
            if (key == "channels")    { int64_t v; if (!parse_int(raw_val, v)) return false; audio_channels = static_cast<uint8_t>(v); return true; }
            if (key == "sample_size") { int64_t v; if (!parse_int(raw_val, v)) return false; audio_sample_size = static_cast<uint8_t>(v); return true; }
            if (key == "dump")        { std::string v = raw_val; unquote(v); audio_dump_path = v; return true; }
        }
        // [paths]
        if (section == "paths") {
            if (key == "rootfs")   { std::string v = raw_val; unquote(v); rootfs_path = v; return true; }
            if (key == "profile")  { std::string v = raw_val; unquote(v); rootfs_profile = v; return true; }
            if (key == "cwd")      { std::string v = raw_val; unquote(v); guest_cwd = v; return true; }
        }
        // [signal]
        if (section == "signal") {
            if (key == "forward_host")  { bool v; if (!parse_bool(raw_val, v)) return false; forward_host_signals = v; return true; }
        }
        // [perf]
        if (section == "perf") {
            if (key == "stats_interval") { int64_t v; if (!parse_int(raw_val, v)) return false; perf_stats_interval = static_cast<uint64_t>(v); return true; }
        }
        // [log]
        if (section == "log") {
            if (key == "verbose")      { bool v; if (!parse_bool(raw_val, v)) return false; log_verbose = v; return true; }
            if (key == "trace")        { bool v; if (!parse_bool(raw_val, v)) return false; log_trace = v; return true; }
            if (key == "brk_verbose")  { bool v; if (!parse_bool(raw_val, v)) return false; log_brk_verbose = v; return true; }
        }
        // [android]
        if (section == "android") {
            if (key == "back_key") { std::string v = raw_val; unquote(v); android_back_key = v; return true; }
            if (key == "enter_key") { std::string v = raw_val; unquote(v); android_enter_key = v; return true; }
            if (key == "controller") { std::string v = raw_val; unquote(v); android_controller = v; return true; }
            if (key == "offline")  { bool v; if (!parse_bool(raw_val, v)) return false; android_offline = v; return true; }
        }
        // Unknown section / key — silently ignored for forward compat.
        return true;
    };
    while (std::getline(ss, line)) {
        lineno++;
        std::string l = strip_comment(line);
        l = trim(l);
        if (l.empty()) continue;
        // Section header.
        if (l.front() == '[') {
            if (l.back() != ']') {
                err = "line " + std::to_string(lineno) + ": missing ']' in section header";
                return false;
            }
            section = trim(l.substr(1, l.size() - 2));
            continue;
        }
        // key = value
        size_t eq = l.find('=');
        if (eq == std::string::npos) {
            err = "line " + std::to_string(lineno) + ": missing '=' in key=value";
            return false;
        }
        std::string key = trim(l.substr(0, eq));
        std::string val = trim(l.substr(eq + 1));
        if (key.empty()) {
            err = "line " + std::to_string(lineno) + ": empty key";
            return false;
        }
        if (!set_field(key, val)) {
            err = "line " + std::to_string(lineno) + ": invalid value for '" + key + "' in [" + section + "]";
            return false;
        }
    }
    return true;
}
// ── Config::load_from_file ─────────────────────────────────────────────
bool Config::load_from_file(const std::string& path, std::string& err) {
    if (path.empty()) return true;
    if (path == "-") {
        std::stringstream ss;
        ss << std::cin.rdbuf();
        return load_from_string(ss.str(), err);
    }
    std::ifstream f(path);
    if (!f) {
        // Missing file is not an error — it just means no config.
        return true;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    return load_from_string(ss.str(), err);
}
// ── Config::apply_env ──────────────────────────────────────────────────
// Apply BIFROST_* env vars on top of the config. Env vars always win
// over the config file (precedence rule). Inverted knobs (e.g.
// BIFROST_NO_THREAD_JIT) flip the corresponding positive field.
void Config::apply_env() {
    auto env_bool = [](const char* name, bool& out) {
        if (const char* v = getenv(name)) {
            bool b;
            if (parse_bool(v, b)) out = b;
        }
    };
    auto env_str = [](const char* name, std::string& out) {
        if (const char* v = getenv(name)) out = v;
    };
    // [jit]
    // BIFROST_NO_JIT is an INVERTED knob: BIFROST_NO_JIT=1 means
    // jit_enabled=false, BIFROST_NO_JIT=0 means jit_enabled=true. We must
    // NOT pass it through env_bool() directly because that would set
    // jit_enabled to the parsed bool (inverted meaning). Handle it
    // explicitly here.
    if (const char* v = getenv("BIFROST_NO_JIT")) {
        bool b;
        if (parse_bool(v, b)) jit_enabled = !b;
    }
    env_bool("BIFROST_JIT_VERIFY",     jit_verify);
    // FWD is on by default; BIFROST_NO_FWD=1 opts out. Legacy
    // BIFROST_ENABLE_FWD=1 is accepted and also means on.
    if (const char* v = getenv("BIFROST_NO_FWD")) {
        bool b;
        if (parse_bool(v, b)) jit_fwd = !b;
    } else {
        env_bool("BIFROST_ENABLE_FWD", jit_fwd);
    }
    // BIFROST_NO_THREAD_JIT inverts jit_thread_jit
    if (const char* v = getenv("BIFROST_NO_THREAD_JIT")) {
        bool b;
        if (parse_bool(v, b)) jit_thread_jit = !b;
    }
    env_bool("BIFROST_NO_CHAIN",       jit_no_chain);
    env_bool("BIFROST_NO_SELFLOOP",    jit_no_selfloop);
    env_bool("BIFROST_NO_WEX",         jit_no_wex);
    env_bool("BIFROST_NO_FMA3",        jit_no_fma3);
    env_str ("BIFROST_JIT_DISK_CACHE", jit_disk_cache);
    if (const char* v = getenv("BIFROST_JIT_THRESHOLD")) {
        int64_t n;
        if (parse_int(v, n) && n >= 0) jit_threshold = static_cast<uint64_t>(n);
    }
    // [paths]
    env_str ("BIFROST_ROOT",           rootfs_path);
    env_str ("BIFROST_ROOTFS_PROFILE", rootfs_profile);
    // [log]
    env_bool("BIFROST_VERBOSE",        log_verbose);
    env_bool("BIFROST_TRACE",          log_trace);
    // [android]
    env_str ("BIFROST_ANDROID_BACK_KEY", android_back_key);
    env_str ("BIFROST_ANDROID_ENTER_KEY", android_enter_key);
    env_str ("BIFROST_ANDROID_CONTROLLER", android_controller);
    env_bool("BIFROST_ANDROID_OFFLINE", android_offline);
}
// ── Config::dump ───────────────────────────────────────────────────────
void Config::dump(std::string& out) const {
    std::ostringstream ss;
    ss << "# bifrost-emu config (" << VERSION << ")\n\n";
    ss << "[jit]\n";
    ss << "enabled     = " << (jit_enabled     ? "true" : "false") << "\n";
    ss << "threshold   = " << jit_threshold    << "\n";
    ss << "verify      = " << (jit_verify      ? "true" : "false") << "\n";
    ss << "fwd         = " << (jit_fwd         ? "true" : "false") << "\n";
    ss << "thread_jit  = " << (jit_thread_jit  ? "true" : "false") << "\n";
    ss << "no_chain    = " << (jit_no_chain    ? "true" : "false") << "\n";
    ss << "no_selfloop = " << (jit_no_selfloop ? "true" : "false") << "\n";
    ss << "no_wex      = " << (jit_no_wex      ? "true" : "false") << "\n";
    ss << "no_fma3     = " << (jit_no_fma3     ? "true" : "false") << "\n";
    ss << "disk_cache  = " << (jit_disk_cache == "verify" ? "\"verify\"" : jit_disk_cache.empty() ? "false" : "true") << "\n";
    if (jit_disk_cache_mb) ss << "disk_cache_mb = " << jit_disk_cache_mb << "\n";
    ss << "disk_cache_total = \"" << (jit_disk_cache_total.empty() ? kDiskCacheTotalDefault : jit_disk_cache_total) << "\"\n";
    ss << "\n";
    ss << "[fb]\n";
    ss << "width  = " << fb_width  << "\n";
    ss << "height = " << fb_height << "\n";
    ss << "bpp    = " << static_cast<int>(fb_bpp) << "\n";
    ss << "dump   = \"" << fb_dump_path << "\"\n";
    ss << "\n";
    ss << "[audio]\n";
    ss << "sample_rate = " << audio_sample_rate << "\n";
    ss << "channels    = " << static_cast<int>(audio_channels) << "\n";
    ss << "sample_size = " << static_cast<int>(audio_sample_size) << "\n";
    ss << "dump        = \"" << audio_dump_path << "\"\n";
    ss << "\n";
    ss << "[paths]\n";
    ss << "rootfs = \"" << rootfs_path << "\"\n";
    ss << "profile = \"" << rootfs_profile << "\"\n";
    ss << "cwd    = \"" << guest_cwd   << "\"\n";
    ss << "\n";
    ss << "[signal]\n";
    ss << "forward_host    = " << (forward_host_signals ? "true" : "false") << "\n";
    ss << "\n";
    ss << "[perf]\n";
    ss << "stats_interval = " << perf_stats_interval << "\n";
    ss << "\n";
    ss << "[log]\n";
    ss << "verbose     = " << (log_verbose     ? "true" : "false") << "\n";
    ss << "trace       = " << (log_trace       ? "true" : "false") << "\n";
    ss << "brk_verbose = " << (log_brk_verbose ? "true" : "false") << "\n";
    ss << "\n";
    ss << "[android]\n";
    ss << "back_key = \"" << android_back_key << "\"\n";
    ss << "enter_key = \"" << android_enter_key << "\"\n";
    ss << "controller = \"" << android_controller << "\"\n";
    ss << "offline  = " << (android_offline ? "true" : "false") << "\n";
    ss << "\n";
    out = ss.str();
}
// ── Config::validate ───────────────────────────────────────────────────
// Clamp out-of-range values and fix inconsistent combinations. Returns
// the number of fixes applied (0 = clean config).
int Config::validate() {
    int fixes = 0;
    // FB sanity: at least 1x1, at most 8K x 8K (avoids OOM on bogus
    // configs). bpp must be 16, 24, or 32.
    if (fb_width == 0)        { fb_width = 1280; fixes++; }
    if (fb_height == 0)       { fb_height = 720;  fixes++; }
    if (fb_width  > 8192)     { fb_width  = 8192; fixes++; }
    if (fb_height > 8192)     { fb_height = 8192; fixes++; }
    if (fb_bpp != 16 && fb_bpp != 24 && fb_bpp != 32) { fb_bpp = 32; fixes++; }
    // Audio sanity.
    if (audio_sample_rate == 0)              { audio_sample_rate = 44100; fixes++; }
    if (audio_sample_rate > 384000)          { audio_sample_rate = 384000; fixes++; }
    if (audio_channels == 0 || audio_channels > 8) { audio_channels = 2; fixes++; }
    if (audio_sample_size != 1 && audio_sample_size != 2 && audio_sample_size != 3 && audio_sample_size != 4) {
        audio_sample_size = 2; fixes++;
    }
    // JIT threshold is uint64; huge values effectively mean "never JIT"
    // which is fine. Negative thresholds (which can't happen because
    // the field is unsigned) would also be fine.
    // guest_cwd must be absolute.
    if (!guest_cwd.empty() && guest_cwd[0] != '/') {
        guest_cwd = "/" + guest_cwd;
        fixes++;
    }
    return fixes;
}
// ── find_config_file ───────────────────────────────────────────────────
std::string find_config_file() {
    // 1. $BIFROST_CONFIG
    if (const char* p = getenv("BIFROST_CONFIG")) {
        if (*p) {
            std::ifstream f(p);
            if (f) return p;
        }
    }
    // 2. ./bifrost.toml
    {
        std::ifstream f("bifrost.toml");
        if (f) return "bifrost.toml";
    }
    // 3. $XDG_CONFIG_HOME/bifrost/config.toml or ~/.config/bifrost/config.toml
    {
        std::string path;
        if (const char* xdg = getenv("XDG_CONFIG_HOME")) {
            if (*xdg) path = std::string(xdg) + "/bifrost/config.toml";
        }
        if (path.empty()) {
            if (const char* home = getenv("HOME")) {
                if (*home) path = std::string(home) + "/.config/bifrost/config.toml";
            }
        }
        if (!path.empty()) {
            std::ifstream f(path);
            if (f) return path;
        }
    }
    // 4. ~/.bifrost.toml
    {
        if (const char* home = getenv("HOME")) {
            if (*home) {
                std::string path = std::string(home) + "/.bifrost.toml";
                std::ifstream f(path);
                if (f) return path;
            }
        }
    }
    // 5. /etc/bifrost.toml
    {
        std::ifstream f("/etc/bifrost.toml");
        if (f) return "/etc/bifrost.toml";
    }
    return "";
}
uint64_t parse_disk_cache_total(std::string& text) {
    std::string digits, unit;
    for (const char c : text) {
        if (c == ' ' || (c == ',' && unit.empty() && !digits.empty())) continue;
        if (c >= '0' && c <= '9' && unit.empty()) digits += c;
        else unit += c;
    }
    static constexpr struct { const char* name; uint64_t bytes; } kUnits[] = {
        {"MB", 1000ull * 1000}, {"GB", 1000ull * 1000 * 1000}, {"MiB", 1ull << 20}, {"GiB", 1ull << 30}};
    if (digits.empty() || digits.size() > 6) return 0;
    for (const auto& known : kUnits) {
        if (strcasecmp(unit.c_str(), known.name) != 0) continue;
        const uint64_t number = std::stoul(digits), bytes = number * known.bytes;
        if (bytes < kDiskCacheTotalLeast || bytes > kDiskCacheTotalMost) return 0;
        text = std::to_string(number) + " " + known.name;
        return bytes;
    }
    return 0;
}

std::string with_config_value(const std::string& text, const std::string& section_name, const std::string& key, const std::string& value) {
    const std::string header = "[" + section_name + "]", line = key + " = " + value;
    const auto trimmed = [](const std::string& item) {
        const size_t first = item.find_first_not_of(" \t\r");
        return first == std::string::npos ? std::string() : item.substr(first);
    };
    std::vector<std::string> lines;
    std::istringstream stream(text);
    for (std::string item; std::getline(stream, item);) lines.push_back(item);
    size_t section = lines.size();
    for (size_t i = 0; i < lines.size(); ++i)
        if (trimmed(lines[i]).rfind(header, 0) == 0) { section = i; break; }
    if (section == lines.size()) {
        if (value.empty()) return text;
        if (!lines.empty() && !trimmed(lines.back()).empty()) lines.push_back("");
        lines.push_back(header);
        lines.push_back(line);
    } else {
        size_t found = 0;
        for (size_t i = section + 1; i < lines.size() && trimmed(lines[i]).rfind('[', 0) != 0; ++i) {
            const std::string body = trimmed(lines[i]);
            if (body.rfind(key, 0) == 0 && trimmed(body.substr(key.size())).rfind('=', 0) == 0) { found = i; break; }
        }
        if (found && value.empty()) lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(found));
        else if (found) lines[found] = line;
        else if (!value.empty()) lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(section) + 1, line);
    }
    std::string out;
    for (const auto& item : lines) out += item + "\n";
    return out;
}

std::string save_config_value(const std::string& section, const std::string& key, const std::string& value, std::string& err) {
    namespace fs = std::filesystem;
    const char* home = getenv("HOME");
    const char* xdg = getenv("XDG_CONFIG_HOME");
    const std::string dotfile = home && *home ? std::string(home) + "/.bifrost.toml" : "";
    const std::string xdg_path = xdg && *xdg ? std::string(xdg) + "/bifrost/config.toml"
                               : home && *home ? std::string(home) + "/.config/bifrost/config.toml" : "";
    std::error_code ec;
    // A user config in the XDG place is read before ~/.bifrost.toml, so the dotfile is only the one in use without it.
    std::string path = !dotfile.empty() && fs::exists(dotfile, ec) && !fs::exists(xdg_path, ec) ? dotfile : xdg_path;
    if (path.empty()) { err = "neither HOME nor XDG_CONFIG_HOME is set"; return {}; }
    // A symlink (a managed dotfile) stays one: the rename below replaces its target.
    if (fs::is_symlink(path, ec)) {
        const fs::path target = fs::canonical(path, ec);
        if (ec) { err = "cannot follow " + path + ": " + ec.message(); return {}; }
        path = target.string();
    }
    std::string text;
    {
        std::ifstream in(path);
        if (in) { std::stringstream buffer; buffer << in.rdbuf(); text = buffer.str(); }
    }
    fs::create_directories(fs::path(path).parent_path(), ec);
    if (ec) { err = "cannot create " + fs::path(path).parent_path().string() + ": " + ec.message(); return {}; }
    const std::string temporary = path + ".tmp";
    {
        std::ofstream out(temporary, std::ios::trunc);
        out << with_config_value(text, section, key, value);
        if (!out.flush()) { err = "cannot write " + temporary; fs::remove(temporary, ec); return {}; }
    }
    fs::rename(temporary, path, ec);
    if (ec) { err = "cannot replace " + path + ": " + ec.message(); fs::remove(temporary, ec); return {}; }
    return path;
}

} // namespace arm64emu
