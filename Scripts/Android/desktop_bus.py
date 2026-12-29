"""A small client for the desktop's session bus (D-Bus): method calls, and the signals that come back.

A notification's click goes only to the connection that sent the notification (GNOME, dunst), and GNOME closes an app's
notifications when that connection ends, so one connection has to stay open for a whole session. `busctl` ends after each
call. The wire format is the D-Bus specification's: https://dbus.freedesktop.org/doc/dbus-specification.html"""
import os
import socket
import struct
import threading
from urllib.parse import unquote_to_bytes

DBUS = "org.freedesktop.DBus"
MAX_MESSAGE = 16 * 1024 * 1024
METHOD_CALL, METHOD_RETURN, ERROR, SIGNAL = 1, 2, 3, 4
PATH, INTERFACE, MEMBER, ERROR_NAME, REPLY_SERIAL, DESTINATION, SENDER, SIGNATURE = range(1, 9)
FIXED = {"y": "B", "b": "I", "n": "h", "q": "H", "i": "i", "u": "I", "x": "q", "t": "Q", "d": "d"}
ALIGNMENT = {**{code: struct.calcsize(kind) for code, kind in FIXED.items()},
             "s": 4, "o": 4, "a": 4, "g": 1, "v": 1, "(": 8, "{": 8}


def split_signature(signature):
    """The complete types of a signature, one string each."""
    types, at = [], 0
    while at < len(signature):
        end = at
        while signature[end] == "a": end += 1
        if signature[end] in "({":
            depth = 0
            while True:
                depth += (signature[end] in "({") - (signature[end] in ")}")
                if not depth: break
                end += 1
        types.append(signature[at:end + 1])
        at = end + 1
    return types


class Writer:
    def __init__(self):
        self.data = bytearray()

    def align(self, size):
        self.data += bytes(-len(self.data) % size)

    def write(self, kind, value):
        code = kind[0]
        self.align(ALIGNMENT[code])
        if code in FIXED:
            self.data += struct.pack("<" + FIXED[code], value)
        elif code in "so":
            text = value.encode()
            self.data += struct.pack("<I", len(text)) + text + b"\0"
        elif code == "g":
            self.data += bytes([len(value)]) + value.encode() + b"\0"
        elif code == "v":   # a variant's value is a pair: its type and the value
            self.write("g", value[0])
            self.write(*value)
        elif code == "a":
            size_at = len(self.data)
            self.data += bytes(4)
            self.align(ALIGNMENT[kind[1]])
            start = len(self.data)
            if kind == "ay":
                self.data += bytes(value)
            else:
                for item in value.items() if kind[1] == "{" else value:
                    self.write(kind[1:], item)
            struct.pack_into("<I", self.data, size_at, len(self.data) - start)
        else:
            for each, item in zip(split_signature(kind[1:-1]), value):
                self.write(each, item)


class Reader:
    def __init__(self, data, order="<", at=0):
        self.data, self.order, self.at = data, order, at

    def take(self, count):
        if self.at + count > len(self.data): raise ValueError("Truncated D-Bus message")
        self.at += count
        return self.data[self.at - count:self.at]

    def read(self, kind):
        code = kind[0]
        self.at += -self.at % ALIGNMENT[code]
        if code in FIXED:
            value, = struct.unpack(self.order + FIXED[code], self.take(ALIGNMENT[code]))
            return bool(value) if code == "b" else value
        if code in "so":
            text = self.take(self.read("u")).decode(errors="replace")
            self.take(1)
            return text
        if code == "g":
            text = self.take(self.take(1)[0]).decode("ascii")
            self.take(1)
            return text
        if code == "v":
            return self.read(self.read("g"))
        if code == "a":
            size = self.read("u")
            self.at += -self.at % ALIGNMENT[kind[1]]
            end, items = self.at + size, []
            if end > len(self.data): raise ValueError("Truncated D-Bus message")
            while self.at < end: items.append(self.read(kind[1:]))
            return dict(items) if kind[1] == "{" else items
        return tuple(self.read(each) for each in split_signature(kind[1:-1]))


def pack(kind, serial, fields, signature="", arguments=()):
    """One message; `fields` holds header fields by number."""
    body = Writer()
    for each, value in zip(split_signature(signature), arguments, strict=True): body.write(each, value)
    if signature: fields = {**fields, SIGNATURE: signature}
    types = {PATH: "o", REPLY_SERIAL: "u", SIGNATURE: "g"}
    header = Writer()
    header.write("(yyyyuua(yv))", (ord("l"), kind, 0, 1, len(body.data), serial,
                                   [(number, (types.get(number, "s"), value)) for number, value in fields.items()]))
    header.align(8)
    return bytes(header.data + body.data)


def unpack(receive):
    """The next message as (type, serial, fields, arguments). `receive(n)` returns exactly n bytes."""
    start = receive(16)
    order = {ord("l"): "<", ord("B"): ">"}[start[0]]
    size, serial, fields_size = struct.unpack(order + "III", start[4:])
    if size + fields_size > MAX_MESSAGE: raise ValueError("D-Bus message too large")
    header = start + receive(fields_size + -fields_size % 8)
    fields = dict(Reader(header, order, 12).read("a(yv)"))
    reader = Reader(receive(size), order)
    return start[1], serial, fields, [reader.read(each) for each in split_signature(fields.get(SIGNATURE, ""))]


def session_addresses(environment):
    """The unix sockets of the session bus: what DBUS_SESSION_BUS_ADDRESS names, else systemd's usual place."""
    value = environment.get("DBUS_SESSION_BUS_ADDRESS") or f"unix:path=/run/user/{os.getuid()}/bus"
    for address in value.split(";"):
        transport, _, rest = address.partition(":")
        options = dict(option.split("=", 1) for option in rest.split(",") if "=" in option)
        if transport == "unix" and "path" in options: yield unquote_to_bytes(options["path"])
        elif transport == "unix" and "abstract" in options: yield b"\0" + unquote_to_bytes(options["abstract"])


class Bus:
    """A connection to the session bus. `signal(sender, path, interface, member, arguments)` runs on the reading thread."""

    def __init__(self, signal=None, environment=None, timeout=3):
        self.signal, self.timeout = signal, timeout
        self.changed, self.replies, self.waiting = threading.Condition(), {}, set()
        self.serial, self.ended = 0, False
        self.socket = self.connect(os.environ if environment is None else environment)
        try:
            self.input = self.socket.makefile("rb")
            self.socket.sendall(b"\0AUTH EXTERNAL " + str(os.getuid()).encode().hex().encode() + b"\r\n")
            if not self.input.readline(4096).startswith(b"OK "): raise OSError("the session bus refused the connection")
            self.socket.sendall(b"BEGIN\r\n")
            self.socket.settimeout(None)
            threading.Thread(target=self.read, name="AsgardDesktopBus", daemon=True).start()
            self.name = self.call(DBUS, "/org/freedesktop/DBus", DBUS, "Hello")[0][0]
        except BaseException:
            self.close()
            raise

    def connect(self, environment):
        failure = None
        for address in session_addresses(environment):
            connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            connection.settimeout(self.timeout)
            try:
                connection.connect(address)
                return connection
            except OSError as error:
                connection.close()
                failure = error
        raise OSError(f"no session bus: {failure}" if failure else "no session bus")

    def receive(self, count):
        data = self.input.read(count)
        if len(data) != count: raise EOFError("the session bus closed the connection")
        return data

    def read(self):
        try:
            while True:
                kind, _, fields, arguments = unpack(self.receive)
                if kind == SIGNAL:
                    if self.signal:
                        self.signal(fields.get(SENDER), fields.get(PATH), fields.get(INTERFACE), fields.get(MEMBER), arguments)
                    continue
                with self.changed:
                    if fields.get(REPLY_SERIAL) in self.waiting:
                        self.replies[fields[REPLY_SERIAL]] = kind, fields, arguments
                        self.changed.notify_all()
        except (OSError, EOFError, ValueError, LookupError, struct.error):
            pass   # closed, or a stream that makes no sense any more
        finally:
            with self.changed:
                self.ended = True
                self.changed.notify_all()

    def send(self, kind, fields, signature="", arguments=()):
        with self.changed:
            if self.ended: raise OSError("the session bus closed the connection")
            self.serial += 1
            message = pack(kind, self.serial, fields, signature, arguments)
            if kind == METHOD_CALL: self.waiting.add(self.serial)
            self.socket.sendall(message)
            return self.serial

    def call(self, destination, path, interface, member, signature="", arguments=()):
        """The reply's arguments and the unique name that sent it; OSError when there is none."""
        serial = self.send(METHOD_CALL, {PATH: path, INTERFACE: interface, MEMBER: member, DESTINATION: destination},
                           signature, arguments)
        with self.changed:
            self.changed.wait_for(lambda: serial in self.replies or self.ended, self.timeout)
            self.waiting.discard(serial)
            reply = self.replies.pop(serial, None)
        if reply is None: raise OSError("the session bus closed the connection" if self.ended else f"{member} got no answer")
        kind, fields, result = reply
        if kind == ERROR: raise OSError(str(result[0]) if result else fields.get(ERROR_NAME, "D-Bus error"))
        return result, fields.get(SENDER)

    def listen(self, sender, path, interface):
        """Receive the signals `sender` broadcasts; those sent to this connection alone arrive without it."""
        self.call(DBUS, "/org/freedesktop/DBus", DBUS, "AddMatch", "s",
                  (f"type='signal',sender='{sender}',path='{path}',interface='{interface}'",))

    def close(self):
        try:
            self.socket.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.socket.close()
