"""Install the pinned image's real Codec2 services and a narrow store adapter.

This prepares immutable runtime inputs. A realm separately selects enabled
components from host decode probes and owns all service processes.
"""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET

from android_media import ROOT, IMAGE_SHA256, LIBRARY, dump, needed
from android_guest_dependencies import prepare_headers
import android_art

SOURCES = ("codec2_store.c", "codec2_store.S", "media_resource.c", "media_log.c")
COMPONENTS = {"avc": "c2.goldfish.h264.decoder", "hevc": "c2.goldfish.hevc.decoder",
              "vp8": "c2.goldfish.vp8.decoder", "vp9": "c2.goldfish.vp9.decoder"}


def fingerprint():
    digest = hashlib.sha256(Path(__file__).read_bytes())
    for name in SOURCES:
        digest.update((ROOT / "Guest/Android/Launchers" / name).read_bytes())
    digest.update((ROOT / "Tests/Unit/android_bionic_start.S").read_bytes())
    return digest.hexdigest()


# The two guest programs every framework gets, built where clang and lld are and shipped by the installer AppImage, so
# installing from it needs neither: they depend only on their sources and on the pinned image's libraries they link.
PREBUILT = ROOT / "build/android-codec-adapters"
PREBUILT_FILES = ("system/lib64/libbifrost-media-log.so", "system/bin/bifrost-media-resource")


def file_sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def take_prebuilt(root):
    """Copy the prebuilt programs into `root` when they were built from these sources and this image; False when there
    are none for them (the caller compiles them)."""
    try:
        record = json.loads((PREBUILT / "prebuilt.json").read_text())
    except (OSError, ValueError):
        return False
    if record.get("adapter_fingerprint") != fingerprint() or record.get("image_sha256") != IMAGE_SHA256:
        return False
    for name in PREBUILT_FILES:
        source = PREBUILT / name
        if source.is_symlink() or not source.is_file() or file_sha256(source) != record.get("files", {}).get(name):
            raise ValueError(f"Modified prebuilt codec adapter: {name}")
        target = root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    return True


def save_prebuilt(framework, destination=PREBUILT):
    """Keep a provisioned framework's two programs for take_prebuilt, if that framework is current."""
    metadata = json.loads((framework / "bifrost-framework.json").read_text())
    if metadata.get("image_sha256") != IMAGE_SHA256 or metadata.get("codecs", {}).get("adapter_fingerprint") != fingerprint():
        raise ValueError(f"{framework} is not current; run Tools/Android/android_framework.py --replace-obsolete first")
    files = {}
    for name in PREBUILT_FILES:
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(framework / name, target)
        files[name] = file_sha256(target)
    (destination / "prebuilt.json").write_text(json.dumps(
        {"adapter_fingerprint": fingerprint(), "image_sha256": IMAGE_SHA256, "files": files}, sort_keys=True) + "\n")


def install(root, system, work):
    """Called after platform dependency closure, before private APEX insertion."""
    vendor = work / "partitions/vendor.img"
    # Two decoders are possible. The emulator's host bridge (goldfish codec2
    # store) and the catalog that advertises it come from the vendor image of
    # the AOSP SDK image; a LineageOS image has no vendor partition, and its own
    # swcodec APEX carries the soft decoders instead. Those run as the stock
    # "software" store, decoded in emulated ARM64 rather than on the host GPU,
    # so video stays available without any Google-only partition.
    host_bridge = vendor.is_file()
    for name in ("libresourcemanagerservice.so", "libmediaplayerservice.so"):
        dump(system, "/system/lib64/" + name, root / "system/lib64" / name)
    # Resolve the media server's libraries in the app/system scope before adding the
    # private codec APEX. Its libstagefright_foundation ABI is different.
    graph, _ = android_art.native_dependencies(root, system, limit=1024)
    android_art.unpack_apex(system, "media.swcodec", "capex", work, root)
    if host_bridge:
        libraries = ["libgoldfish_codec2_store.so", "libcodec2_goldfish_common.so"]
        libraries += ["libcodec2_goldfish_" + codec + "dec.so" for codec in COMPONENTS]
        for name in libraries:
            dump(vendor, "/lib64/" + name, root / "vendor/lib64" / name)
    # Vendor codecs are loaded ONLY in the codec daemon's private namespace;
    # they legitimately consume private libvpx and Codec2 libraries there.
    known = {path.name for path in root.rglob("*.so") if path.is_file()}
    queue = list((root / "apex/com.android.media.swcodec").rglob("*.so"))
    queue += list((root / "vendor/lib64").glob("*.so"))
    queue += [root / "apex/com.android.media.swcodec/bin/mediaswcodec"]
    while queue:
        path = queue.pop()
        dependencies = needed(path)
        graph[str(path.relative_to(root))] = dependencies
        for name in dependencies:
            if not LIBRARY.fullmatch(name):
                raise ValueError("Invalid codec dependency")
            if name not in known:
                target = root / "system/lib64" / name
                dump(system, "/system/lib64/" + name, target)
                known.add(name)
                queue.append(target)
    if host_bridge or not take_prebuilt(root):
        source = ROOT / "Guest/Android/Launchers"
        bionic = root / "apex/com.android.runtime/lib64/bionic"
        headers = prepare_headers(work / "codec-headers")
        common = ["clang", "--target=aarch64-linux-android35", "-fuse-ld=lld", "-nostdlib",
                  "-O2", "-Wl,-z,max-page-size=16384", *headers]
        subprocess.run(common + ["-shared", "-fPIC", "-Wl,-z,defs", str(source / "media_log.c"),
                       str(root / "system/lib64/liblog.so"), str(bionic / "libc.so"),
                       "-o", str(root / "system/lib64/libbifrost-media-log.so")], check=True)
        if host_bridge:
            subprocess.run(common + ["-shared", "-fPIC", "-Wl,-z,defs",
                           str(source / "codec2_store.c"), str(source / "codec2_store.S"),
                           str(root / "vendor/lib64/libgoldfish_codec2_store.so"),
                           str(bionic / "libc.so"), str(bionic / "libdl.so"),
                           "-o", str(root / "system/lib64/libbifrost-codec2-store.so")], check=True)
        subprocess.run(common + ["-fPIE", "-pie", "-Wl,--dynamic-linker=/system/bin/linker64",
                       "-Wl,--allow-shlib-undefined", str(ROOT / "Tests/Unit/android_bionic_start.S"),
                       str(source / "media_resource.c"),
                       str(root / "system/lib64/libresourcemanagerservice.so"),
                       str(root / "system/lib64/libmediaplayerservice.so"),
                       str(root / "system/lib64/libbinder_ndk.so"), str(bionic / "libc.so"),
                       "-o", str(root / "system/bin/bifrost-media-resource")], check=True)
    if host_bridge:
        # Keep the image's codec limits, but omit reference-emulator measurements,
        # OMX entries (no OMX service), and unvalidated adaptive-playback promises.
        original = work / "goldfish-media-codecs.xml"
        dump(vendor, "/etc/media_codecs_google_video.xml", original)
        codecs = ET.Element("MediaCodecs")
        decoders = ET.SubElement(codecs, "Decoders")
        for codec in ET.parse(original).iter("MediaCodec"):
            if codec.get("name") not in COMPONENTS.values():
                continue
            for child in list(codec):
                if child.tag != "Limit" or child.get("name") not in ("size", "alignment", "bitrate"):
                    codec.remove(child)
            # Native C2 size interfaces accept even dimensions from 2 through 4096.
            for limit in codec.findall("Limit"):
                if limit.get("name") == "size":
                    limit.set("min", "2x2")
            # Auto routing includes CPU fallback. Do not classify this mixed host
            # component as guaranteed hardware acceleration in MediaCodecInfo.
            ET.SubElement(codec, "Attribute", name="software-codec")
            decoders.append(codec)
        if len(decoders) != 4:
            raise ValueError("Unexpected pinned host codec catalog")
        config = root / "vendor/etc/media_codecs.xml"
        config.parent.mkdir(parents=True, exist_ok=True)
        ET.indent(codecs)
        config.write_bytes(ET.tostring(codecs, encoding="utf-8", xml_declaration=True) + b"\n")
    return {"adapter_fingerprint": fingerprint(), "native_dependencies": graph,
            "components": COMPONENTS if host_bridge else {}, "stock_store": "software"}


def required_native_libraries(manifest):
    """requireNativeLibs (field 8 of system/apex/proto/apex_manifest.proto) of an APEX's apex_manifest.pb: the
    platform libraries the APEX links against. Entries naming a namespace (":sphal") are left out."""
    data, offset, names = manifest.read_bytes(), 0, []

    def varint():
        nonlocal offset
        value = shift = 0
        while True:
            byte = data[offset]
            offset += 1
            value |= (byte & 0x7f) << shift
            shift += 7
            if byte < 0x80:
                return value
    while offset < len(data):
        key = varint()
        field, wire = key >> 3, key & 7
        if wire == 0:
            varint()
        elif wire == 2:
            length = varint()
            value, offset = data[offset:offset + length], offset + length
            if field == 8 and not value.startswith(b":"):
                names.append(value.decode())
        elif wire in (1, 5):
            offset += 8 if wire == 1 else 4
        else:
            raise ValueError("Unsupported APEX manifest encoding")
    if not names or not all(LIBRARY.fullmatch(name) for name in names):
        raise ValueError("Unexpected codec APEX requirements")
    return names


def linker_section(apex_paths, system_paths, shared_libraries, bionic_libraries):
    """The codec daemon's namespaces, as linkerconfig gives an APEX on a device: the codec APEX alone, taking only its
    requireNativeLibs from a system namespace. The linker searches a namespace's own paths before its links, so
    /system/lib64 stays out of the APEX's: in one flat namespace a platform library (libmediandk's libmedia) bound to
    the APEX's private libstagefright_foundation, which lacks the platform ABI. For the same reason the bionic
    directory stays out of the system namespace, which links back for bionic instead: a second libdl would hold no
    CFI shadow (the linker hands it to the first), and a CFI-checked platform library (libstagefright) faults."""
    return ("\n[codec2]\nadditional.namespaces = system\n"
            "namespace.default.isolated = true\n"
            "namespace.default.visible = true\nnamespace.default.search.paths = " + ":".join(apex_paths) + "\n"
            "namespace.default.permitted.paths = /apex:/system:/vendor\n"
            "namespace.default.links = system\n"
            "namespace.default.link.system.shared_libs = " + ":".join(shared_libraries) + "\n"
            "namespace.system.isolated = true\n"
            "namespace.system.search.paths = " + ":".join(system_paths) + "\n"
            "namespace.system.permitted.paths = /apex:/system:/vendor\n"
            "namespace.system.links = default\n"
            "namespace.system.link.default.shared_libs = " + ":".join(bionic_libraries) + "\n")


def main():
    parser = argparse.ArgumentParser(description="Keep the codec adapters of a provisioned framework for the AppImage.")
    parser.add_argument("--save-prebuilt", action="store_true", required=True,
                        help=f"copy them from build/android-framework/rootfs to {PREBUILT.relative_to(ROOT)}")
    parser.parse_args()
    try:
        save_prebuilt(ROOT / "build/android-framework/rootfs")
    except (OSError, ValueError) as error:
        sys.exit(f"error: {error}")
    print(f"Saved the codec adapters in {PREBUILT}")


if __name__ == "__main__":
    main()
