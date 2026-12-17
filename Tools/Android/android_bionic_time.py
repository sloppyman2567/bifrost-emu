"""Build, verify and copy the optional arm64 Android time conversion component.

The only accepted bytes are those of the reviewed build and its notices.
Never download a library, patch an installed image or run a guest to provision it.
"""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = Path(__file__).resolve().with_name("BionicTime")
COMPONENT = Path("build/android-bionic-time")
PATCH_SHA256 = "4a33697b78bc2395d8a84c25965ee5b58d8be12f42e6f4527d0edfdaaab49e91"
CONTROL_SHA256 = "23332258b1a5277dc08b37bf4ce1d7c52e88bc3df577e8e1412e6729c7a9f3c9"
LIBC_SHA256 = "2777451f041e5bbf2342e126e029d0573a7f984c7d3f8abfd225773f24542a30"
FILES = {"NOTICE": (337994, "9406e307fdc6147fd151690bb54c4866bbc1b7efde11a9fa18f64535ff6a0809"), "libc.so": (1109728, LIBC_SHA256)}
FRAMEWORK_SHA256 = "80dfff63c4b6078246dc9e66cf5419fd4c2e6b9eb0508e99b674e5796873fe4a"
LIBC = "apex/com.android.runtime/lib64/bionic/libc.so"
BASE = {
    LIBC: "960588ef4eea2e0961d7acc12381460cb7df4ff20262410cec396728b1d82c62",
    "apex/com.android.runtime/bin/linker64": "a231f8602ea928a75cc29b799d97cb0f39c4b7165abd705e998936f27fed3853",
    "apex/com.android.tzdata/etc/tz/tzdata": "a33d69cf09ab16ae8ad6e1262f14d15548bd7b5399cd10a27ad8dd919b6e764c",
}


def verify(name, data):
    if (len(data), hashlib.sha256(data).hexdigest()) != FILES[name]:
        raise ValueError(f"invalid inverse-v1 {name}")
    return data


def read_component(directory):
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError("inverse-v1 component not installed")
    payload = {}
    for name, (size, _) in FILES.items():
        path = directory / name
        if path.is_symlink() or not path.is_file() or path.stat().st_size != size:
            raise ValueError(f"missing or invalid inverse-v1 {name}")
        payload[name] = verify(name, path.read_bytes())
    return payload


def notices(top):
    parts = [b"Android 15 Bionic libc (arm64), modified tzcode/localtime.c: Bifrost inverse-v1.\n"
             b"Source patch: Tools/Android/BionicTime/Bionic-inverse-prefix.patch"]
    for name in ("bionic/libc/NOTICE", "external/arm-optimized-routines/LICENSE", "external/scudo/LICENSE",
                 "external/gwp_asan/LICENSE", "external/llvm-libc/LICENSE"):
        parts.append(name.encode() + b"\n" + (top / name).read_bytes())
    parts.append(b"system/core/property_service/libpropertyinfoparser: Copyright (C) 2017 The Android Open Source Project\n"
                 + (ROOT / "LICENSES/Apache-2.0.txt").read_bytes())
    return b"\n\n".join(parts)


def build(top):
    patch = SOURCE / "Bionic-inverse-prefix.patch"
    if hashlib.sha256(patch.read_bytes()).hexdigest() != PATCH_SHA256:
        raise ValueError("unexpected inverse-v1 source patch")
    notice = verify("NOTICE", notices(top))
    with tempfile.TemporaryDirectory(prefix="bionic-time-") as temporary:
        subprocess.run(["bash", str(SOURCE / "build-pair.sh"), str(top.resolve())], cwd=temporary, check=True)
        if hashlib.sha256((Path(temporary) / "stock/libc.so").read_bytes()).hexdigest() != CONTROL_SHA256:
            raise ValueError("unexpected unpatched control")
        return {"NOTICE": notice, "libc.so": verify("libc.so", (Path(temporary) / "prefix/libc.so").read_bytes())}


def publish(directory, payload):
    if directory.is_symlink():
        raise ValueError("refusing redirected component directory")
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as temporary:
        for name in FILES:
            path = Path(temporary) / name
            path.write_bytes(verify(name, payload[name]))
            path.chmod(0o644)
            os.replace(path, directory / name)
    read_component(directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--build", type=Path, metavar="ANDROID_TOP", help="trusted, prepared Android 15 aosp_arm64 tree")
    action.add_argument("--copy-from", type=Path, metavar="DIRECTORY", help="copy an already verified component")
    action.add_argument("--check", action="store_true", help="verify the local component")
    args = parser.parse_args()
    directory = ROOT / COMPONENT
    try:
        if args.check:
            read_component(directory)
        else:
            publish(directory, build(args.build) if args.build else read_component(args.copy_from))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Android time component: {error}\n")
    print(f"Verified inverse-v1 {LIBC_SHA256} in {directory}")


if __name__ == "__main__":
    main()
