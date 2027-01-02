"""Per-app settings saved beside the app and applied to every launch, from the CLI or the library."""
import json
import os
import re

SETTINGS = "launcher-settings.json"
# The size the app's window had when it last closed, kept beside the settings (the emulator's backend reads and writes it
# through BIFROST_ANDROID_WINDOW_STATE; see Source/System/Android/Window/RememberedSize.hpp).
WINDOW_STATE = "launcher-window.txt"
# Names accepted by the emulator's [android] back_key / BIFROST_ANDROID_BACK_KEY.
BACK_KEYS = (("escape", "Esc"), ("backspace", "Backspace"), ("delete", "Delete"),
             ("f1", "F1"), ("f2", "F2"), ("f12", "F12"), ("none", "No back key"))
# Names accepted by [android] enter_key / BIFROST_ANDROID_ENTER_KEY: what Enter sends outside a text field, for games
# that draw their own cursor.
ENTER_KEYS = (("enter", "Enter"), ("dpad_center", "D-pad centre"), ("button_a", "Gamepad A"))
# What the mouse wheel does (BIFROST_ANDROID_WHEEL). Ctrl does the other one of scroll and zoom.
WHEELS = (("auto", "Scrolls in apps, zooms in games"), ("scroll", "Scrolls"), ("zoom", "Zooms"), ("drag", "Drags one finger"))
# Reuse of JIT translations across launches (BIFROST_JIT_DISK_CACHE); default follows [jit] disk_cache.
JIT_DISK_CACHES = (("default", "Default (off)"), ("on", "On"), ("off", "Off"),
                   ("verify", "Verify against fresh compiles (slow)"))
JIT_DISK_CACHE_VALUES = {"on": "1", "off": "0", "verify": "verify"}
# On-disk budget per app in MB (BIFROST_JIT_DISK_CACHE_MB); default follows [jit] disk_cache_mb, normally 1024.
JIT_DISK_CACHE_SIZES = (("default", "Default (1 GB)"), ("128", "128 MB"), ("256", "256 MB"), ("512", "512 MB"),
                        ("1024", "1 GB"), ("2048", "2 GB"), ("4096", "4 GB"))
# The cache's limit for all apps together: what the library offers, and the default. The emulator keeps the chosen one
# in its config file (--jit-disk-cache-limit), because every process that opens the cache applies it.
DISK_CACHE_LIMITS, DISK_CACHE_LIMIT = ("2 GiB", "4 GiB", "8 GiB", "16 GiB", "32 GiB", "64 GiB"), "8 GiB"
# Carry (BIFROST_CARRY, on unless it is 0): the JIT keeps guest registers in host registers across forward branches and block edges.
JIT_CARRIES = (("default", "Default (on)"), ("on", "On"), ("off", "Off"))
JIT_CARRY_VALUES = {"on": "1", "off": "0"}
# Regions (BIFROST_REGIONS, experimental, off unless it is set): the JIT translates a hot path through several calls as one piece.
JIT_REGIONS = (("default", "Default (off)"), ("on", "On (experimental)"), ("off", "Off"))
JIT_REGION_VALUES = {"on": "1", "off": "0"}
# Quick start (BIFROST_QUICK_START, on unless it is 0): new code gets a simple translation first, and Carry once it runs often.
JIT_QUICK_STARTS = (("default", "Default (on)"), ("on", "On"), ("off", "Off"))
JIT_QUICK_START_VALUES = {"on": "1", "off": "0"}
# What a gamepad does for an app that only takes touch: auto (the default) leaves the pad a pad and lets Start and Select
# together turn on a touch cursor (BIFROST_ANDROID_CONTROLLER), gamepad never has a cursor and leaves Start and Select to the
# game, cursor has the cursor on from the start.
CONTROLLERS = (("auto", "Auto: Start+Select for a touch cursor (default)"), ("gamepad", "Gamepad only"),
               ("cursor", "Touch cursor always on"))
# How the app's window follows the host window. resizable (the default; BIFROST_ANDROID_WINDOW_MODE unset or resizable) lets
# the host window resize the app's display, for an app that adapts to it; keep gives the app a fixed panel of the shape it
# opened at, scaled to the host window and pillarboxed (what Android does for resizeableActivity=false), for a game that
# draws wrongly in a window of another shape.
WINDOW_MODES = (("resizable", "Resizable (default)"), ("keep", "Keep the app's shape"))
# The size the app draws its display at (BIFROST_ANDROID_RESOLUTION): the short side in pixels, so 1080 is 1080x1920 or
# 1920x1080. The host window scales that panel to its own size. The default follows the window, which is how the app
# draws at the size it started with when the window grows later (an app such as a Unity game keeps its first size).
RESOLUTIONS = (("window", "Follow the window (default)"), ("720", "720p"), ("1080", "1080p"), ("1440", "1440p"),
               ("2160", "2160p (4K)"))
# What a rotation does to the window of a fixed-size app (resizeableActivity=false, Window: keep, or a Resolution). keep (the
# default) leaves the window alone and turns the app's panel inside it; reshape gives the window the panel's new shape each
# time (BIFROST_ANDROID_ROTATION=reshape), which can reach past the screen: a Wayland client cannot place its window.
ROTATIONS = (("keep", "Keep the window (default)"), ("reshape", "Reshape the window"))
# How often the app's display refreshes. display (the default) follows the host display the window opens on, up to 240 Hz,
# and 60 Hz when its rate is unknown; 60 fixes it at 60 Hz (BIFROST_ANDROID_REFRESH=60), for a game that runs too fast or
# unevenly at a higher rate.
FRAME_RATES = (("display", "Match the display (default)"), ("60", "60 Hz"))
# auto follows the host's default route; offline blocks all non-loopback IP traffic (BIFROST_ANDROID_OFFLINE=1) and
# reports no network to Android.
NETWORKS = ("auto", "offline")
# Whether the app may post notifications (BIFROST_ANDROID_NOTIFICATIONS). ask (the default) keeps the permission denied
# until the app requests it, then asks in the app's own window; allow and block answer for the app. The answer given in
# that question is saved here as allow or block.
NOTIFICATIONS = (("ask", "Ask when the app requests them (default)"), ("allow", "Allow"), ("block", "Block"))
# Which graphics interfaces the app finds. auto (the default) offers Vulkan and OpenGL ES, and the app chooses. opengl leaves
# out the name of the Vulkan driver (ro.hardware.vulkan), so Android's loader reports no graphics card, as on a phone
# without Vulkan: an app that supports both draws with OpenGL ES, and one made only for Vulkan does not start.
GRAPHICS_APIS = (("auto", "Let the app choose (default)"), ("opengl", "OpenGL only"))
# Which card of a PC with two the app draws on (BIFROST_GRAPHICS_CARD, emulator --graphics-card). auto (the default) leaves it to
# the app and the drivers. The app sees the chosen card alone; on a PC without that kind nothing changes. Only the user sets
# it: compatibility.json knows nothing of the PC.
GRAPHICS_CARDS = (("auto", "Automatic (default)"), ("dedicated", "Dedicated"), ("integrated", "Integrated"))
# Layout of the stats when window_stats is on (emulator --window-stats-mode): the window title, the in-window
# overlay, or both.
STATS_MODES = (("minimal", "Minimal: window title only"), ("normal", "Normal: title and overlay"),
               ("overlay", "Overlay only"))
STATS_MODE_NUMBERS = {"1": "minimal", "2": "normal", "3": "overlay"}
# The phone an app is told it runs on, for a game that turns on higher resolution or quality only for phones it knows. own
# (the default) is Bifrost's own device. A phone here sets its product and chip names and, for Vulkan and OpenGL, its
# graphics chip's name; what the user saved as property.* or gpu_name wins. Not the build fingerprint: that stays the
# image's, and nothing here vouches for a real phone. Only the user sets it: compatibility.json cannot.
PHONES = (("own", "Bifrost's own (default)"), ("s24-ultra", "Galaxy S24 Ultra (Snapdragon 8 Gen 3)"))
# From the international model's build.prop files (samsung/e3qxxx/e3q) and a unit's getprop; the graphics chip's name as
# Geekbench's Vulkan results from that model give it.
PHONE_DEVICES = {
    "s24-ultra": ({"ro.product.brand": "samsung", "ro.product.manufacturer": "samsung", "ro.product.model": "SM-S928B",
                   "ro.product.device": "e3q", "ro.product.name": "e3qxxx",
                   "ro.soc.manufacturer": "QTI", "ro.soc.model": "SM8650"}, "Adreno (TM) 750"),
}
# What an app reads when none of that is set. Keep in step with kIdentity in Source/System/Android/Properties/Properties.cpp.
OWN_DEVICE = {"ro.product.brand": "Bifrost", "ro.product.manufacturer": "Bifrost", "ro.product.model": "Bifrost Emulator",
              "ro.product.device": "bifrost", "ro.product.name": "bifrost"}
CHOICES = {"bionic_time": ("stock", "inverse-v1"),
           "window_stats_mode": tuple(name for name, _ in STATS_MODES),
           "back_key": tuple(name for name, _ in BACK_KEYS),
           "enter_key": tuple(name for name, _ in ENTER_KEYS),
           "wheel": tuple(name for name, _ in WHEELS),
           "jit_disk_cache": tuple(name for name, _ in JIT_DISK_CACHES),
           "jit_disk_cache_mb": tuple(name for name, _ in JIT_DISK_CACHE_SIZES),
           "jit_carry": tuple(name for name, _ in JIT_CARRIES), "jit_regions": tuple(name for name, _ in JIT_REGIONS),
           "jit_quick_start": tuple(name for name, _ in JIT_QUICK_STARTS), "network": NETWORKS,
           "window_mode": tuple(name for name, _ in WINDOW_MODES),
           "resolution": tuple(name for name, _ in RESOLUTIONS),
           "rotation": tuple(name for name, _ in ROTATIONS),
           "frame_rate": tuple(name for name, _ in FRAME_RATES),
           "controller": tuple(name for name, _ in CONTROLLERS),
           "notifications": tuple(name for name, _ in NOTIFICATIONS),
           "graphics_api": tuple(name for name, _ in GRAPHICS_APIS),
           "graphics_card": tuple(name for name, _ in GRAPHICS_CARDS),
           "phone": tuple(name for name, _ in PHONES)}
KEYS = ("window_stats", "window_stats_mode", "back_key", "enter_key", "wheel", "jit_disk_cache", "jit_disk_cache_mb", "jit_carry", "jit_regions",
        "jit_quick_start", "network", "window_mode", "resolution", "rotation", "controller", "frame_rate", "graphics_card", "graphics_api", "amd_etc2", "phone", "gpu_name", "clipboard",
        "run_in_background", "notifications", "menu_entry", "google_account", "bionic_time")
# Settings that are on or off. amd_etc2 is on by default: Bifrost decodes the ETC2 and ASTC textures of OpenGL ES apps that an AMD GPU
# can't read and leaves AMD out of the renderer name, and offers ETC2 to Vulkan apps on any GPU without it (off
# sets BIFROST_ANDROID_AMD_ETC2=0). clipboard is on by default: text and
# pictures copied in the app or on the desktop are shared while the app's window has focus (off sets
# BIFROST_ANDROID_CLIPBOARD=0). run_in_background is off by default: a minimised or fully covered window pauses the app; on
# (BIFROST_ANDROID_RUN_IN_BACKGROUND=1) keeps it running. google_account lets the app use the device's Google
# sign-in (android_google); unset, only an app that already holds the account does.
SWITCHES = ("amd_etc2", "window_stats", "menu_entry", "clipboard", "run_in_background", "google_account")
# The graphics card name the app sees (BIFROST_GPU_NAME), for a game that picks its quality by a list of phone chips. Any
# text; the library offers these. Unset, the app sees the real card. Only the user sets it: compatibility.json cannot.
GPU_NAMES = ("Adreno (TM) 750",)
GPU_NAME_BYTES = 255   # VkPhysicalDeviceProperties.deviceName without its terminator
BOOLEANS = {"on": True, "true": True, "yes": True, "1": True, "off": False, "false": False, "no": False, "0": False}
PROPERTY_PREFIX = "property."
# What the library's gamepad page offers by name when a device property is added; any other name can be typed.
DEVICE_PROPERTIES = (("ro.product.model", "Model"), ("ro.product.brand", "Brand"), ("ro.product.manufacturer", "Manufacturer"),
                     ("ro.product.device", "Device"), ("ro.product.name", "Product name"),
                     ("ro.soc.manufacturer", "Chip maker"), ("ro.soc.model", "Chip"))


def property_name(key):
    if not isinstance(key, str) or not key.startswith(PROPERTY_PREFIX):
        return None
    name = key[len(PROPERTY_PREFIX):]
    return name if re.fullmatch(r"[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*", name) else None


def known(key):
    return key in KEYS or property_name(key) is not None


def setting_key(key):
    if not known(key):
        raise ValueError(f"Unknown setting {key!r}; settings: {', '.join(KEYS)}, property.NAME")
    return key


def plain_text(value, limit):
    return (isinstance(value, str) and len(value.encode("utf-8", errors="replace")) <= limit
            and value == value.strip() and all(c.isprintable() for c in value))


def valid(key, value):
    if property_name(key):
        return plain_text(value, 91)
    if key == "gpu_name":
        return plain_text(value, GPU_NAME_BYTES) and value != ""
    if key in SWITCHES:
        return type(value) is bool
    return key in CHOICES and isinstance(value, str) and value in CHOICES[key]


def load(app):
    """Saved settings; unknown keys and malformed values fall back to defaults."""
    try:
        saved = json.loads((app / SETTINGS).read_text())
    except (OSError, ValueError):
        return {}
    if not isinstance(saved, dict):
        return {}
    return {key: value for key, value in saved.items() if valid(key, value)}


def valid_default(key, value):
    """Whether compatibility.json may start an app with this setting."""
    return key in KEYS and key not in ("gpu_name", "graphics_card", "phone") and valid(key, value)


def app_defaults(package, data=None):
    """What a known app starts with: the `settings` of its compatibility.json entry, below anything the user saved."""
    try:
        import android_compat
        entry = android_compat.entry(data or android_compat.load(), package).get("settings", {})
    except (OSError, ValueError, KeyError):
        return {}
    if not isinstance(entry, dict):
        return {}
    return {key: value for key, value in entry.items() if valid_default(key, value)}


def effective(app):
    """Saved settings over the app's built-in defaults (the app directory is named by its package)."""
    return {**app_defaults(app.name), **load(app)}


def save(app, settings):
    from android_sessions import publish
    publish(app / SETTINGS, settings)


def parse(key, text):
    """The value a user typed for `key`; ValueError names the accepted ones."""
    setting_key(key)
    if property_name(key):
        if not valid(key, text):
            raise ValueError("Property values must be trimmed text without control characters, at most 91 UTF-8 bytes")
        return text
    if key == "gpu_name":
        if not valid(key, text):
            raise ValueError(f"gpu_name must be trimmed text without control characters, 1 to {GPU_NAME_BYTES} UTF-8 bytes; --reset shows the real card")
        return text
    if key in SWITCHES:
        if text.lower() not in BOOLEANS:
            raise ValueError(f"{key} must be on or off")
        return BOOLEANS[text.lower()]
    if key == "window_stats_mode":
        text = STATS_MODE_NUMBERS.get(text, text)
    if text not in CHOICES[key]:
        raise ValueError(f"{key} must be one of: {', '.join(CHOICES[key])}")
    return text


def properties(settings):
    """The device properties the user saved."""
    return {property_name(key): value for key, value in settings.items()
            if property_name(key) and valid(key, value)}


def phone_device(settings):
    """The chosen phone's (properties, graphics chip name); nothing for Bifrost's own."""
    return PHONE_DEVICES.get(settings.get("phone"), ({}, None))


def device_properties(settings):
    """Every property a launch sets for the app's device: the chosen phone's, under the ones the user saved."""
    return {**phone_device(settings)[0], **properties(settings)}


def device_settings(settings):
    """The settings that decide which device the app sees. A launch keeps them in its session record for `device_facts`."""
    return {key: value for key, value in settings.items() if key in ("phone", "gpu_name") or property_name(key)}


def device_facts(settings):
    """The report's lines on the device an app was told it runs on: what it was spoofed as, and the names the app read."""
    chosen, saved = settings.get("phone", "own"), properties(settings)
    card = settings.get("gpu_name") or phone_device(settings)[1]
    named = {key for key, _ in DEVICE_PROPERTIES}
    # Any other property only by name: its value can be a serial number.
    others = sorted(set(saved) - named)
    custom = settings.get("gpu_name") or set(saved) - {"ro.kernel.qemu"}
    if chosen in PHONE_DEVICES: spoofed = dict(PHONES)[chosen] + (", with changes of your own" if custom else "")
    else: spoofed = "a device of your own" if custom else "nothing, it's Bifrost's own device"
    seen = {**OWN_DEVICE, **device_properties(settings)}
    names = [f"{title.lower()} {seen[key]}" for key, title in DEVICE_PROPERTIES if seen.get(key)]
    names.append(f"graphics card {card}" if card else "graphics card under its real name")
    if others: names.append("also changed: " + " ".join(others))
    return [("Spoofed as", spoofed), ("Device the app saw", ", ".join(names))]


def vulkan_driver(settings):
    """ro.hardware.vulkan for a managed app: the driver module Android's Vulkan loader opens, or none."""
    return "" if settings.get("graphics_api") == "opengl" else "bifrost"


def install_properties(root, overrides):
    """Apply saved values to a fresh generated root, preserving its media defaults."""
    if not overrides:
        return
    path = root / "debug_ramdisk/adb_debug.prop"
    lines = path.read_text().splitlines() if path.exists() else []
    retained = [line for line in lines if line.split("=", 1)[0].strip() not in overrides]
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(retained + [f"{key}={value}" for key, value in sorted(overrides.items())]) + "\n")


def launch_changes(settings):
    """Emulator flags and environment that a launch adds for these settings; defaults add nothing."""
    flags = []
    if "window_stats" in settings:
        flags.append("--window-stats" if settings["window_stats"] else "--no-window-stats")
        if settings["window_stats"] and "window_stats_mode" in settings:
            flags.append("--window-stats-mode=" + settings["window_stats_mode"])
    env = {}
    if "back_key" in settings:
        env["BIFROST_ANDROID_BACK_KEY"] = settings["back_key"]
    if "enter_key" in settings:
        env["BIFROST_ANDROID_ENTER_KEY"] = settings["enter_key"]
    if settings.get("wheel", "auto") != "auto":
        env["BIFROST_ANDROID_WHEEL"] = settings["wheel"]
    if settings.get("jit_disk_cache") in JIT_DISK_CACHE_VALUES:
        env["BIFROST_JIT_DISK_CACHE"] = JIT_DISK_CACHE_VALUES[settings["jit_disk_cache"]]
    if settings.get("jit_disk_cache_mb", "default") != "default":
        env["BIFROST_JIT_DISK_CACHE_MB"] = settings["jit_disk_cache_mb"]
    if settings.get("jit_carry") in JIT_CARRY_VALUES:
        env["BIFROST_CARRY"] = JIT_CARRY_VALUES[settings["jit_carry"]]
    if settings.get("jit_regions") in JIT_REGION_VALUES:
        env["BIFROST_REGIONS"] = JIT_REGION_VALUES[settings["jit_regions"]]
    if settings.get("jit_quick_start") in JIT_QUICK_START_VALUES:
        env["BIFROST_QUICK_START"] = JIT_QUICK_START_VALUES[settings["jit_quick_start"]]
    if settings.get("network") == "offline":
        env["BIFROST_ANDROID_OFFLINE"] = "1"
    if "window_mode" in settings:
        env["BIFROST_ANDROID_WINDOW_MODE"] = settings["window_mode"]
    if settings.get("resolution", "window") != "window":
        env["BIFROST_ANDROID_RESOLUTION"] = settings["resolution"]
    if settings.get("rotation", "keep") != "keep":
        env["BIFROST_ANDROID_ROTATION"] = settings["rotation"]
    if "controller" in settings:
        env["BIFROST_ANDROID_CONTROLLER"] = settings["controller"]
    if settings.get("frame_rate", "display") != "display":
        env["BIFROST_ANDROID_REFRESH"] = settings["frame_rate"]
    if settings.get("graphics_card", "auto") != "auto":
        env["BIFROST_GRAPHICS_CARD"] = settings["graphics_card"]
    if settings.get("amd_etc2") is False:
        env["BIFROST_ANDROID_AMD_ETC2"] = "0"
    card = settings.get("gpu_name") or phone_device(settings)[1]
    if card:
        env["BIFROST_GPU_NAME"] = card
    if settings.get("clipboard") is False:
        env["BIFROST_ANDROID_CLIPBOARD"] = "0"
    if settings.get("run_in_background"):
        env["BIFROST_ANDROID_RUN_IN_BACKGROUND"] = "1"
    if settings.get("notifications", "ask") != "ask":
        env["BIFROST_ANDROID_NOTIFICATIONS"] = settings["notifications"]
    return flags, env


# One app's window: never passed on to a window of another app that its session starts (a Google sign-in).
WINDOW_ENVIRONMENT = ("BIFROST_ANDROID_WINDOW_STATE", "BIFROST_ANDROID_WINDOW_MODE", "BIFROST_ANDROID_RESOLUTION",
                      "BIFROST_ANDROID_ROTATION", "BIFROST_ANDROID_REFRESH", "BIFROST_ANDROID_CLIPBOARD",
                      "BIFROST_ANDROID_RUN_IN_BACKGROUND", "BIFROST_ANDROID_AMD_ETC2", "BIFROST_GPU_NAME", "BIFROST_ANDROID_NOTIFICATIONS",
                      "BIFROST_ANDROID_START_PICTURE", "MESA_SHADER_CACHE_DIR", "__GL_SHADER_DISK_CACHE_PATH")


SHADER_CACHE = "shaders"      # in the app's folder


def disk_cache_folder(environment, package=""):
    """Where the translations of every app, or of one, are stored (PersistentCache::init picks the same folder)."""
    folder = environment.get("BIFROST_JIT_DISK_CACHE_DIR", "")
    if not folder.startswith("/"):
        cache = environment.get("XDG_CACHE_HOME", "")
        folder = os.path.join(cache if cache.startswith("/") else os.path.expanduser("~/.cache"), "bifrost/jit")
    return os.path.join(folder, package)


def disk_cache_used(folder):
    """Bytes of the stored translations in a folder; 0 without one."""
    total = 0
    for path, _, names in os.walk(folder):
        for name in names:
            try: total += os.lstat(os.path.join(path, name)).st_size
            except OSError: pass      # merged or cleaned up meanwhile
    return total


def auxiliary_environment(environment):
    """Only the main app owns its window file, stats and benchmarks. Never modify the supervisor's copy."""
    return {key: value for key, value in environment.items()
            if key not in ("BIFROST_ANDROID_WINDOW_STATE", "BIFROST_WINDOW_STATS", "BIFROST_ANDROID_AMD_ETC2", "BIFROST_GPU_NAME")
            and not key.startswith(("BIFROST_WINDOW_STATS_", "BIFROST_BENCHMARK_"))}


def auxiliary_arguments(emu_args):
    # A layout alone enables stats, too. Drop both forms before starting the emulator.
    args = []
    options = iter(emu_args)
    for option in options:
        if option == "--window-stats-mode":
            next(options, None)
        elif not option.startswith(("--window-stats", "--no-window-stats", "--window_stats")):
            args.append(option)
    return args


# The settings that can change how fast a game runs, for a benchmark's file.
SPEED_SETTINGS = ("jit_disk_cache", "jit_carry", "jit_regions", "jit_quick_start", "window_mode", "resolution", "frame_rate", "graphics_card", "graphics_api", "amd_etc2", "bionic_time",
                  "window_stats")


def benchmark_environment(app, settings):
    """Where the app's window saves a benchmark (F9), and what the file says about this launch."""
    import android_benchmark
    try: version = json.loads((app / "package.json").read_text()).get("version_name")
    except (OSError, ValueError): version = None
    launch = {"package": app.name, "version": version, "device": dict(device_facts(settings)),
              "settings": {key: settings[key] for key in SPEED_SETTINGS if key in settings}}
    return {"BIFROST_BENCHMARK_DIR": str(app / android_benchmark.FOLDER), "BIFROST_BENCHMARK_LAUNCH": json.dumps(launch)}


def apply_to_launch(app, options, environment):
    """Options and extra environment from saved choices; the command line and environment win."""
    settings = effective(app)
    flags, env = launch_changes(settings)
    env["BIFROST_ANDROID_WINDOW_STATE"] = str(app / WINDOW_STATE)
    env.update(benchmark_environment(app, settings))
    # Mesa keeps 1 GB of compiled shaders for all programs together and then throws old ones out, so another program could cost
    # a game its shaders; NVIDIA's driver has one folder for all as well. Each app has its own, which goes with the app.
    shaders = app / SHADER_CACHE
    if app.is_dir(): shaders.mkdir(exist_ok=True)       # Mesa makes it itself; NVIDIA's manual doesn't say
    env["__GL_SHADER_DISK_CACHE_PATH"] = os.path.abspath(shaders)
    if "MESA_GLSL_CACHE_DIR" not in environment: env["MESA_SHADER_CACHE_DIR"] = os.path.abspath(shaders)
    if any(option.startswith(("--window-stats", "--no-window-stats")) for option in options):
        flags = []
    return list(options) + flags, {key: value for key, value in env.items() if key not in environment}
