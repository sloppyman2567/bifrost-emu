"""Supervise Android service VMs in the calling app's Binder realm: forked by a session Zygote, or fresh."""
import array
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import fcntl
import json
import os
from pathlib import Path
import re
import select
import shutil
import secrets
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time

import android_settings
from android_sessions import BoundedLog, CHILD_LOG_LIMIT, COMPLETED_CHILD_LOGS, HELPER_LOG_LIMIT


URL = re.compile(r'https?://[^\s\x00-\x1f\x7f]{1,2000}\Z')
OPEN_INTERVAL = 1.0
SAME_LINK_WINDOW = 30.0
# Saved files an app may have opened in the desktop's program for them: pictures, video, sound, PDF and plain text. For any
# other kind (a program, a .desktop file, a web page) only the folder opens.
OPENED_FILES = frozenset('png jpg jpeg gif webp avif bmp heic heif mp4 m4v webm mkv mov avi 3gp mp3 m4a ogg oga opus flac wav aac pdf txt'.split())
ACTIVATION = re.compile(r'[\x21-\x7e]{1,512}')
PROCESS_NAME = re.compile(r'[A-Za-z0-9_.:-]{1,63}\Z')
NOTIFICATION_PACKAGE = re.compile(r'[A-Za-z0-9_.]{1,255}\Z')
TRACE_OPTION = '-Dbifrost.apk.trace.dir='
# Shared storage inside an app's root, and the folders MediaStore keeps images in (FrameworkMediaStore).
MEDIA_STORAGE = ('storage', 'emulated', '0')
# The shared-storage folders whose finished files go to the host, with the folder of ~/Bifrost for each and the largest
# file: a limit, because an app can make a file far larger than its disk use.
MEDIA_DIRECTORIES = {'DCIM': ('Pictures', 256 << 20), 'Pictures': ('Pictures', 256 << 20), 'Download': ('Downloads', 16 << 30)}
FICLONE = 0x40049409  # linux/fs.h, _IOW(0x94, 9, int)


def exit_description(code):
    """How a process ended, naming what the number usually means: 127 is the dynamic loader failing before main,
    a negative number is a signal (something outside killed it)."""
    if code < 0:
        try:
            return f"was killed by {signal.Signals(-code).name}"
        except ValueError:
            return f"was killed by signal {-code}"
    if code == 127:
        return "exited with status 127 (the dynamic loader could not start it: a missing or incompatible library)"
    return f"exited with status {code}"


def log_tail(path, start=0, lines=15):
    """The last `lines` lines this start wrote to the broker log (from byte `start`), indented for an error message."""
    try:
        with open(path, "rb") as stream:
            stream.seek(start)
            text = stream.read().decode("utf-8", "replace")
    except OSError:
        return f"  (cannot read {path})"
    tail = text.rstrip().splitlines()[-lines:]
    return "\n".join("  " + line for line in tail) if tail else f"  (no output; full log: {path})"


def home_command(arguments):
    """Parse the supported am start intent; leave unresolved intents as errors."""
    if not isinstance(arguments, list) or not arguments or len(arguments) > 64 \
            or any(not isinstance(a, str) or len(a) > 2048 for a in arguments):
        raise ValueError('Invalid activity command')
    if arguments[0] not in ('start', 'start-activity'):
        raise ValueError('Supported activity command: am start')
    action, categories, user = None, set(), 'current'
    index = 1
    while index < len(arguments):
        option = arguments[index]
        if index + 1 >= len(arguments): raise ValueError('Missing activity option value')
        value = arguments[index + 1]; index += 2
        if option == '-a': action = value
        elif option == '-c': categories.add(value)
        elif option == '--user': user = value
        elif option == '-f':
            flags = int(value, 0)
            if not 0 <= flags <= 0xffffffff: raise ValueError('Invalid intent flags')
        else: raise ValueError('Unsupported activity option: ' + option)
    if user not in ('0', 'current'): raise ValueError('Only Android user 0 is available')
    if action != 'android.intent.action.MAIN' or 'android.intent.category.HOME' not in categories \
            or categories - {'android.intent.category.HOME', 'android.intent.category.DEFAULT'}:
        raise ValueError('Activity intent is not resolved')
    return True


def registered_packages(values):
    """The packages the app process knows, as it registers them for `pm`: a list of name, uid, system and paths."""
    if not isinstance(values, list) or len(values) > 64: raise ValueError('Invalid package list')
    for value in values:
        if not isinstance(value, dict) or not re.fullmatch(r'[A-Za-z0-9_]+(\.[A-Za-z0-9_]+)*', str(value.get('name', ''))) \
                or type(value.get('uid')) is not int or type(value.get('system')) is not bool \
                or not isinstance(value.get('paths'), list) or not value['paths'] \
                or any(not isinstance(path, str) or not path.startswith('/') or '\n' in path for path in value['paths']):
            raise ValueError('Invalid package entry')
    return sorted(values, key=lambda value: value['name'])


def package_command(arguments, packages):
    """`pm list packages` and `pm path`, answered from the packages the app process registered; the rest are errors."""
    if not isinstance(arguments, list) or not arguments or len(arguments) > 64 \
            or any(not isinstance(a, str) or len(a) > 2048 for a in arguments):
        raise ValueError('Invalid package command')
    if packages is None: raise ValueError('The app has not registered its packages')
    listing = arguments[0] == 'list' and arguments[1:2] in (['packages'], ['package'])
    if not listing and arguments[0] != 'path':
        raise ValueError('Supported package commands: pm list packages, pm path')
    names, flags, rest = [], set(), iter(arguments[2 if listing else 1:])
    for option in rest:
        if option == '--user':
            if next(rest, None) not in ('0', 'current', 'all'): raise ValueError('Only Android user 0 is available')
        elif listing and option in ('-f', '-s', '-3', '-U'): flags.add(option)
        elif option.startswith('-'): raise ValueError('Unsupported package option: ' + option)
        else: names.append(option)
    if len(names) > 1 or not listing and not names: raise ValueError('Expected one package name')
    if not listing:
        paths = [path for value in packages if value['name'] == names[0] for path in value['paths']]
        return dict(exit_code=0 if paths else 1, output=''.join(f'package:{path}\n' for path in paths))
    lines = []
    for value in packages:
        if names and names[0] not in value['name'] or '-s' in flags and not value['system'] \
                or '-3' in flags and value['system']:
            continue
        lines.append('package:' + (value['paths'][0] + '=' if '-f' in flags else '') + value['name']
                     + (f" uid:{value['uid']}" if '-U' in flags else '') + '\n')
    return dict(exit_code=0, output=''.join(lines))


def drop_foreign_preloads(environment):
    """Take libraries of another word size out of LD_PRELOAD. Steam names its overlay twice, for 32-bit and for 64-bit programs,
    and every program Asgard starts would say on stderr that it can't load the 32-bit one. Anything else stays."""
    def foreign(name):
        try:
            with open(name, 'rb') as library:
                magic = library.read(5)
        except (OSError, ValueError):
            return False  # a plain name, $LIB or a missing file is the loader's to judge
        return magic[:4] == b'\x7fELF' and magic[4:] != (b'\x02' if sys.maxsize > 2**32 else b'\x01')

    names = [name for name in re.split('[ :]+', environment.get('LD_PRELOAD', '')) if name]
    kept = [name for name in names if not foreign(name)]
    if len(kept) == len(names):
        return
    if kept:
        environment['LD_PRELOAD'] = ':'.join(kept)
    else:
        del environment['LD_PRELOAD']


def open_url(url, last, opener=None, popen=subprocess.Popen, clock=time.monotonic, which=shutil.which, activation=None):
    """Open an http(s) link from a guest app in the host's default browser.

    The app is untrusted: only well-formed http/https URLs (never an option, file, javascript or
    other scheme) are opened, at most one per OPEN_INTERVAL, and the same link again within
    SAME_LINK_WINDOW is not opened twice (an ad's redirect loop fires one link repeatedly).
    `last` is [time, url] of the previous open. Returns the response for the guest."""
    if not isinstance(url, str) or not URL.match(url):
        raise ValueError('Only http and https links open in the host browser')
    if last[1] == url and clock() - last[0] < SAME_LINK_WINDOW:
        return dict(opened=True, repeated=True)
    return _open_on_desktop(url, last, opener, popen, clock, which, activation)


def _open_on_desktop(target, last, opener, popen, clock, which, activation):
    """Start xdg-open for a target the caller has checked. `activation` is the desktop's token of the click that asked for it,
    which lets the program's window come to the front."""
    now = clock()
    if now - last[0] < OPEN_INTERVAL:
        raise RuntimeError('Links open too quickly')
    program = opener or which('xdg-open')
    if program is None:
        raise RuntimeError('No host launcher (xdg-open) is installed')
    environment = dict(os.environ)
    if isinstance(activation, str) and ACTIVATION.fullmatch(activation):
        environment.update(XDG_ACTIVATION_TOKEN=activation, DESKTOP_STARTUP_ID=activation)
    last[:] = [now, target]
    popen([program, target], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
          stderr=subprocess.DEVNULL, start_new_session=True, env=environment)
    return dict(opened=True)


def shared_folder(home=None):
    """Everything apps save for the person: ~/Bifrost."""
    return Path(home or Path.home()) / 'Bifrost'


def media_destinations(label, package, home=None):
    """Where publish_media puts an app's finished files, by their shared-storage folder: ~/Bifrost/Pictures/<app> and
    ~/Bifrost/Downloads/<app>. <app> is its label as one safe path component, else its package."""
    name = re.sub(r'[\x00-\x1f/\\]+', ' ', label or '').strip().lstrip('.').strip()[:100]
    return {directory: shared_folder(home) / folder / (name or package)
            for directory, (folder, _) in MEDIA_DIRECTORIES.items()}


def _open_guest_file(root, parts, limit):
    """Open root/parts... for reading, refusing a symlink or special file at every step: the app owns every folder
    below its root and could swap one for a link to a host file."""
    directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in parts[:-1]:
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=directory)
            os.close(directory)
            directory = child
        descriptor = os.open(parts[-1], os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=directory)
    finally:
        os.close(directory)
    info = os.fstat(descriptor)
    if not stat.S_ISREG(info.st_mode) or info.st_size > limit:
        os.close(descriptor)
        raise ValueError(f'Not a regular file of at most {limit >> 20} MiB')
    return os.fdopen(descriptor, 'rb')


def _link_free_name(source, directory, name):
    """Hard-link `source` into the open `directory` as "name.ext", "name (1).ext", ...: the first name that is free."""
    base, dot, extension = name.rpartition('.') if '.' in name else (name, '', '')
    for index in range(1000):
        candidate = name if index == 0 else f'{base} ({index}){dot}{extension}'
        try:
            os.link(source, candidate, dst_dir_fd=directory, follow_symlinks=True)
        except FileExistsError:
            continue
        return candidate
    raise RuntimeError('No free name for the published media file')


def copy_file(source, target, limit):
    """Fill `target` with `source`, sharing its blocks where the filesystem can (Btrfs, XFS)."""
    try:
        fcntl.ioctl(target.fileno(), FICLONE, source.fileno())
        return
    except OSError:
        pass
    copied = 0
    while chunk := source.read(1 << 20):
        copied += len(chunk)
        if copied > limit:
            raise ValueError(f'The file grew past {limit >> 20} MiB')
        target.write(chunk)


def _media_path(guest_path):
    """The parts of a guest path below DCIM, Pictures or Download of shared storage; anything else is refused."""
    if not isinstance(guest_path, str) or len(guest_path) > 4096 or '\x00' in guest_path:
        raise ValueError('Invalid media path')
    parts = guest_path.split('/')
    if parts[:4] != ['', *MEDIA_STORAGE] or len(parts) < 6 or parts[4] not in MEDIA_DIRECTORIES \
            or any(part in ('', '.', '..') for part in parts[4:]):
        raise ValueError('Only files in DCIM/, Pictures/ or Download/ of shared storage are published')
    return parts


def remove_media(root, guest_path, destinations):
    """The app deletes a file that publish_media linked: take its name in the app's host folder away too, as a phone has one
    file. Only the very same file goes: a copy, one the user replaced or one moved to another folder stays."""
    parts = _media_path(guest_path)
    try:
        directory = os.open(destinations[parts[4]], os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    except FileNotFoundError:
        return dict(removed=0)
    try:
        names = _saved_names(root, parts, directory)
        for name in names: os.unlink(name, dir_fd=directory)
    finally:
        os.close(directory)
    return dict(removed=len(names))


def _saved_names(root, parts, directory):
    """What the app's file is called in the open host folder `directory`: the names of the same inode."""
    names = []
    with _open_guest_file(root, [*MEDIA_STORAGE, *parts[4:]], 1 << 62) as source:
        saved = os.fstat(source.fileno())
        for name in sorted(os.listdir(directory)):
            try:
                if os.path.samestat(saved, os.stat(name, dir_fd=directory, follow_symlinks=False)): names.append(name)
            except FileNotFoundError:
                pass
    return names


def open_media(root, guest_path, destinations, last, opener=None, popen=subprocess.Popen, clock=time.monotonic,
               which=shutil.which, activation=None):
    """The user opens a file the app saved (ACTION_VIEW): show it in the desktop's own program, as a phone's gallery would.

    The app is untrusted, and so is its file: only the kinds in OPENED_FILES open, by the name the file has in the host
    folder. For anything else, and for a file that was copied there or is gone, the folder opens. Returns the response."""
    parts = _media_path(guest_path)
    folder = Path(destinations[parts[4]])
    directory = os.open(folder, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        names = _saved_names(root, parts, directory)
    finally:
        os.close(directory)
    shown = next((name for name in names if name.rpartition('.')[2].lower() in OPENED_FILES), None)
    return _open_on_desktop(str(folder / shown if shown else folder), last, opener, popen, clock, which, activation)


def publish_media(root, guest_path, destinations):
    """Put a finished MediaStore picture or download of an app's shared storage into the host folder `destinations`
    (media_destinations) names for its directory.

    It is a hard link, so the file takes no second space and outlives the app; where the filesystem refuses one (another
    disk), a copy. The app is untrusted: only regular files below DCIM, Pictures and Download of /storage/emulated/0 are
    published, never through a symlink, and never over a host file. Until one side deletes it, a linked file is the app's
    file too: the app can still write to it. Returns the response for the guest."""
    parts = _media_path(guest_path)
    name = parts[-1]
    if name.startswith('.') or len(name.encode()) > 200:
        raise ValueError('Invalid media file name')
    destination, limit = Path(destinations[parts[4]]), MEDIA_DIRECTORIES[parts[4]][1]
    destination.mkdir(parents=True, exist_ok=True)
    with _open_guest_file(root, [*MEDIA_STORAGE, *parts[4:]], limit) as source:
        directory = os.open(destination, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            try:
                os.fchmod(source.fileno(), 0o644)
                # The open file itself, not its path, which the app could have swapped since it was checked.
                return dict(name=_link_free_name(f'/proc/self/fd/{source.fileno()}', directory, name))
            except OSError:
                pass
            handle, temporary = tempfile.mkstemp(prefix='.bifrost-media-', dir=destination)
            try:
                with os.fdopen(handle, 'wb') as target:
                    copy_file(source, target, limit)
                os.chmod(temporary, 0o644)
                return dict(name=_link_free_name(temporary, directory, name))
            finally:
                os.unlink(temporary)
        finally:
            os.close(directory)


def receive_message(connection):
    """One length-prefixed JSON object, as ProcessHost's clients and its Zygote send them."""
    length = struct.unpack('!I', ProcessHost.receive(connection, 4))[0]
    if not 0 < length <= 8192:
        raise ValueError('Invalid message size')
    return json.loads(ProcessHost.receive(connection, length))


class ZygoteChild:
    """A child the session Zygote forked, tracked like a Popen through a pidfd (Linux 5.3, Python 3.9). Its exit
    status belongs to the Zygote, which reaps it; poll() reports only that it has ended."""
    def __init__(self, pid, zygote):
        self.pid, self.returncode = pid, None
        self.pidfd = os.pidfd_open(pid)
        try:  # the Zygote reaps its children, so a reused pid has another parent
            with open(f'/proc/{pid}/stat') as stat:
                if int(stat.read().rsplit(')', 1)[1].split()[1]) != zygote:
                    raise ProcessLookupError('The Zygote child has already ended')
        except BaseException:
            os.close(self.pidfd)
            raise

    def poll(self):
        if self.returncode is None and select.select([self.pidfd], [], [], 0)[0]:
            self.returncode = 0
        return self.returncode

    def wait(self, timeout=None):
        if self.returncode is None and not select.select([self.pidfd], [], [], timeout)[0]:
            raise subprocess.TimeoutExpired(['zygote child', str(self.pid)], timeout)
        self.returncode = 0
        return self.returncode

    def kill(self):
        try:
            signal.pidfd_send_signal(self.pidfd, signal.SIGKILL)
        except ProcessLookupError:
            pass

    def close(self):
        os.close(self.pidfd)


class ProcessHost:
    def __init__(self, root, emu, emu_args, environment, dex, logs, art_options=(), media_mask=None,
                 activities=None, task_session=None, state=None, activity_finished=None, zygote=False,
                 media_destinations=None, settings=None, notifier=None, document_export=None,
                 document_import=None):
        self.root, self.emu = Path(root), str(emu)
        # Shows the app's notifications on the desktop (android_notify.Notifier); None, for a system app's session, refuses them.
        self.notifier = notifier
        self.document_export = document_export
        # Hands the app the files its user picks (android_document_import); None cancels every pick.
        self.document_import = document_import
        # The app's settings directory (android_settings): notification_consent reads and saves its Notifications choice.
        # None, for a system app's session, refuses it.
        self.settings = None if settings is None else Path(settings)
        # Where finished MediaStore pictures and downloads go on the host (media_destinations); None refuses publish_media.
        self.media_destinations = media_destinations
        # Publishes them off the request loop, which starts processes and must answer within seconds: a copy to another
        # disk can take minutes. Python waits for the workers when the session ends, so a finished download still arrives
        # if the app is closed right after it.
        self.publisher = ThreadPoolExecutor(2, 'AsgardPublish')
        # Runs Activities of other apps' packages that the guest asks for (android_google.ActivityRelay).
        self.activities = activities
        self.activity_finished = activity_finished
        self.task_session, self.state = task_session, state
        self.task_visible = None
        self.links = deque(maxlen=8)  # from the desktop, for the app's next poll_task
        self.home_active = False
        self.packages = None  # what `pm` reports; the app process registers it before its own code runs
        self.last_url = [-SAME_LINK_WINDOW, None]
        self.environment = dict(environment)  # returned to the main app
        if document_export is not None:
            self.environment['BIFROST_GUEST_ENV'] = (self.environment.get('BIFROST_GUEST_ENV', '')
                                                     + ';ASGARD_DOCUMENT_EXPORT=1').lstrip(';')
        self.emu_args = android_settings.auxiliary_arguments(emu_args)
        self.dex, self.logs = dex, Path(logs)
        self.art_options = list(art_options)
        self.logs.mkdir(parents=True, exist_ok=True)
        self.token = secrets.token_hex(32)
        self.environment['BIFROST_GUEST_ENV'] = (self.environment.get('BIFROST_GUEST_ENV', '')
                                                 + ';ASGARD_PROCESS_TOKEN=' + self.token).lstrip(';')
        self.children, self.lock = {}, threading.Lock()
        self.completed_logs = deque()
        self.stopped = threading.Event()
        self.temporary = tempfile.TemporaryDirectory(prefix='asgard-processes-')
        self.broker = None
        if '--android-binder-broker' in self.emu_args:
            self.socket = self.emu_args[self.emu_args.index('--android-binder-broker') + 1]
        else:
            self.socket = str(Path(self.temporary.name) / 'binder')
            log_path = self.logs / 'broker.log'
            self.broker_log = BoundedLog(log_path, HELPER_LOG_LIMIT, pipe=True)
            try:
                self.broker = subprocess.Popen([self.emu, '--asgard-broker', self.socket,
                                               '--asgard-service-parent', str(os.getpid())],
                                              stdout=self.broker_log, stderr=subprocess.STDOUT,
                                              env=self.child_environment())
            except BaseException:
                self.broker_log.close()
                raise
            deadline = time.monotonic() + 5
            while not Path(self.socket).exists():
                if self.broker.poll() is not None or time.monotonic() > deadline:
                    reason = ('Asgard Binder broker ' + exit_description(self.broker.returncode)
                              if self.broker.returncode is not None else
                              'Asgard Binder broker did not open ' + self.socket + ' within 5 seconds')
                    self.close()
                    raise RuntimeError(reason + ':\n' + log_tail(log_path))
                time.sleep(.02)
        if media_mask is not None:
            from asgard import ROOT, ensure_media
            try:
                ensure_media(self.socket, self.emu, ROOT / 'build/android-framework/rootfs',
                             ROOT / 'build/android-art/rootfs', ROOT / 'build/android-adapters', media_mask)
            except BaseException:
                self.close()
                raise
        # One byte-range lock per isolated UID, shared by all app supervisors
        # using this realm. Keep one FD open: POSIX locks are process-scoped.
        self.leases = os.open(self.socket + '.uids', os.O_RDWR | os.O_CREAT, 0o600)
        self.path = self.root / 'dev/socket/asgard_process'
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.unlink(missing_ok=True)
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(str(self.path))
        self.path.chmod(0o600)
        self.listener.listen(8)
        self.listener.settimeout(.2)
        self.zygote = self.zygote_channel = None
        if zygote and not any(option.startswith(TRACE_OPTION) for option in self.art_options):
            self.start_zygote()
        self.thread = threading.Thread(target=self.loop, name='AsgardProcessHost', daemon=True)
        self.thread.start()

    def child_environment(self):
        """The supervisor's capability stays with the session process."""
        environment = android_settings.auxiliary_environment(self.environment)
        environment['BIFROST_GUEST_ENV'] = ';'.join(
            item for item in environment.get('BIFROST_GUEST_ENV', '').split(';')
            if item and not item.startswith(('ASGARD_PROCESS_TOKEN=', 'ASGARD_DOCUMENT_EXPORT=')))
        return environment

    def start_zygote(self):
        """Start the session's Zygote (Guest/Android/Managed/ManagedZygote.java), which connects back once it has
        preloaded. Children start as their own emulators until then, without pidfds, and after any Zygote failure."""
        try:
            os.close(os.pidfd_open(os.getpid()))
        except (AttributeError, OSError):
            return
        self.zygote_token = secrets.token_hex(32)
        path = self.root / 'dev/socket/asgard_zygote'
        path.unlink(missing_ok=True)
        self.zygote_listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.zygote_listener.bind(str(path))
        path.chmod(0o600)
        self.zygote_listener.listen(1)
        self.zygote_log = BoundedLog(self.logs / 'zygote.log', HELPER_LOG_LIMIT, pipe=True)
        # Bound to this supervisor like the broker; its children end with it (zygote_launcher.c).
        command = [self.emu, *self.emu_args, '--android-runtime', '--android-zygote',
                   '--asgard-service-parent', str(os.getpid()), '--android-binder-broker', self.socket,
                   '--rootfs', str(self.root), '/system/bin/bifrost-zygote', '-Xuse-stderr-logger', *self.art_options,
                   '-Djava.class.path=' + self.dex, 'ManagedZygote', '/dev/socket/asgard_zygote', self.zygote_token]
        try:
            self.zygote = subprocess.Popen(command, stdout=self.zygote_log, stderr=subprocess.STDOUT,
                                           env=self.child_environment(), start_new_session=True)
        except BaseException:
            self.zygote_log.close()
            self.zygote_listener.close()
            raise
        threading.Thread(target=self.accept_zygote, name='AsgardZygote', daemon=True).start()

    def accept_zygote(self):
        self.zygote_listener.settimeout(120)
        try:
            connection, _ = self.zygote_listener.accept()
        except OSError:
            return
        try:
            connection.settimeout(10)
            peer = struct.unpack('3i', connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            hello = receive_message(connection)
            if (peer[0] != self.zygote.pid or hello.get('pid') != self.zygote.pid or
                    not secrets.compare_digest(str(hello.get('token', '')), self.zygote_token)):
                raise PermissionError('Unexpected Zygote connection')
        except (OSError, ValueError, EOFError):
            connection.close()
            return
        with self.lock:
            if self.stopped.is_set():
                connection.close()
            else:
                self.zygote_channel = connection

    def fork(self, key, controller, uid, name, log):
        """The child, forked by the Zygote; None to start it as its own emulator. A failure retires the Zygote,
        which ends when its channel closes. Called with the lock held."""
        channel = self.zygote_channel
        if channel is None:
            return None
        try:
            data = json.dumps(dict(key=key, controller=controller, uid=uid, name=name)).encode()
            channel.sendmsg([struct.pack('!I', len(data)) + data],
                            [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [log.fileno()]))])
            reply = receive_message(channel)
            if 'error' in reply:
                raise RuntimeError(reply['error'])
            return ZygoteChild(int(reply['pid']), self.zygote.pid)
        except (OSError, ValueError, KeyError, TypeError, RuntimeError, EOFError) as error:
            self.zygote_log.write(f'Zygote retired: {error}\n'.encode())
            self.zygote_log.flush()
            self.zygote_channel = None
            channel.close()
            return None

    def task(self, visible):
        with self.lock:
            self.task_visible = visible
            if visible: self.home_active = False

    def open_link(self, url):
        """Queue a link for the app (android_links has checked it)."""
        with self.lock: self.links.append(url)

    def home(self):
        if self.state is None: raise ValueError('HOME is unavailable outside an app session')
        if not self.home_active:
            from android_launcher import activate_launcher
            activate_launcher(self.state)
            self.home_active = True
        self.task(False)
        return dict(exit_code=0)

    @staticmethod
    def receive(client, size):
        result = bytearray()
        while len(result) < size:
            data = client.recv(size - len(result))
            if not data:
                raise EOFError('Process request ended early')
            result.extend(data)
        return bytes(result)

    def allocate_uid(self):
        used = {child['uid'] for child in self.children.values()}
        for uid in range(99000, 100000):
            if uid in used:
                continue
            try:
                fcntl.lockf(self.leases, fcntl.LOCK_EX | fcntl.LOCK_NB, 1, uid - 99000)
                return uid
            except BlockingIOError:
                pass
        raise RuntimeError('No isolated Android UID available')

    def spawn(self, request):
        key, controller = request['key'], request['controller']
        if len(key) != 32 or any(c not in '0123456789abcdef' for c in key):
            raise ValueError('Invalid process key')
        if not controller.startswith('asgard.process.') or len(controller) > 96:
            raise ValueError('Invalid process controller')
        with self.lock:
            if self.stopped.is_set() or len(self.children) >= 16:
                raise RuntimeError('Android process limit reached')
            if key in self.children:
                raise ValueError('Process key already exists')
            isolated = request.get('isolated') is True
            uid = self.allocate_uid() if isolated else request['uid']
            if not isolated and (type(uid) is not int or not 10000 <= uid <= 19999):
                raise ValueError('Invalid service UID')
            name = request.get('name')
            if type(name) is not str or not PROCESS_NAME.match(name):
                name = 'app_process'
            log_path = self.logs / (key + '.log')
            if log_path in self.completed_logs:
                self.completed_logs.remove(log_path)
            log = BoundedLog(log_path, CHILD_LOG_LIMIT, pipe=True)
            art_options = []
            for option in self.art_options:
                if option.startswith('-Dbifrost.apk.trace.dir='):
                    path = option.split('=', 1)[1] + '/children/' + key
                    (self.root / path.lstrip('/')).mkdir(parents=True, exist_ok=True)
                    option = '-Dbifrost.apk.trace.dir=' + path
                art_options.append(option)
            # The kernel kills the child with the supervisor (it follows the spawning thread, which
            # lives as long as the host), so an interrupted session leaves no service processes.
            command = [self.emu, *self.emu_args, '--android-runtime', '--android-services',
                       '--asgard-service-parent', str(os.getpid()),
                       '--android-binder-broker', self.socket,
                       '--android-app-id', str(uid), '--rootfs', str(self.root),
                       '/system/bin/app_process64', '-Xuse-stderr-logger', *art_options,
                       '-Djava.class.path=' + self.dex, '/system/bin', 'ManagedLauncher',
                       '--service-child', controller, key]
            try:
                process = self.fork(key, controller, uid, name, log) or subprocess.Popen(
                    command, stdout=log, stderr=subprocess.STDOUT, env=self.child_environment(),
                    start_new_session=True)
            except BaseException:
                self.remember_child_log(log)
                if isolated:
                    fcntl.lockf(self.leases, fcntl.LOCK_UN, 1, uid - 99000)
                raise
            self.children[key] = dict(process=process, uid=uid, isolated=isolated, log=log)
            return dict(pid=process.pid, uid=uid)

    @staticmethod
    def terminate(child):
        process = child['process']
        if process.poll() is None:
            if isinstance(process, ZygoteChild):
                process.kill()
            else:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        process.wait(timeout=5)

    def remember_child_log(self, log):
        """Called while holding the process lock, after its last writer has exited."""
        log.close()
        if log.name in self.completed_logs:
            self.completed_logs.remove(log.name)
        self.completed_logs.append(log.name)
        while len(self.completed_logs) > COMPLETED_CHILD_LOGS:
            old = self.completed_logs.popleft()
            try:
                directory = os.open(self.logs, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
                try:
                    os.unlink(old.name, dir_fd=directory)
                finally:
                    os.close(directory)
            except OSError:
                pass  # don't affect an app over an inaccessible log

    def reap(self):
        with self.lock:
            for key, child in list(self.children.items()):
                status = child['process'].poll()
                if status is None:
                    continue
                self.remember_child_log(child['log'])
                if isinstance(child['process'], ZygoteChild):
                    child['process'].close()
                if child['isolated']:
                    fcntl.lockf(self.leases, fcntl.LOCK_UN, 1, child['uid'] - 99000)
                del self.children[key]

    def notification_consent(self, answer=None):
        """The app's Notifications setting (ask, allow or block); an answer saves what the user chose in Android's question."""
        if self.settings is None:
            raise ValueError('Notification settings are unavailable')
        import android_settings
        current = android_settings.effective(self.settings).get('notifications', 'ask')
        if answer is None:
            return dict(value=current)
        # Only an answer to the question is saved, and only while nobody has chosen: the app can never put the setting
        # back to ask or change what the user set (in the library, `asgard config` or an earlier answer).
        if answer not in ('allow', 'block'):
            raise ValueError('Invalid notification answer')
        if current != 'ask':
            raise ValueError('The notification setting is already decided')
        android_settings.save(self.settings, {**android_settings.load(self.settings), 'notifications': answer})
        return dict(value=answer)

    @staticmethod
    def notification_key(request):
        package, number, tag = request.get('package'), request.get('id'), request.get('tag')
        if (not isinstance(package, str) or not NOTIFICATION_PACKAGE.match(package) or type(number) is not int
                or not -2 ** 31 <= number < 2 ** 31 or tag is not None and (not isinstance(tag, str) or len(tag) > 128)):
            raise ValueError('Invalid notification key')
        return package, number, tag

    def notify(self, request):
        """An app's notification for the desktop. The notifier cleans the text and checks the setting; this only queues it."""
        if self.notifier is None:
            raise ValueError('Desktop notifications are unavailable')
        key = self.notification_key(request)
        title, text = request.get('title', ''), request.get('text', '')
        importance, timeout = request.get('importance', 3), request.get('timeout', 0)
        actions = request.get('actions', [])
        if (not isinstance(title, str) or not isinstance(text, str) or type(importance) is not int
                or type(timeout) is not int or not 0 <= importance <= 5 or timeout < 0
                or not isinstance(actions, list) or len(actions) > 3 or not all(isinstance(each, str) and len(each) <= 40 for each in actions)):
            raise ValueError('Invalid notification')
        self.notifier.post(key, title, text, importance, timeout, actions)
        return {}

    def notify_cancel(self, request):
        if self.notifier is None:
            raise ValueError('Desktop notifications are unavailable')
        if request.get('all') is True:
            package = request.get('package')
            if not isinstance(package, str) or not NOTIFICATION_PACKAGE.match(package):
                raise ValueError('Invalid notification key')
            self.notifier.cancel_all(package)
        else:
            self.notifier.cancel(self.notification_key(request))
        return {}

    def publish(self, client, path):
        with client:
            try:
                response = publish_media(self.root, path, self.media_destinations)
            except (ValueError, OSError, RuntimeError) as error:
                response = dict(error=str(error))
            data = json.dumps(response).encode()
            try:
                client.sendall(struct.pack('!I', len(data)) + data)
            except OSError:
                pass  # the app's process ended meanwhile

    def serve(self, client):
        client.settimeout(5)
        descriptor = None
        try:
            peer = struct.unpack('3i', client.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            if peer[1] != os.getuid():
                raise PermissionError('Foreign process supervisor client')
            length = struct.unpack('!I', self.receive(client, 4))[0]
            if not 0 < length <= 8192:
                raise ValueError('Invalid process request size')
            request = json.loads(self.receive(client, length))
            if not secrets.compare_digest(request.get('token', ''), self.token):
                raise PermissionError('Invalid process capability')
            if request['operation'] == 'spawn':
                response = self.spawn(request)
            elif request['operation'] == 'activity':
                if self.activities is None:
                    raise ValueError('Activities of other packages are unavailable')
                response = self.activities.start(request['directory'])
            elif request['operation'] == 'activity_finished':
                if self.activity_finished is None:
                    raise ValueError('No remote Activity request is active')
                response = self.activity_finished()
            elif request['operation'] == 'open_url':
                response = open_url(request['url'], self.last_url, activation=request.get('activation'))
                # A sign-in's link comes back to the app that opened the browser last (android_links).
                if self.task_session is not None: self.task_session.update(browser_opened_at=time.time())
            elif request['operation'] == 'open_media':
                if self.media_destinations is None:
                    raise ValueError('Saving files to the host is unavailable')
                response = open_media(self.root, request['path'], self.media_destinations, self.last_url,
                                      activation=request.get('activation'))
            elif request['operation'] == 'publish_media':
                if self.media_destinations is None:
                    raise ValueError('Saving files to the host is unavailable')
                self.publisher.submit(self.publish, client.dup(), request['path'])
                return
            elif request['operation'] == 'remove_media':
                if self.media_destinations is None:
                    raise ValueError('Saving files to the host is unavailable')
                response = remove_media(self.root, request['path'], self.media_destinations)
            elif request['operation'] in ('document_begin', 'document_poll', 'document_abandon',
                                           'document_open', 'document_commit', 'document_poll_commit',
                                           'document_cancel_commit', 'document_cancel'):
                export = getattr(self, 'document_export', None)
                if export is None:
                    raise PermissionError('Document export is unavailable')
                operation, key, pid = request['operation'], request.get('id'), peer[0]
                if operation == 'document_begin':
                    response = export.begin(pid, request.get('name'), request.get('mime'))
                elif operation == 'document_poll':
                    response = export.poll(pid, key)
                else:
                    response = {}
                    if operation == 'document_abandon':
                        export.cancel_selection(pid, key)
                    elif operation == 'document_open':
                        descriptor = export.start(pid, key)
                    elif operation == 'document_commit':
                        response = export.submit_commit(pid, key)
                    elif operation == 'document_poll_commit':
                        response = export.poll_commit(pid, key)
                    elif operation == 'document_cancel_commit':
                        response = export.cancel_commit(pid, key)
                    else:
                        export.cancel(pid, key)
            elif request['operation'] in ('import_begin', 'import_poll', 'import_abandon', 'import_describe', 'import_open'):
                files = self.document_import
                if files is None:
                    raise PermissionError('Picking files is unavailable')
                operation, key, response = request['operation'], request.get('id'), {}
                if operation == 'import_begin':
                    response = files.begin(peer[0], request.get('types'), request.get('maximum'))
                elif operation == 'import_poll':
                    response = files.poll(key)
                elif operation == 'import_abandon':
                    files.abandon(key)
                elif operation == 'import_describe':
                    response = files.describe(key, request.get('index'))
                else:
                    descriptor = files.open(key, request.get('index'))
            elif request['operation'] == 'notification_consent':
                response = self.notification_consent(request.get('value'))
            elif request['operation'] == 'notify':
                response = self.notify(request)
            elif request['operation'] == 'notify_cancel':
                response = self.notify_cancel(request)
            elif request['operation'] == 'home':
                response = self.home()
            elif request['operation'] == 'am':
                home_command(request.get('argv'))
                response = self.home()
            elif request['operation'] == 'packages':
                self.packages = registered_packages(request.get('packages'))
                response = {}
            elif request['operation'] == 'pm':
                response = package_command(request.get('argv'), self.packages)
            elif request['operation'] == 'poll_task':
                with self.lock:
                    response = {} if self.task_visible is None else dict(visible=self.task_visible)
                    self.task_visible = None
                    if self.links:
                        response['links'] = list(self.links)
                        self.links.clear()
                # What the user did with the app's notifications on the desktop.
                if self.notifier is not None and (answers := self.notifier.answers()): response['notifications'] = answers
            elif request['operation'] == 'task_state':
                background = request.get('background')
                if type(background) is not bool: raise ValueError('Invalid task state')
                if self.task_session is not None: self.task_session.update(background=background)
                response = {}
            elif request['operation'] == 'stop':
                with self.lock:
                    child = self.children.get(request['key'])
                    if child is not None:
                        self.terminate(child)
                response = dict(stopped=child is not None)
            else:
                raise ValueError('Unknown process operation')
        except (ValueError, KeyError, TypeError, OSError, RuntimeError, EOFError) as error:
            response = dict(error=str(error))
        data = json.dumps(response).encode()
        packet = struct.pack('!I', len(data)) + data
        if descriptor is None:
            client.sendall(packet)
        else:
            try:
                sent = client.sendmsg([packet],
                                      [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [descriptor]))])
                client.sendall(packet[sent:])
            finally:
                os.close(descriptor)

    def loop(self):
        while not self.stopped.is_set():
            self.reap()
            try:
                client, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            with client:
                try:
                    self.serve(client)
                except OSError:
                    pass

    def close(self):
        self.stopped.set()
        self.publisher.shutdown(wait=False)
        if self.document_export is not None:
            self.document_export.close()
        if self.document_import is not None:
            self.document_import.close()
        if self.notifier is not None:
            self.notifier.close()
        if self.activities is not None:
            self.activities.close()
        if hasattr(self, 'listener'):
            self.listener.close()
            if hasattr(self, 'thread'):
                self.thread.join(timeout=6)
        with self.lock:
            for child in self.children.values():
                self.terminate(child)
                self.remember_child_log(child['log'])
                if isinstance(child['process'], ZygoteChild):
                    child['process'].close()
            self.children.clear()
            channel, self.zygote_channel = getattr(self, 'zygote_channel', None), None
        if channel is not None:
            channel.close()
        if getattr(self, 'zygote', None) is not None:
            self.zygote_listener.close()
            (self.root / 'dev/socket/asgard_zygote').unlink(missing_ok=True)
            try:
                os.killpg(self.zygote.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            self.zygote.wait()
            self.zygote_log.close()
        if hasattr(self, 'leases'):
            os.close(self.leases)
        if hasattr(self, 'path'):
            self.path.unlink(missing_ok=True)
        if self.broker is not None:
            try:
                if self.broker.poll() is None:
                    from asgard import control
                    control(self.socket, stop=True)
                self.broker.wait(timeout=5)
            except (OSError, ValueError, subprocess.TimeoutExpired):
                self.broker.kill()
                self.broker.wait()
            self.broker_log.close()
        if self.broker:  # a private broker's service root goes with it
            from asgard import remove_media_root
            remove_media_root(self.socket)
        self.temporary.cleanup()
