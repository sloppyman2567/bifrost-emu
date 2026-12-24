#!/usr/bin/env python3
"""The library says why an app crashed, from the end of its log, and its report leaves out what names the person. The logs here
are shortened from real sessions."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_crash as crash
import android_settings

NOISE = "12-21 23:01:34.547 1493753     5 I app_process64: heap.cc:2964 Background concurrent mark compact GC freed 9693KB"
EXIT = ["12-21 23:01:34.592 1493753 1493753 I app_process64: OpenjdkJvm.cc:343 System.exit called, status: 1",
        "12-21 23:01:34.592 1493753 1493753 I AndroidRuntime: VM exiting with result code 1."]
MAIN = ["\tat android.os.Looper.loop(Looper.java:317)", "\tat ManagedLauncher.main(ManagedLauncher.java:2572)"]
FRAMEWORK = "\tat FrameworkPackages.invoke(FrameworkPackages.java:481)"
PICKER = ["java.lang.RuntimeException: Unable to deliver permission result", *MAIN,
          "Caused by: java.lang.reflect.InvocationTargetException", "\t... 12 more",
          "Caused by: android.content.ActivityNotFoundException: No Activity found to handle Intent "
          "{ act=android.provider.action.PICK_IMAGES typ=image/* (has extras) }",
          "\tat android.app.Instrumentation.checkStartActivityResult(Instrumentation.java:2436)", "\t... 16 more"]


def ended(*trace):
    return [NOISE, *trace, NOISE, *EXIT, "[audio] HOST DEVICE CLOSE dev=2"]


class CrashTests(unittest.TestCase):
    def what(self, *trace):
        return crash.finding(ended(*trace))["what"]

    def test_a_missing_feature_is_named_by_what_the_app_tried(self):
        found = crash.finding(ended(*PICKER))
        self.assertEqual((found["key"], found["what"]), ("missing", "The app tried to pick a photo, and Bifrost can't do that yet."))
        self.assertIn("won't help", found["next"])
        unsupported = "java.lang.UnsupportedOperationException: "
        self.assertEqual(self.what(unsupported + "package.queryIntentActivityOptions", FRAMEWORK, *MAIN),
                         "The app tried to read details about installed apps (package.queryIntentActivityOptions), and Bifrost can't do that yet.")
        self.assertIn("use an Android feature (newservice.call)", self.what(unsupported + "newservice.call", FRAMEWORK, *MAIN))
        for method, name in (("interface method 'android.content.pm.ParceledListSlice android.app.IUriGrantsManager.getUriPermissions(java.lang.String, boolean)'",
                              "UriGrantsManager.getUriPermissions"),
                             ("virtual method 'int[] android.appwidget.AppWidgetManager.getAppWidgetIds(android.content.ComponentName)'",
                              "AppWidgetManager.getAppWidgetIds")):
            self.assertIn(f"use an Android service ({name})", self.what(
                f"java.lang.NullPointerException: Attempt to invoke {method} on a null object reference", *MAIN))

    def test_the_apps_own_errors_stay_errors(self):
        for error, frame in (("java.lang.UnsupportedOperationException: list.add", "\tat java.util.AbstractList.add(AbstractList.java:153)"),
                             ("java.lang.NullPointerException: Attempt to invoke virtual method 'int com.game.Shop.price()' on a null object reference",
                              "\tat com.game.Main.buy(Main.java:9)")):
            found = crash.finding(ended(error, frame, *MAIN))
            self.assertEqual(found["key"], "java")
            self.assertIn(error.split(": ", 1)[1], found["what"])

    def test_only_the_error_that_ended_the_run_counts(self):
        handled = ["java.io.IOException: offline", *MAIN]
        self.assertIsNone(crash.finding([*handled, NOISE]))                                  # printed, and the app went on
        self.assertIsNone(crash.finding([*handled, *[NOISE] * 30, *EXIT]))                   # it ended much later, by itself
        self.assertIn("pick a photo", crash.finding([*handled, *ended(*PICKER)])["what"])
        self.assertIsNone(crash.finding([]))

    def test_a_crash_on_another_thread_is_read_from_androids_own_report(self):
        prefix = "11-14 12:37:01.244 1101491    50 E AndroidRuntime: "
        lines = [prefix + text for text in ("FATAL EXCEPTION: Thread-2", "Process: com.example, PID: 1101491",
                 "java.lang.UnsupportedOperationException: package.getSystemSharedLibraryNames", FRAMEWORK)]
        found = crash.finding([lines[0], NOISE, *lines[1:], NOISE])
        self.assertEqual(found["key"], "missing")
        self.assertIn("package.getSystemSharedLibraryNames", found["what"])

    def test_the_report_has_the_facts_and_nothing_private(self):
        home = Path.home()
        error = (f"java.lang.IllegalStateException: {home}/Games/save.db for person@example.org at "
                 "https://example.org/account?token=abc key 0123456789abcdef0123456789abcdef and content://media/external/7: "
                 'Unable to resolve host "www.example.net"')
        window = "APP_WINDOW_GPU 3 [774,0][2666,1384] text=a private page"
        app = {"label": "Fixture", "package": "org.bifrost.fixture", "version": "1.2"}
        text = crash.report(app, "Crashed in Java code", "2 min", 1, [window, *ended(error, *MAIN)], "bifrost-emu 2.2.0")
        for fact in ("Fixture 1.2 (org.bifrost.fixture)", "Crashed in Java code", "2 min, exit status 1", "bifrost-emu 2.2.0",
                     "~/Games/save.db", "https://…", "content://media/…", "\tat ManagedLauncher.main("):
            self.assertIn(fact, text)
        for secret in (str(home), "person@", "example.", "token", "0123456789abcdef", "private page"):
            self.assertNotIn(secret, text)
        native = crash.report(app, "Crashed in native code", None, 139,
                              [window, "[crash] signal 11 pc=0x7000 libgame.so+0x120"], "bifrost-emu 2.2.0")
        self.assertIn("libgame.so+0x120", native)
        self.assertNotIn("private page", native)

    def test_the_report_says_which_device_the_app_saw(self):
        def lines(**settings):
            device = android_settings.device_facts(android_settings.device_settings({"frame_rate": "60", **settings}))
            text = crash.report({"label": "Fixture", "package": "org.bifrost.fixture"}, "Crashed", None, 1, [], "bifrost-emu 2.4.0", device)
            return [line for line in text.splitlines() if line.startswith(("- Spoofed", "- Device"))]
        self.assertEqual(lines(), [
            "- Spoofed as: nothing, it's Bifrost's own device",
            "- Device the app saw: model Bifrost Emulator, brand Bifrost, manufacturer Bifrost, device bifrost, product name bifrost, "
            "graphics card under its real name"])
        spoofed, seen = lines(phone="s24-ultra")
        self.assertEqual(spoofed, "- Spoofed as: Galaxy S24 Ultra (Snapdragon 8 Gen 3)")
        for fact in ("model SM-S928B", "chip SM8650", "graphics card Adreno (TM) 750"): self.assertIn(fact, seen)
        spoofed, seen = lines(phone="s24-ultra", gpu_name="Adreno (TM) 830")
        self.assertIn("changes of your own", spoofed); self.assertIn("graphics card Adreno (TM) 830", seen)
        spoofed, seen = lines(**{"property.ro.product.model": "Phone 9", "property.ro.serialno": "SECRET1"})
        self.assertEqual(spoofed, "- Spoofed as: a device of your own")
        self.assertIn("model Phone 9", seen); self.assertIn("also changed: ro.serialno", seen); self.assertNotIn("SECRET1", seen)
        source = Path(__file__).resolve().parents[2] / "Source/System/Android/Properties/Properties.cpp"
        for name, value in android_settings.OWN_DEVICE.items():      # the emulator's own list says the same
            self.assertIn(f'{{"{name.rsplit(".", 1)[1]}", "{value}"}}', source.read_text())

    def test_the_report_names_the_processor_and_every_graphics_card(self):
        with tempfile.TemporaryDirectory() as directory:
            def write(name, text):
                path = Path(directory, name); path.parent.mkdir(parents=True, exist_ok=True); path.write_text(text)
            self.assertEqual((crash.processor(directory), crash.graphics(directory)), ("", ""))      # nothing to read: no line
            write("proc/cpuinfo", "processor\t: 0\nmodel name\t: Fixture CPU 9000\nprocessor\t: 1\nmodel name\t: Fixture CPU 9000\n")
            write("sys/class/drm/card0/device/uevent", "DRIVER=nvidia\nPCI_ID=10DE:2684\n")
            write("sys/class/drm/card1/device/uevent", "DRIVER=amdgpu\nPCI_ID=1002:7480\n")
            write("sys/class/drm/card1-DP-1/status", "connected")
            write("sys/module/nvidia/version", "570.1\n")
            write("usr/lib/x86_64-linux-gnu/libgallium-25.0.7-2.so", "")
            self.assertEqual(crash.processor(directory), "Fixture CPU 9000")
            self.assertEqual(crash.graphics(directory), "NVIDIA (10de:2684), nvidia; AMD (1002:7480), amdgpu; Mesa 25.0.7; NVIDIA 570.1")
            write("usr/share/misc/pci.ids", "# list\n1002  Advanced Micro Devices, Inc. [AMD/ATI]\n\t7480  Navi 33 [Radeon RX 7600]\n"
                  "\t\t1002 0001  A board\n10de  NVIDIA Corporation\n\t2684  AD102 [GeForce RTX 4090]\n")
            self.assertEqual(crash.graphics(directory), "NVIDIA AD102 [GeForce RTX 4090] (10de:2684), nvidia; "
                             "AMD Navi 33 [Radeon RX 7600] (1002:7480), amdgpu; Mesa 25.0.7; NVIDIA 570.1")


if __name__ == "__main__":
    unittest.main()
