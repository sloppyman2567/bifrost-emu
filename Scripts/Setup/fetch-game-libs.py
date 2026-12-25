#!/usr/bin/env python3
"""Install the AArch64 shared libraries that games, or one program, need into a guest rootfs.

Usage: fetch-game-libs.py ROOTFS [--suite trixie] [--mirror URL] [--list | --check]
       fetch-game-libs.py ROOTFS --library SONAME [--library SONAME ...]

Downloads pinned Debian arm64 packages (OpenAL, SDL2_ttf, Vorbis, libpng, libjpeg, libcurl, ...)
and their dependencies, and unpacks only their shared libraries into ROOTFS/usr/lib. Nothing is
shipped with bifrost-emu and no game data is fetched.

Trust chain: the suite's Release file (over HTTPS) gives the SHA-256 of Packages.xz, which gives the
SHA-256 and size of every .deb; each download is checked against it. The Release signature is not
verified (no gpg is required), so this relies on HTTPS to the mirror.

Libraries that bifrost-emu serves from the host (audio, GL, windowing: ALSA, PulseAudio, SDL2, Mesa,
X11, Wayland, ...) and the C runtime already in the rootfs are never installed: a real copy would
shadow the host-backed one. The install fails if a package needs a newer glibc than the rootfs has.

Run on a rootfs that already has game libraries, it only replaces what changed. --check downloads no
packages: it compares ROOTFS/etc/bifrost-game-libs.txt with the suite's current index and exits 0 when
the install is up to date, 3 when it is missing or stale.

--library adds the packages that hold the named libraries, and what those need, to what is there. Debian's Contents
index, checked like Packages.xz, tells which package that is. They are recorded in ROOTFS/etc/bifrost-program-libs.txt.
Exits 4 when some of the libraries could not be added; the others are.
"""
import argparse
import concurrent.futures
import hashlib
import io
import lzma
import gzip
import os
import re
import sys
import tarfile
import urllib.request

# What games link against directly; their dependencies are resolved from the package index.
ROOT_PACKAGES = [
    "libopenal1", "libsdl2-ttf-2.0-0", "libvorbisfile3", "libvorbis0a", "libogg0",
    "libpng16-16t64", "libjpeg62-turbo", "libcurl4t64", "libopenhmd0", "libfreetype6",
    "libsdl2-image-2.0-0", "libsdl2-mixer-2.0-0", "libsndfile1", "libopus0", "libopusfile0", "libmpg123-0t64",
    "libwebp7", "libsqlite3-0", "libxml2", "libtiff6",
]

# Never installed: the C runtime is the rootfs's own, the host's graphics, sound and windows come through thunks, and
# packages without libraries.
NEVER = (r"libc6|libc-bin|libgcc-s1|libstdc\+\+6|gcc-.*-base|libasound2.*|libpulse.*|libsdl2-2\.0-0|libsdl2-[0-9].*|"
         r"libsdl2-compat.*|libgl1.*|libglx.*|libglvnd.*|libegl.*|libgles.*|libgbm.*|libvulkan.*|libx11.*|libwayland.*|"
         r"debconf.*|cdebconf.*|dpkg|perl-base|ca-certificates|openssl")
HOST_BACKED = re.compile(rf"^({NEVER})$")
# Dependencies the libraries for games do without. A program that names one itself gets it (--library).
EXCLUDED = re.compile(rf"^({NEVER}|pulseaudio.*|libpipewire.*|libsndio.*|libjack.*|libportaudio.*|libdrm.*|libxcb.*|"
                      r"libxau.*|libxdmcp.*|libdbus.*|libsystemd.*|libudev.*)$")
LIBRARY_DIRECTORIES = ("lib", "lib64", "usr/lib", "usr/lib64", "usr/lib/aarch64-linux-gnu")

CHUNK = 1 << 20
DOWNLOADS = 6  # at once


def fetch(url, timeout=120):
    with urllib.request.urlopen(url, timeout=timeout) as response:
        return response.read()


def parse_packages(text):
    packages, provides = {}, {}
    for stanza in text.split("\n\n"):
        fields, key = {}, None
        for line in stanza.split("\n"):
            if line.startswith((" ", "\t")) and key:
                fields[key] += "\n" + line.strip()
            elif ":" in line:
                key, value = line.split(":", 1)
                fields[key] = value.strip()
        name = fields.get("Package")
        if not name:
            continue
        packages[name] = fields
        for clause in fields.get("Provides", "").split(","):
            virtual = clause.strip().split(" ")[0]
            if virtual:
                provides.setdefault(virtual, []).append(name)
    return packages, provides


def version_tuple(text):
    return tuple(int(part) for part in re.findall(r"\d+", text)[:3])


def rootfs_glibc_version(rootfs):
    for relative in ("lib/libc.so.6", "lib64/libc.so.6", "usr/lib/libc.so.6"):
        path = os.path.join(rootfs, relative)
        if os.path.isfile(path):
            with open(path, "rb") as f:
                match = re.search(rb"release version (\d+\.\d+)", f.read())
            if match:
                return match.group(1).decode()
    return None


def clause_names(clause):
    """Package names of one 'a (>= 1) | b' alternatives clause."""
    return [re.sub(r"[ (:].*", "", alternative.strip()) for alternative in clause.split("|")]


def resolve(roots, packages, provides, log, excluded=EXCLUDED):
    chosen, queue = {}, list(roots)
    while queue:
        name = queue.pop()
        if name in chosen:
            continue
        if name not in packages:
            sys.exit(f"error: package {name} is not in the suite's index")
        chosen[name] = packages[name]
        for clause in packages[name].get("Depends", "").split(","):
            if not clause.strip():
                continue
            allowed = [d for d in clause_names(clause) if not excluded.match(d)]
            if not allowed:
                log(f"  skip {clause.strip()} (provided by the rootfs or the host)")
                continue
            candidates = []
            for dependency in allowed:
                candidates += [dependency] if dependency in packages else provides.get(dependency, [])
            if not candidates:
                log(f"  skip {clause.strip()} (not in the index)")
                continue
            queue.append(candidates[0])
    return chosen


def fetch_checked(mirror, suite, release, path):
    """A file of the suite, checked against its entry in the Release file."""
    entry = re.search(rf"^ ([0-9a-f]{{64}})\s+(\d+)\s+{re.escape(path)}$", release, re.M)
    if not entry:
        sys.exit(f"error: no {path} in the {suite} Release file")
    data = fetch(f"{mirror}/dists/{suite}/{path}", timeout=300)
    if hashlib.sha256(data).hexdigest() != entry.group(1) or len(data) != int(entry.group(2)):
        sys.exit(f"error: {path.rsplit('/', 1)[-1]} does not match the hash in the Release file")
    return data


def packages_with(sonames, contents, packages):
    """{soname: package} from a gzip-compressed Contents index, for the names it has."""
    wanted = {f"{directory}/aarch64-linux-gnu/{name}": name for name in sonames for directory in ("usr/lib", "lib")}
    found = {}
    with gzip.open(io.BytesIO(contents), "rt", encoding="utf-8", errors="replace") as lines:
        for line in lines:
            path, _, owners = line.rstrip().rpartition(" ")
            name = wanted.get(path.rstrip())
            if name is None or name in found:
                continue
            # "libs/libfoo1,oldlibs/libfoo-compat": a real package before a transitional one.
            owners = sorted(owners.split(","), key=lambda owner: "oldlibs/" in owner)
            package = next((o.rsplit("/", 1)[-1] for o in owners if o.rsplit("/", 1)[-1] in packages), None)
            if package:
                found[name] = package
    return found


def read_manifest(path):
    """{package: (version, sha256)} of a list written by write_manifest."""
    if not os.path.isfile(path):
        return {}
    with open(path) as f:
        rows = [line.split() for line in f if not line.startswith("#")]
    return {row[0]: (row[1], row[2]) for row in rows if len(row) == 3}


def write_manifest(path, title, rows):
    with open(path + ".tmp", "w") as f:
        f.write(f"# {title}\n" + "".join(f"{name} {version} {digest}\n" for name, (version, digest) in sorted(rows.items())))
    os.replace(path + ".tmp", path)


def download(mirror, name, fields):
    deb = fetch(f"{mirror}/{fields['Filename']}", timeout=300)
    if len(deb) != int(fields["Size"]) or hashlib.sha256(deb).hexdigest() != fields["SHA256"]:
        sys.exit(f"error: {name} does not match the package index (size or SHA-256)")
    return deb


def check_glibc(chosen, rootfs, glibc):
    have = version_tuple(glibc)
    for name, fields in sorted(chosen.items()):
        for match in re.finditer(r"libc6 \(>= ([\d.]+)", fields.get("Depends", "")):
            if version_tuple(match.group(1)) > have:
                sys.exit(f"error: {name} needs glibc >= {match.group(1)} but the rootfs has {glibc}; "
                         f"use an older --suite")


def read_ar(data):
    """Members of an ar archive (.deb) as {name: bytes}."""
    if data[:8] != b"!<arch>\n":
        raise ValueError("not an ar archive")
    members, offset = {}, 8
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]
        name = header[:16].decode().strip().rstrip("/")
        size = int(header[48:58].decode())
        members[name] = data[offset + 60:offset + 60 + size]
        offset += 60 + size + (size & 1)
    return members


def unpack_libraries(deb, rootfs):
    members = read_ar(deb)
    name = next((n for n in members if n.startswith("data.tar")), None)
    if name is None:
        raise ValueError("no data.tar in package")
    blob = members[name]
    if name.endswith(".xz"):
        blob = lzma.decompress(blob)
    elif name.endswith(".gz"):
        blob = gzip.decompress(blob)
    elif not name.endswith(".tar"):
        raise ValueError(f"unsupported package compression {name}")
    destination = os.path.join(rootfs, "usr", "lib")
    written = []
    with tarfile.open(fileobj=io.BytesIO(blob)) as tar:
        for member in tar:
            # Only shared libraries: (usr/)lib/aarch64-linux-gnu/..., flattened into usr/lib.
            match = re.match(r"^\./?(?:usr/)?lib/aarch64-linux-gnu/(.+)$", "./" + member.name.lstrip("./"))
            if not match or member.isdir() or "pkgconfig" in match.group(1):
                continue
            relative = os.path.normpath(match.group(1))
            if relative.startswith("..") or os.path.isabs(relative):
                continue
            target = os.path.join(destination, relative)
            os.makedirs(os.path.dirname(target), exist_ok=True)
            # Written beside its place and renamed: a program that uses the old file keeps it.
            fresh = target + ".bifrost-new"
            if os.path.lexists(fresh):
                os.remove(fresh)
            if member.issym():
                link = member.linkname
                resolved = os.path.normpath(os.path.join(os.path.dirname(relative), link))
                if os.path.isabs(link) or resolved.startswith(".."):
                    continue  # a link out of the library directory
                os.symlink(link, fresh)
            elif member.isreg():
                with tar.extractfile(member) as source, open(fresh, "wb") as out:
                    while True:
                        chunk = source.read(CHUNK)
                        if not chunk:
                            break
                        out.write(chunk)
                os.chmod(fresh, 0o755 if member.mode & 0o111 else 0o644)
            else:
                continue
            os.replace(fresh, target)
            written.append(relative)
    return written


def add_libraries(args, rootfs, glibc, release, packages, provides):
    """--library: returns the exit status."""
    missing = [name for name in dict.fromkeys(args.library)
               if not any(os.path.exists(os.path.join(rootfs, directory, name)) for directory in LIBRARY_DIRECTORIES)]
    if not missing:
        print("the libraries are installed already")
        return 0
    owners = packages_with(missing, fetch_checked(args.mirror, args.suite, release, "main/Contents-arm64.gz"), packages)
    from_host = [name for name in missing if name in owners and HOST_BACKED.match(owners[name])]
    unknown = [name for name in missing if name not in owners]
    chosen = resolve([package for name, package in owners.items() if name not in from_host], packages, provides,
                     lambda text: None, HOST_BACKED)
    check_glibc(chosen, rootfs, glibc)
    manifest_path = os.path.join(rootfs, "etc", "bifrost-program-libs.txt")
    added = read_manifest(manifest_path)
    present = {**read_manifest(os.path.join(rootfs, "etc", "bifrost-game-libs.txt")), **added}
    new = [name for name in sorted(chosen) if present.get(name, ("", ""))[1] != chosen[name]["SHA256"]]
    # Everything is downloaded and checked before the first file changes.
    if new:
        megabytes = sum(int(chosen[name]["Size"]) for name in new) / 1e6
        print(f"Downloading {len(new)} package{'s' * (len(new) != 1)} ({megabytes:.1f} MB)...", flush=True)
    with concurrent.futures.ThreadPoolExecutor(DOWNLOADS) as pool:
        debs = dict(zip(new, pool.map(lambda name: download(args.mirror, name, chosen[name]), new)))
    for name in new:
        unpack_libraries(debs[name], rootfs)
        added[name] = (chosen[name]["Version"], chosen[name]["SHA256"])
    if new:
        write_manifest(manifest_path, f"Debian {args.suite} arm64 packages added for programs by fetch-game-libs.py --library", added)
    for name in from_host:
        print(f"not added: {name} belongs to the graphics, sound or window system. bifrost-emu uses your PC's for that and "
              "doesn't offer this part", file=sys.stderr)
    for name in unknown:
        print(f"not added: Debian {args.suite} has no {name}. Look for it with the program itself, or use a newer version of it",
              file=sys.stderr)
    if new:
        print("The others were added." if from_host or unknown else "Libraries added.")
    return 4 if from_host or unknown else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("rootfs")
    parser.add_argument("--suite", default="trixie", help="Debian suite to take packages from (default: %(default)s)")
    parser.add_argument("--mirror", default="https://deb.debian.org/debian")
    parser.add_argument("--list", action="store_true", help="resolve and print the packages, download nothing")
    parser.add_argument("--check", action="store_true",
                        help="report whether ROOTFS's game libraries match the suite (exit 0 current, 3 not)")
    parser.add_argument("--library", action="append", metavar="SONAME", help="add the package with this library")
    args = parser.parse_args()

    rootfs = os.path.abspath(args.rootfs)
    glibc = rootfs_glibc_version(rootfs)
    if not glibc:
        sys.exit(f"error: {rootfs} has no glibc libc.so.6 (build the rootfs first)")
    log = (lambda text: None) if not args.list else print

    release = fetch(f"{args.mirror}/dists/{args.suite}/Release").decode()
    packed = fetch_checked(args.mirror, args.suite, release, "main/binary-arm64/Packages.xz")
    packages, provides = parse_packages(lzma.decompress(packed).decode())
    if args.library:
        return add_libraries(args, rootfs, glibc, release, packages, provides)

    chosen = resolve(ROOT_PACKAGES, packages, provides, log)
    check_glibc(chosen, rootfs, glibc)
    if args.list:
        for name in sorted(chosen):
            print(f"{name} {chosen[name]['Version']}")
        return 0

    manifest_path = os.path.join(rootfs, "etc", "bifrost-game-libs.txt")
    installed = {name: digest for name, (_, digest) in read_manifest(manifest_path).items()}
    wanted = {name: chosen[name]["SHA256"] for name in chosen}
    if args.check:
        added, changed, removed = (sorted(wanted.keys() - installed.keys()),
                                   sorted(n for n in wanted.keys() & installed.keys() if wanted[n] != installed[n]),
                                   sorted(installed.keys() - wanted.keys()))
        if not (added or changed or removed):
            print(f"game libraries up to date ({len(wanted)} packages)")
            return 0
        print(f"game libraries need an update: {len(added)} new, {len(changed)} changed, {len(removed)} dropped")
        return 3

    for name in sorted(chosen):
        fields = chosen[name]
        if installed.get(name) == fields["SHA256"]:
            print(f"  {name} {fields['Version']}: up to date")
            continue
        files = unpack_libraries(download(args.mirror, name, fields), rootfs)
        print(f"  {name} {fields['Version']}: {len(files)} library files")
    write_manifest(manifest_path, f"Debian {args.suite} arm64 packages unpacked by fetch-game-libs.py",
                   {name: (fields["Version"], fields["SHA256"]) for name, fields in chosen.items()})
    return 0


if __name__ == "__main__":
    sys.exit(main())
