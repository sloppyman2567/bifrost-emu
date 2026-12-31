"""Provision the ARM64 Android framework on top of the verified ART root.

Adds the boot-classpath framework jars, the image's precompiled ARM64 boot
image and app_process64 (with its native closure) from the same pinned SDK
image, so Android's own runtime entry point can start the real framework.
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

from android_media import (ROOT, IMAGE_SHA256, SystemImage, image_archive, extract_system, dump,
                           without_bionic_links, install_bionic_links, BIONIC_LINKS,
                           update_inventory, digest)
import android_art
import download_progress
import android_codecs

# Classpath order comes from the image's own boot image files (see
# boot_classpaths): the primary boot.oat records its jars in the
# "bootclasspath" key; the mainline extension lists its dex locations.
JAR_PATH = re.compile(rb"/(?:apex/com\.android\.[a-z0-9.]+/javalib|system/framework)/[A-Za-z0-9._-]+\.jar")
SCHEMA = 9
SHELL_SHA256 = "9097be15bda9ae9f0624d23b985833018dee6c5c3d3e1f603247bbbec06bac4b"


PLATFORM_COMPAT = "system/etc/bifrost/framework-platform-compat-config.xml"
PLATFORM_COMPAT_SHA256 = "d0dcbefd211f74514d19a749f4e7af0a5d826819ab3293bc2cbe1706109298cb"


def platform_compat_inventory():
    return {"sha256": PLATFORM_COMPAT_SHA256, "executable": False}


def install_platform_compat(root, image):
    target = root / PLATFORM_COMPAT
    if target.exists() or target.is_symlink():
        if target.is_symlink() or not target.is_file() or digest(target) != PLATFORM_COMPAT_SHA256:
            raise ValueError("Modified Android platform compatibility metadata")
        return
    with tempfile.TemporaryDirectory(prefix=".android-platform-compat-") as directory:
        work = Path(directory)
        system, _ = image.unpack()
        metadata = work / "framework.xml"
        dump(system, "/system/etc/compatconfig/framework-platform-compat-config.xml", metadata)
        if digest(metadata) != PLATFORM_COMPAT_SHA256:
            raise ValueError("Android platform compatibility metadata differs from pinned image")
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(metadata, target)


def shell_inventory():
    return {"sha256": SHELL_SHA256, "executable": True}


# The image's command-line programs that work here and that a phone has too, which apps and their scripts run (getprop, ls,
# ps), by digest. Each needs only libraries that are in the runtime. am and pm are Bifrost's own (Guest/Android/Managed).
COMMANDS = {
    "toybox": "e307f9cfb3c19a133824806a1286e04e0439b9e849e7f32c62f634b6e667b393",
    "toolbox": "ac9baf31dbb8db3faf68a757a347689192aaffec9d92d8f388fbfa69226ff947",
    "awk": "8159939a644f2f7d8f05db161a1b106f7e2ca335da2ddc5076f8d98edae3959e",
    "bc": "a161ead073c24211d6220c7a999bdc2ca136a379be644b89f45ca40674001090",
    "bzip2": "a64d18c93b22bc38bbf905d849739a08526faeacbd5f19b475af5c7f9c02bf3b",
    "cmd": "639101f3f96918fc61b1821cd729cc6a980cfe80b3a63e3d48f15927d6770a6c",
    "curl": "3f3a039a49c65d4129a6f0541a93c4558376d08ffc6ea3dd584f537fd6525481",
    "dumpsys": "b91e5b2b67ea26d43e3402dfad4b21e77dbafc167138acc0c46be333a61506e3",
    "ping": "69afe68d1cd15f532f9020eea0066d796a70a2ba52f627c3acaacc0c87e36c63",
    "ping6": "e745b645782ac92a167c7ff2216ff2e36f0289378fceaa6596f35d12d5a7058f",
    "service": "b05e1d6be4aa0c3d3c5fe539d4936e9d44f8bb0d5247e83a2da93c24eb358e47",
}
# The names that are links to one of those programs, which looks at the name it was started by.
COMMAND_LINKS = {
    "toybox": (
        "[ acpi base64 basename blkdiscard blockdev brctl cal cat chattr chcon chgrp chmod chown chroot chrt cksum "
        "clear cmp comm cp cpio cut date dd devmem df diff dirname dmesg dos2unix du echo egrep env expand expr "
        "fallocate false fgrep file find flock fmt free fsync getconf getenforce getfattr getopt gpiodetect gpiofind "
        "gpioget gpioinfo gpioset grep groups gunzip gzip head hostname hwclock i2cdetect i2cdump i2cget i2cset "
        "i2ctransfer iconv id ifconfig inotifyd insmod install ionice iorenice kill killall ln load_policy log logger "
        "logname losetup ls lsattr lsmod lsof lspci lsusb md5sum memeater microcom mkdir mkfifo mknod mkswap mktemp "
        "modinfo more mount mountpoint mv nc netcat netstat nice nl nohup nproc nsenter od paste patch pgrep pidof "
        "pkill pmap printenv printf ps pwd readelf readlink realpath renice restorecon rm rmdir rmmod rtcwake runcon "
        "sed sendevent seq setenforce setfattr setsid sha1sum sha224sum sha256sum sha384sum sha512sum sleep sort "
        "split stat strings stty swapoff swapon sync sysctl tac tail tar taskset tee test time timeout top touch tr "
        "true truncate tty uclampset ulimit umount uname uniq unix2dos unlink unshare uptime usleep uudecode uuencode "
        "uuidgen vi vmstat watch wc which whoami xargs xxd yes zcat"),
    "toolbox": "getevent getprop modprobe setprop start stop",
    "bzip2": "bunzip2 bzcat",
}


def command_inventory():
    links = {f"system/bin/{name}": {"link": program} for program, names in COMMAND_LINKS.items() for name in names.split()}
    return links | {f"system/bin/{name}": {"sha256": pin, "executable": True} for name, pin in COMMANDS.items()}


def without_commands(files):
    result = dict(files)
    for name, expected in command_inventory().items():
        if name in result and result.pop(name) != expected:
            raise ValueError(f"Modified Android command: {name}")
    return result


def install_commands(root, image):
    """Add the image's command-line programs and the links to them, verified against the pins."""
    missing = []
    for name, expected in command_inventory().items():
        target = root / name
        if not target.exists() and not target.is_symlink():
            missing.append((target, expected))
        elif (os.readlink(target) if target.is_symlink() else None) != expected.get("link") or \
                ("sha256" in expected and digest(target) != expected["sha256"]):
            raise ValueError(f"Modified Android command: {name}")
    if not missing:
        return
    with tempfile.TemporaryDirectory(prefix=".android-commands-") as directory:
        for target, expected in missing:
            target.parent.mkdir(parents=True, exist_ok=True)
            if "link" in expected:
                target.symlink_to(expected["link"])
                continue
            system, _ = image.unpack()
            staged = Path(directory) / target.name
            dump(system, f"/system/bin/{target.name}", staged)
            if digest(staged) != expected["sha256"]: raise ValueError(f"{target.name} differs from the pinned image")
            staged.chmod(0o755)
            shutil.copy2(staged, target)


# The image's shared libraries: SystemConfig's <library> declarations that name a jar in /system/framework, which an
# app's <uses-library> resolves against (FrameworkSharedLibraries). name -> (sha256 of
# /system/etc/permissions/NAME.xml, sha256 of /system/framework/NAME.jar). org.apache.http.legacy left the boot
# classpath in Android 9, so an app that still uses those classes needs it in its class loader.
SHARED_LIBRARIES = {
    "android.test.base": (
        "449eb0b5787d87d8abfaf3a3d00b6b7c908c043ccb9c8120c231ca2fbc7722bc",
        "fa8386a5231f99908d3e759fbe9756bddc10318b7a5ddc28d0756046ca126f8d"),
    "android.test.mock": (
        "58303c4148747f0cdbb6d45445d55fbdf93b99818403ef71ddaf3c79ef29c964",
        "0f4663fb2b3afd5bbfe4a0c6569e25284ff93442ea745122eb0e6457abcc0e04"),
    "android.test.runner": (
        "c388d758b7405b8dcbaafd459a57c9f5b403f0bb3227028842e8453c9d21cdee",
        "e32e81bffafa77f4c14658ef3782ccc69df91c705c66fb8eb7424dbcb06ded84"),
    "javax.obex": (
        "81c400bb23b9345d46a7c51b011bdfcfdeafbd6b60d4c0f2caafcff644f06916",
        "d20e4d2026dac87927cf2ffeff4f2a722d96d7be7f3ce7400b26bbf0056c695b"),
    "org.apache.http.legacy": (
        "708e3464888f4211456eea7b80d9a6f134628e47c2b8a92a850277cbdee123d2",
        "a32d5963a88e5f3bcb2f35f10ec9933e8c81385fcde9a5676df9d20c54766c2a"),
}


# The image's real media.extractor daemon, which the broker runs (CodecServices), with the libraries it cannot find in
# its linker section (the codec APEX's private copies are out of its scope). The extractor plugins are already in the
# runtime. The daemon aborts without its seccomp policy, read from the media APEX; the image's /system/etc copies are
# byte-identical to it. Bifrost's prctl(PR_SET_SECCOMP) accepts the filter without applying it, so it never reaches the host.
# The pinned LineageOS image ships no /system/bin/mediaserver (that daemon is part of the AOSP SDK system image), so
# bifrost-media-resource starts media.player and media.resource_manager there instead (media_resource.c).
# android.media.SoundPool, audiofx.AudioEffect and android.renderscript load their JNI libraries by name, and RenderScript
# dlopens its CPU driver, so no DT_NEEDED graph reaches them; they ride here for the same pinned upgrade of an existing tree.
# install path -> (image path, sha256, executable).
SECCOMP_POLICIES = "apex/com.android.media/etc/seccomp_policy/"
MEDIA_EXTRACTOR = {
    "system/bin/mediaextractor": ("/system/bin/mediaextractor",
        "fdb4af85ab4d812cfb2ffd50e60327f5bf7346779cc0453f19831f133af778ab", True),
    "system/lib64/libmediaextractorservice.so": ("/system/lib64/libmediaextractorservice.so",
        "0b5d7de05db0c873d3c7bcce9371fe4f04c101517f2780663500af657061e9ce", False),
    "system/lib64/libavservices_minijail.so": ("/system/lib64/libavservices_minijail.so",
        "f0f6e0e7ee2e825ef255cfe8beb1f123ade07b60e67864ea20ff698d180713de", False),
    "system/lib64/libminijail.so": ("/system/lib64/libminijail.so",
        "85d5b06b100a3cea450e2f8861e407d9e98fcbfc4c5eb2919cc9aa3be654910a", False),
    "system/lib64/libcap.so": ("/system/lib64/libcap.so",
        "70beda1b09882200dbe3a83298d59f04ae2411b397c5a154bcbefea221c4c9b1", False),
    "system/lib64/libmediaplayerservice.so": ("/system/lib64/libmediaplayerservice.so",
        "d54b6618f571456a5b5065642a2b550d515b8de9c295a10a0253dbf20125c252", False),
    "system/lib64/libstagefright_httplive.so": ("/system/lib64/libstagefright_httplive.so",
        "d8268230a88eeff339f86eab311abf9a871e51dace3477d3ff7c7f52b72ac97c", False),
    "system/lib64/libdrmframework.so": ("/system/lib64/libdrmframework.so",
        "d0fd9bb4005208d1c780f549ceae2dfa7fe61e7df75d40b931b563b16cba944e", False),
    "system/lib64/libdrmframeworkcommon.so": ("/system/lib64/libdrmframeworkcommon.so",
        "924041a10d6e4be314f05800147a333b5757bbe7d8f21edab60e56d1900cdb2e", False),
    "system/lib64/libaudioeffect_jni.so": ("/system/lib64/libaudioeffect_jni.so",
        "fb69bced766780bb72aa612767284ad0cca08391f34f65f6b356fdbc69a9c67c", False),
    "system/lib64/librs_jni.so": ("/system/lib64/librs_jni.so",
        "577e7518802b75cb63820e80f477697302f394b2b00a7fcffa85707de385b8b1", False),
    "system/lib64/libRSCacheDir.so": ("/system/lib64/libRSCacheDir.so",
        "d0437aa29d147159d6c7cfceb75ad41be968ce66237005f9ba911493570283b0", False),
    "system/lib64/libRS_internal.so": ("/system/lib64/libRS_internal.so",
        "f119be107c332b4852fd3f62ad7c435f2313c181da1a7f1c3078c6e885997abd", False),
    "system/lib64/libRSDriver.so": ("/system/lib64/libRSDriver.so",
        "56de97e926107e9d0b4a291cf1c9132745b6f71bb0b1f57f2d6365ed51175240", False),
    "system/lib64/libRSCpuRef.so": ("/system/lib64/libRSCpuRef.so",
        "8476e072009c16be02bd5f6d57b7896f115a14ff15a06f7ee19ae6d30165384e", False),
    "system/lib64/libbcinfo.so": ("/system/lib64/libbcinfo.so",
        "e9a155f3cbad62372e493d0780dc37e46413adefa3044d22a1f3642c4bcb287a", False),
    "system/lib64/libblas.so": ("/system/lib64/libblas.so",
        "a5122b4d2ca3caacd370e12c815defcf9336916b0ded18ebafad34ca48dea8bc", False),
    "system/lib64/libsoundpool.so": ("/system/lib64/libsoundpool.so",
        "cd71ad60f5da125823973cd324a1946462a75b576c32b93f6c7fac17dad6d4d4", False),
    SECCOMP_POLICIES + "mediaextractor.policy": ("/system/etc/seccomp_policy/mediaextractor.policy",
        "6cbaa21237b8664cdec18cb7a13e7103abfbf5094e9ad10c877f31a2ce8b0398", False),
    SECCOMP_POLICIES + "crash_dump.arm64.policy": ("/system/etc/seccomp_policy/crash_dump.arm64.policy",
        "0a356099c4378c4f9b6fde87d5d728dd6c6a637f338636a3615b9c815bc953da", False),
    SECCOMP_POLICIES + "code_coverage.arm64.policy": ("/system/etc/seccomp_policy/code_coverage.arm64.policy",
        "a78bd4d8339b5096d6e5e2c912e45834f87010e84c70c9ddac5c2d1e6e7f94aa", False),
}


def media_extractor_inventory():
    return {name: {"sha256": sha256, "executable": executable} for name, (_, sha256, executable) in MEDIA_EXTRACTOR.items()}


def without_media_extractor(files):
    """Validate the daemon's files and leave the image pin (they are added after it)."""
    result = dict(files)
    for name, expected in media_extractor_inventory().items():
        if name in result and result.pop(name) != expected:
            raise ValueError(f"Modified media extractor file: {name}")
    return result


def install_media_extractor(root, image):
    """Add the daemon to a runtime, verified against the pins, in place like the shell and shared libraries."""
    missing = []
    for name, (_, pin, _executable) in MEDIA_EXTRACTOR.items():
        target = root / name
        if target.exists() or target.is_symlink():
            if target.is_symlink() or not target.is_file() or digest(target) != pin:
                raise ValueError(f"Modified media extractor file: {name}")
        else:
            missing.append(name)
    if not missing:
        return
    with tempfile.TemporaryDirectory(prefix=".android-extractor-") as directory:
        work = Path(directory)
        system, _ = image.unpack()
        for name in missing:
            image_path, pin, executable = MEDIA_EXTRACTOR[name]
            staged = work / Path(name).name
            dump(system, image_path, staged)
            if digest(staged) != pin: raise ValueError(f"{image_path} differs from the pinned image")
            staged.chmod(0o755 if executable else 0o644)
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(staged, root / name)


def shared_library_files():
    """Install path -> (image path, pinned sha256) of every shared library file."""
    files = {}
    for name, (xml, jar) in SHARED_LIBRARIES.items():
        files[f"system/etc/permissions/{name}.xml"] = (f"/system/etc/permissions/{name}.xml", xml)
        files[f"system/framework/{name}.jar"] = (f"/system/framework/{name}.jar", jar)
    return files


def shared_library_inventory():
    return {name: {"sha256": sha256, "executable": False} for name, (_, sha256) in shared_library_files().items()}


def without_shared_libraries(files):
    """Validate the shared library files and leave the image pin (the files are added after it)."""
    result = dict(files)
    for name, expected in shared_library_inventory().items():
        if name in result and result.pop(name) != expected:
            raise ValueError(f"Modified shared library file: {name}")
    return result


def without_shell(files):
    files = without_commands(without_media_extractor(without_shared_libraries(without_bionic_links(files))))
    if "system/bin/sh" in files and files.pop("system/bin/sh") != shell_inventory():
        raise ValueError("Modified Android shell")
    if PLATFORM_COMPAT in files and files.pop(PLATFORM_COMPAT) != platform_compat_inventory():
        raise ValueError("Modified Android platform compatibility metadata")
    return files


def install_shell(root, image):
    target = root / "system/bin/sh"
    if target.exists() or target.is_symlink():
        if target.is_symlink() or not target.is_file() or digest(target) != SHELL_SHA256:
            raise ValueError("Modified Android shell")
        return
    with tempfile.TemporaryDirectory(prefix=".android-shell-") as directory:
        work = Path(directory)
        system, _ = image.unpack()
        shell = work / "sh"
        dump(system, "/system/bin/sh", shell)
        if digest(shell) != SHELL_SHA256: raise ValueError("Android shell differs from pinned image")
        shell.chmod(0o755)
        shutil.copy2(shell, target)
def protect_shared_libraries(root):
    """Make the shared library files read-only. ART refuses dex a process could write ("Writable dex file ... is not
    allowed", as for the WebView APK), and every managed root is its own copy, so this runs on each one."""
    for name in shared_library_files():
        path = root / name
        if path.is_file() and not path.is_symlink() and path.stat().st_mode & 0o222:
            path.chmod(0o444)


def install_shared_libraries(root, image):
    """Add the image's shared library declarations and jars to a runtime, verified against the pins."""
    wanted = shared_library_files()
    missing = []
    for name, (_, pin) in wanted.items():
        target = root / name
        if target.exists() or target.is_symlink():
            if target.is_symlink() or not target.is_file() or digest(target) != pin:
                raise ValueError(f"Modified shared library file: {name}")
        else:
            missing.append(name)
    if not missing:
        protect_shared_libraries(root)
        return
    with tempfile.TemporaryDirectory(prefix=".android-libraries-") as directory:
        work = Path(directory)
        system, _ = image.unpack()
        for name in missing:
            image_path, pin = wanted[name]
            staged = work / Path(name).name
            dump(system, image_path, staged)
            if digest(staged) != pin: raise ValueError(f"{image_path} differs from the pinned image")
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(staged, root / name)
    protect_shared_libraries(root)


def install_additions(root, image):
    """The files a tree may lack because it is older than they are: verified, or taken from `image` (SystemImage)."""
    install_shell(root, image)
    install_commands(root, image)
    install_shared_libraries(root, image)
    install_media_extractor(root, image)
    install_platform_compat(root, image)


def image_has(system, path):
    """Whether the image holds `path`; debugfs reports a missing inode in its output, not in its exit status."""
    result = subprocess.run(["debugfs", "-R", f"stat {path}", str(Path(system).resolve())],
                            capture_output=True, text=True, timeout=30)
    return result.returncode == 0 and "Type:" in result.stdout


BOOT_IMAGE = re.compile(r"boot[A-Za-z0-9_-]*\.(art|oat|vdex)")
BOOT_IMAGE_META = re.compile(r"boot[A-Za-z0-9_-]*\.(art|oat|vdex)\.fsv_meta")


def boot_image_entries(system):
    """List /system/framework/arm64 as (name, symlink_target or None)."""
    listing = subprocess.run(["debugfs", "-R", "ls -p /system/framework/arm64", str(system.resolve())],
                             capture_output=True, text=True, check=True, timeout=30).stdout
    entries = []
    for line in listing.splitlines():
        # ls -p prints /inode/mode/uid/gid/name/size/.
        fields = line.strip("/").split("/")
        if len(fields) < 6 or fields[4] in (".", ".."):
            continue
        name, mode = fields[4], fields[1]
        if BOOT_IMAGE_META.fullmatch(name):
            # fs-verity metadata: an on-device verifier reads it, the guest never opens it.
            continue
        if not BOOT_IMAGE.fullmatch(name):
            raise ValueError(f"Unexpected boot image file: {name}")
        target = None
        if mode.startswith("12"):  # symlink: the vdex files point one level up
            stat = subprocess.run(["debugfs", "-R", f"stat /system/framework/arm64/{name}",
                                   str(system.resolve())],
                                  capture_output=True, text=True, check=True, timeout=30).stdout
            found = re.search(r'Fast link dest: "([^"]+)"', stat)
            target = found.group(1) if found else ""
            if not (target.startswith("../") and BOOT_IMAGE.fullmatch(target[3:])):
                raise ValueError(f"Unexpected boot image link: {name} -> {target}")
        entries.append((name, target))
    if not any(name == "boot.art" for name, _ in entries) or len(entries) > 64:
        raise ValueError("Unexpected ARM64 boot image listing")
    return sorted(entries)


def boot_classpaths(root):
    """Return (primary, mainline) jar lists in boot image order."""
    arm64 = root / "system/framework/arm64"
    primary_text = (arm64 / "boot.oat").read_bytes()
    key = primary_text.find(b"bootclasspath\0")
    if key < 0:
        raise ValueError("boot.oat lacks a bootclasspath key")
    value = primary_text[key + len(b"bootclasspath\0"):].split(b"\0", 1)[0]
    primary = value.decode().split(":")
    if len(primary) < 5 or not all(JAR_PATH.fullmatch(j.encode()) for j in primary):
        raise ValueError("Unexpected primary boot classpath")
    mainline = []
    for oat in sorted(arm64.glob("boot-*.oat")):
        for match in JAR_PATH.findall(oat.read_bytes()):
            jar = match.decode()
            if jar not in primary and jar not in mainline:
                mainline.append(jar)
    if len(mainline) > 64:
        raise ValueError("Unexpected mainline boot classpath")
    return primary, mainline


def environment(primary, mainline):
    """Guest environment app_process64 expects from init."""
    dex2oat = ":".join(primary)
    return {"ANDROID_ROOT": "/system", "ANDROID_DATA": "/data",
            "ANDROID_ART_ROOT": "/apex/com.android.art",
            "ANDROID_I18N_ROOT": "/apex/com.android.i18n",
            "ANDROID_TZDATA_ROOT": "/apex/com.android.tzdata",
            # ART requires the mainline jars after the boot-image prefix.
            "DEX2OATBOOTCLASSPATH": dex2oat,
            "BOOTCLASSPATH": ":".join([dex2oat] + mainline)}


def extract_mainline(system, apex, work, root):
    """Extract boot jars and native libraries from one mainline APEX."""
    listing = subprocess.run(["debugfs", "-R", "ls /system/apex", str(system.resolve())],
                             capture_output=True, text=True, check=True, timeout=30).stdout
    for suffix in ("apex", "capex"):
        if f"com.android.{apex}.{suffix}" in listing.split():
            break
    else:
        raise ValueError(f"Missing APEX: {apex}")
    archive = work / f"{apex}.{suffix}"
    # A boot APEX is bounded by its payload bound below, not by the 64 MiB an
    # ordinary library dump allows: com.android.virt is about 89 MB.
    dump(system, f"/system/apex/com.android.{apex}.{suffix}", archive, max_size=256 * 1024 * 1024)
    if suffix == "capex":
        with zipfile.ZipFile(archive) as package:
            member = package.getinfo("original_apex")
            if member.file_size > 256 * 1024 * 1024:
                raise ValueError("Oversized decompressed APEX")
            archive = work / f"{apex}.apex"
            archive.write_bytes(package.read(member))
    with zipfile.ZipFile(archive) as package:
        member = package.getinfo("apex_payload.img")
        if member.file_size > 256 * 1024 * 1024:
            raise ValueError("Oversized APEX payload")
        image = work / f"{apex}.img"
        image.write_bytes(package.read(member))
    destination = root / "apex" / f"com.android.{apex}"
    destination.mkdir(parents=True, exist_ok=True)
    subprocess.run(["debugfs", "-R", "rdump /javalib .", str(image.resolve())],
                   cwd=destination, capture_output=True, check=True, timeout=60)
    # JNI libraries are opened by boot classes, so DT_NEEDED alone cannot
    # discover them. Some Java-only APEXes legitimately lack lib64.
    listing = subprocess.run(["debugfs", "-R", "ls -p /", str(image.resolve())],
                             capture_output=True, text=True, check=True, timeout=30).stdout
    names = {line.split("/")[5] for line in listing.splitlines()
             if len(line.split("/")) >= 7}
    if "lib64" in names:
        subprocess.run(["debugfs", "-R", "rdump /lib64 .", str(image.resolve())],
                       cwd=destination, capture_output=True, check=True, timeout=60)
        if not (destination / "lib64").is_dir():
            raise ValueError(f"Native APEX extraction failed: {apex}")
    if not (destination / "javalib").is_dir():
        raise ValueError(f"Java APEX extraction failed: {apex}")
    image.unlink()
    archive.unlink(missing_ok=True)


def framework_linker_configuration(apexes, paths):
    """Export every installed boot APEX to libnativeloader."""
    if not all(re.fullmatch(r"com\.android\.[a-z0-9.]+", name) for name in apexes):
        raise ValueError("Unsafe framework APEX name")
    namespaces = [name.replace(".", "_") for name in apexes]
    config = ("dir.art = /system/bin\n"
              "dir.art = /apex/com.android.art/bin\n"
              "dir.art = /data/local/tmp\n\n[art]\n"
              "additional.namespaces = " + ",".join(namespaces) + "\n"
              "namespace.default.isolated = true\n"
              "namespace.default.visible = true\n"
              "namespace.default.search.paths = " + ":".join(paths) + "\n"
              "namespace.default.permitted.paths = /apex:/system:/product:/data/local/tmp\n")
    for name, namespace in zip(apexes, namespaces):
        prefix = "namespace." + namespace
        config += (prefix + ".isolated = true\n" + prefix + ".visible = true\n" +
                   prefix + ".permitted.paths = /apex/" + name + "\n" +
                   prefix + ".links = default\n" +
                   prefix + ".link.default.allow_all_shared_libs = true\n")
    return config


def in_place_inventory():
    """Manifest entries of the files this version adds to an existing runtime after its image pin."""
    return {**BIONIC_LINKS, "system/bin/sh": shell_inventory(), **command_inventory(), **shared_library_inventory(),
            **media_extractor_inventory(), PLATFORM_COMPAT: platform_compat_inventory()}


def existing_metadata(destination):
    """The manifest of an existing runtime, checked for what only a fresh provision can fix (ObsoleteRuntime).
    Reads no file contents."""
    manifest = destination / "bifrost-framework.json"
    if manifest.is_symlink() or not manifest.is_file() or manifest.stat().st_size > 1024 * 1024:
        raise ValueError("Invalid framework manifest")
    metadata = json.loads(manifest.read_text())
    if not isinstance(metadata, dict) or metadata.get("schema_version") != SCHEMA:
        raise android_art.ObsoleteRuntime(f"Unknown framework manifest; {android_art.REPLACE_HINT}")
    if metadata.get("image_sha256") != IMAGE_SHA256:
        raise android_art.ObsoleteRuntime(f"The framework runtime was built from another Android image; {android_art.REPLACE_HINT}")
    if not isinstance(metadata.get("files"), dict):
        raise ValueError("Refusing modified framework runtime")
    if metadata.get("codecs", {}).get("adapter_fingerprint") != android_codecs.fingerprint():
        raise android_art.ObsoleteRuntime(f"Codec adapters changed; {android_art.REPLACE_HINT}")
    return metadata


def obsolete_reason(destination):
    """Why an existing framework tree has to be regenerated (a pin, the manifest format or the codec adapters changed
    since it was built), or None: absent, current, unreadable or modified trees are not judged here."""
    if destination.is_symlink() or not destination.is_dir():
        return None
    try:
        existing_metadata(destination)
    except android_art.ObsoleteRuntime as error:
        return str(error).split(";")[0]
    except (OSError, ValueError):
        return None
    return None


def missing_additions(destination, metadata=None):
    """Paths of this version's in-place additions that an existing runtime lacks on disk or in its manifest, without
    reading file contents or writing anything. `install` adds them; an installed Asgard tree cannot."""
    if destination.is_symlink():
        raise ValueError("Refusing redirected framework runtime")
    metadata = metadata or existing_metadata(destination)
    missing = []
    for name, expected in in_place_inventory().items():
        path = destination / name
        present = path.is_symlink() if "link" in expected else path.exists() and not path.is_symlink()
        if not present or metadata["files"].get(name) != expected:
            missing.append(name)
    return missing


def installed_tree(destination):
    """Whether `destination` lies in an installed Asgard tree (install-asgard.py), where nothing may be written."""
    return (ROOT / ".asgard-install").is_file() and destination.is_relative_to(ROOT)


def stale_install_error(detail):
    return ValueError(f"This Asgard install's Android framework is older than its scripts ({detail}). In the "
                      "bifrost-emu checkout it was installed from, run `python3 Tools/Android/android_framework.py` "
                      "as your user, then install Asgard again (`sudo make install-asgard` for /usr/local).")


def install(destination, art_root, archive=None, replace_obsolete=False):
    if destination.is_symlink():
        raise ValueError("Refusing redirected framework runtime")
    destination = destination.resolve()
    manifest = destination / "bifrost-framework.json"
    read_only = installed_tree(destination)
    if replace_obsolete and destination.exists() and not read_only:  # an installed copy is only ever installed again
        reason = obsolete_reason(destination)
        if reason:
            print(f"Replacing the framework runtime at {destination}: {reason}")
            android_art.discard(destination)
    if destination.exists():
        metadata = existing_metadata(destination)
        missing = missing_additions(destination, metadata) if read_only else []
        if missing:
            more = f" and {len(missing) - 1} more" if len(missing) > 1 else ""
            raise stale_install_error(f"it lacks {missing[0]}{more}")
        actual = android_art.inventory(destination)
        actual.pop("bifrost-framework.json", None)
        if without_shell(actual) != without_shell(metadata["files"]):
            raise ValueError("Refusing modified framework runtime")
        if read_only:
            return metadata
        install_bionic_links(destination)
        with SystemImage(archive, destination.parent) as image:
            install_additions(destination, image)
        return update_inventory(metadata, manifest, {**metadata["files"], **in_place_inventory()})
    if read_only:
        raise stale_install_error("it has no framework runtime")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with SystemImage(archive, destination.parent) as image, \
            tempfile.TemporaryDirectory(prefix=".android-framework-", dir=destination.parent) as directory:
        android_art.install(art_root, replace_obsolete=replace_obsolete, image=image)  # verifies the pinned ART layer
        work = Path(directory)
        root = work / "rootfs"
        shutil.copytree(art_root.resolve(), root, symlinks=True)
        (root / "bifrost-art.json").unlink()
        system, _ = image.unpack()
        download_progress.announce("Copying Android's app files, fonts and libraries")
        install_additions(root, image)
        for name, target in boot_image_entries(system):
            path = root / f"system/framework/arm64/{name}"
            if target is None:
                dump(system, f"/system/framework/arm64/{name}", path)
            else:
                dump(system, f"/system/framework/{target[3:]}", root / f"system/framework/{target[3:]}")
                path.parent.mkdir(parents=True, exist_ok=True)
                path.symlink_to(target)
        primary, mainline = boot_classpaths(root)
        for jar in primary:
            if jar.startswith("/system/framework/"):
                dump(system, jar, root / jar.lstrip("/"))
        for apex in sorted({jar.split("/")[2].removeprefix("com.android.") for jar in mainline}):
            if not (root / "apex" / f"com.android.{apex}" / "javalib").is_dir():
                extract_mainline(system, apex, work, root)
        missing = [jar for jar in primary + mainline if not (root / jar.lstrip("/")).is_file()]
        if missing:
            raise ValueError("Boot classpath jars missing: " + ", ".join(missing))
        # Resources.getSystem() and the software text renderer require these
        # image assets even before an Activity asks for its first window.
        dump(system, "/system/framework/framework-res.apk", root / "system/framework/framework-res.apk")
        # LineageOS's AssetManager adds its platform resources to every system AssetManager
        # (createSystemAssetsInZygoteLocked); without them no process gets Resources.getSystem().
        dump(system, "/system/framework/org.lineageos.platform-res.apk",
             root / "system/framework/org.lineageos.platform-res.apk")
        for name in ("fonts.xml", "font_fallback.xml"):
            dump(system, "/system/etc/" + name, root / "system/etc" / name)
        subprocess.run(["debugfs", "-R", "rdump /system/fonts .", str(system.resolve())],
                       cwd=root / "system", capture_output=True, check=True, timeout=60)
        if not (root / "system/fonts").is_dir():
            raise ValueError("Framework font extraction failed")
        # init loads these after /system/build.prop: the image sets
        # ro.dalvik.vm.enable_uffd_gc, which with userfaultfd selects ART's CMC
        # collector, the collector its boot image was built for. LineageOS keeps
        # these partitions inside its one system image and ships no vendor
        # build.prop, so install the ones the image has. The heap sizes a vendor
        # copy would set come from load_android_properties (Properties.cpp).
        for source in ("/system_ext/etc/build.prop", "/product/etc/build.prop", "/vendor/build.prop"):
            if image_has(system, source):
                dump(system, source, root / source.lstrip("/"))
        # Use the image's own WebView provider when it ships one, including its
        # ARM64 JNI library. A feature flag alone cannot satisfy WebViewFactory's
        # package and signature verification, or its native provider
        # initialization, and the LineageOS GSI has no WebView at all: apps that
        # need one fail to load it, so the runtime keeps none.
        webview = root / "product/app/webview"
        apk = webview / "webview.apk"
        if image_has(system, "/product/app/webview/webview.apk"):
            dump(system, "/product/app/webview/webview.apk", apk,
                 max_size=256 * 1024 * 1024)
            apk.chmod(0o444)  # ART rejects writable provider DEX for an app UID.
            with zipfile.ZipFile(apk) as package:
                libraries = [member for member in package.infolist()
                             if member.filename.startswith("lib/arm64-v8a/")]
                if not libraries or len(libraries) > 16:
                    raise ValueError("Unexpected WebView native library set")
                for member in libraries:
                    name = member.filename.removeprefix("lib/arm64-v8a/")
                    if not re.fullmatch(r"[A-Za-z0-9_.+-]+\.so", name) or member.file_size > 256 * 1024 * 1024:
                        raise ValueError("Unsafe WebView native library")
                    target = webview / "lib/arm64" / name
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with package.open(member) as source, target.open("wb") as output:
                        shutil.copyfileobj(source, output, length=1024 * 1024)
        dump(system, "/system/bin/app_process64", root / "system/bin/app_process64")
        (root / "system/bin/app_process64").chmod(0o755)
        # MediaCodec and the other android.media boot classes load this JNI
        # library dynamically. app_process64's DT_NEEDED graph cannot discover
        # it; use the real library from the same verified framework image.
        dump(system, "/system/lib64/libmedia_jni.so", root / "system/lib64/libmedia_jni.so")
        graph, preloads = android_art.native_dependencies(root, system, limit=1024)
        download_progress.announce("Adding video and sound support")
        codecs = android_codecs.install(root, system, work)
        # app_process64 lives in /system/bin; give it the same linker section.
        config = root / "linkerconfig/ld.config.txt"
        apexes = sorted(path.name for path in (root / "apex").iterdir()
                        if path.is_dir() and path.name != "com.android.media.swcodec")
        # Preserve the ART bootstrap's single canonical library scope. Each
        # exported identity delegates there, avoiding duplicate VM globals.
        paths = ["/apex/com.android.runtime/lib64/bionic"]
        paths += [f"/apex/{name}/lib64" for name in apexes
                  if (root / "apex" / name / "lib64").is_dir()]
        paths += ["/system/lib64", "/vendor/lib64/hw"]
        codec_paths = [paths[0], "/apex/com.android.media.swcodec/lib64", "/vendor/lib64/hw", "/vendor/lib64"]
        codec_links = android_codecs.required_native_libraries(root / "apex/com.android.media.swcodec/apex_manifest.pb")
        bionic = sorted(path.name for path in (root / paths[0].lstrip("/")).glob("*.so"))
        config.write_text("dir.codec2 = /apex/com.android.media.swcodec/bin\n" +
                          framework_linker_configuration(apexes, paths) +
                          android_codecs.linker_section(codec_paths, paths[1:], codec_links, bionic))
        download_progress.announce("Checking the copied Android files")
        files = android_art.inventory(root)
        metadata = {"schema_version": SCHEMA,
                    "purpose": "Android framework on guest ART; system services and Activity display not implemented",
                    "image_sha256": IMAGE_SHA256,
                    "environment": environment(primary, mainline), "files": files,
                    "native_dependencies": graph, "public_preloads": preloads, "codecs": codecs}
        (root / "bifrost-framework.json").write_text(json.dumps(metadata, indent=2) + "\n")
        root.rename(destination)
    return metadata


# Optional checkout experiment. Keep the verified image and its boot jars
# intact. ART resolves UriCodec from the earlier jar when compiling both
# parts of the boot image and when starting an app with the same classpath.
URI_SOURCE = ("https://raw.githubusercontent.com/aosp-mirror/platform_frameworks_base/"
              "android-15.0.0_r1/core/java/android/net/UriCodec.java")
URI_SHA256 = "19ed9a4c5fc0c1ab322cc91c09e80c8b99e1637b00ae0a2b648afd76d2c50f78"
URI_JAR = "/system/framework/framework-uri.jar"
URI_FAST_PATH = """        // Bifrost modification: one ASCII byte is a complete UTF-8 sequence.
        // Keep multi-byte runs, malformed UTF-8 and other charsets on the original path.
        if (byteBuffer.position() == 1 && byteBuffer.get(0) >= 0
                && decoder.charset() == java.nio.charset.StandardCharsets.UTF_8) {
            builder.append((char) byteBuffer.get(0));
            byteBuffer.clear();
            return;
        }
"""


def uri_framework_path(stock):
    # A separate generation also keeps a rebuild from replacing files used
    # by a running session. No compilation on the launch path.
    if installed_tree(stock):
        raise ValueError("The experimental URI framework requires a source checkout")
    key = digest(stock / "bifrost-framework.json") + "-" + digest(Path(__file__))
    return stock.parent.parent / "android-framework-uri" / key / "rootfs"


def managed_framework(stock):
    if os.environ.get("BIFROST_ANDROID_URI") != "1":
        return stock
    root = uri_framework_path(stock)
    if not (root / "bifrost-framework.json").is_file():
        raise ValueError("Build the URI framework first: python3 Tools/Android/android_framework.py --build-uri")
    metadata = existing_metadata(root)
    jars = metadata.get("environment", {}).get("BOOTCLASSPATH", "").split(":")
    if metadata.get("uri_source") != URI_SHA256 or URI_JAR not in jars:
        raise ValueError("Unexpected URI framework manifest")
    return root


def build_uri_jar(work, root):
    source = work.parent.parent / (URI_SHA256 + ".java")
    check = download_progress.sha256_check(URI_SHA256, "Android UriCodec")
    if not source.exists():
        download_progress.fetch(URI_SOURCE, source, "Android UriCodec", 65536, check=check)
    check(source)
    # The pinned source retains the Android license header and all error
    # handling. Insert before the first flip, when the pending bytes are known.
    original = source.read_text(encoding="utf-8")
    java = work / "UriCodec.java"
    marker = "        byteBuffer.flip();"
    java.write_text(original.replace(marker, URI_FAST_PATH + marker, 1), encoding="utf-8")
    tools = ROOT / "Tools/android-tools"
    def host_tool(name):
        return subprocess.check_output(["bash", str(ROOT / "Scripts/Setup/find-host-tools.sh"),
                                        "--where", name], text=True).strip()

    subprocess.run([host_tool("javac"), "--release", "8", "-d", str(work), str(java)], check=True)
    jar = root / URI_JAR[1:]
    subprocess.run([host_tool("java"), "-cp", str(tools / "d8.jar"), "com.android.tools.r8.D8", "--min-api", "34",
                    "--lib", str(tools / "android.jar"), "--output", str(jar),
                    str(work / "android/net/UriCodec.class")], check=True)
    jar.chmod(0o444)


def compile_uri_boot(root, guest, emu):
    env = {k: v for k, v in os.environ.items() if not k.startswith("BIFROST_")}
    env["BIFROST_GUEST_ENV"] = ";".join(f"{k}={v}" for k, v in guest.items())

    def run(tool, *args):
        result = subprocess.run([str(emu), "--android-runtime", "--rootfs", str(root),
                                 "/apex/com.android.art/bin/" + tool, *args],
                                env=env, capture_output=True, timeout=900)
        if result.returncode:
            raise ValueError(f"{tool} failed ({result.returncode}): " +
                             result.stderr.decode(errors="replace")[-2000:])

    tmp = root / "data/local/tmp"
    tmp.mkdir(parents=True)
    (tmp / "uri.txt").write_text("Landroid/net/UriCodec;\nHLandroid/net/UriCodec;->*\n")
    (tmp / "uri.prof").touch()
    run("profman", "--create-profile-from=/data/local/tmp/uri.txt", "--output-profile-type=boot",
        "--apk=" + URI_JAR, "--dex-location=" + URI_JAR, "--reference-profile-file=/data/local/tmp/uri.prof")
    primary = guest["DEX2OATBOOTCLASSPATH"].split(":")
    extension = guest["BOOTCLASSPATH"].split(":")[len(primary):]
    common = ["--image=/system/framework/arm64/boot.art", "--oat-file=/system/framework/arm64/boot.oat",
              "--instruction-set=arm64", "--compiler-filter=speed-profile", "--profile-file=/system/etc/boot-image.prof",
              "--runtime-arg", "-Xms64m", "--runtime-arg", "-Xmx512m", "--runtime-arg", "-Xuse-stderr-logger",
              "--image-format=lz4", f"-j{min(6, os.cpu_count() or 1)}"]
    run("dex2oat64", *common, "--base=0x70000000", "--multi-image", "--profile-file=/data/local/tmp/uri.prof",
        "--profile-file=/apex/com.android.art/etc/boot-image.prof", "--dirty-image-objects=/system/etc/dirty-image-objects",
        *("--dex-file=" + jar for jar in primary))
    # ART derives the single extension's filename from its first jar.
    run("dex2oat64", *common, "--single-image", "--boot-image=/system/framework/boot.art",
        "--runtime-arg", "-Xbootclasspath:" + guest["BOOTCLASSPATH"], *("--dex-file=" + jar for jar in extension))
    shutil.rmtree(root / "data")


def build_uri_framework(stock, art_root, archive):
    target = uri_framework_path(stock)
    if target.exists():
        install(target, art_root)
        return target
    if not (ROOT / "bifrost-emu").is_file():
        raise ValueError("Build bifrost-emu before compiling the URI framework")
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".uri-", dir=target.parent) as directory:
        work = Path(directory)
        root = work / "rootfs"
        shutil.copytree(stock, root, symlinks=True)
        manifest = root / "bifrost-framework.json"
        metadata = json.loads(manifest.read_text())
        primary, mainline = boot_classpaths(root)
        if URI_JAR in primary or not mainline:
            raise ValueError("Expected the stock Android 15 boot classpath")
        primary.insert(primary.index("/system/framework/framework.jar"), URI_JAR)
        metadata["environment"] = environment(primary, mainline)
        metadata["uri_source"] = URI_SHA256
        build_uri_jar(work, root)
        image, _ = extract_system(image_archive(archive), work)
        for name in ("boot-image.prof", "dirty-image-objects"):
            dump(image, "/system/etc/" + name, root / "system/etc" / name)
        framework = root / "system/framework"
        arm = framework / "arm64"
        expected = {p.name for p in arm.iterdir()}
        for path in (*arm.glob("boot*"), *framework.glob("boot*.vdex")):
            path.unlink()
        print("Compiling the Android URI boot image and its mainline extension", flush=True)
        compile_uri_boot(root, metadata["environment"], ROOT / "bifrost-emu")
        for name in expected | {"boot-framework-uri." + ext for ext in ("art", "oat", "vdex")}:
            if not (arm / name).is_file() or not (arm / name).stat().st_size:
                raise ValueError("Missing rebuilt boot component: " + name)
        manifest.unlink()
        metadata["files"] = android_art.inventory(root)
        manifest.write_text(json.dumps(metadata, indent=2) + "\n")
        root.rename(target)
    return target


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--destination", type=Path, default=ROOT / "build/android-framework/rootfs")
    parser.add_argument("--art-root", type=Path, default=ROOT / "build/android-art/rootfs")
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--replace-obsolete", action="store_true",
                        help="delete an existing tree whose manifest is from another format, image or codec adapters, "
                             "then provision it again (also the ART tree it is built on)")
    parser.add_argument("--build-uri", action="store_true",
                        help="build a separate experimental Android 15 URI boot image for this checkout")
    args = parser.parse_args()
    try:
        metadata = install(args.destination, args.art_root, args.archive, args.replace_obsolete)
        print(f"Verified framework runtime: {args.destination} ({len(metadata['files'])} files)")
        if args.build_uri:
            print("URI framework:", build_uri_framework(args.destination, args.art_root, args.archive))
    except (OSError, ValueError, subprocess.SubprocessError, zipfile.BadZipFile) as error:
        parser.exit(1, f"android-framework: {error}\n")
