"""The Qt binding Asgard's windows use: PySide6 (LGPL; the one the AppImage bundles) when it is installed, else PyQt6 (the
one most distributions package; Ubuntu 24.04 and Debian 12 have no PySide6).

Import Qt names as `from qt_binding.QtCore import Qt`: importing this module registers the chosen binding's modules under
`qt_binding.<name>`. The two bindings differ in few places this code uses; `image_bytes` covers the one that matters here.
Raises ImportError when neither is installed, as importing the binding itself would.
"""
import importlib
import sys

MODULES = ("QtCore", "QtGui", "QtWidgets", "QtNetwork", "QtTest")


def _load():
    failure = None
    for binding in ("PySide6", "PyQt6"):
        try:
            importlib.import_module(binding + ".QtCore")
        except ImportError as error:
            failure = failure or error
            continue
        return binding
    raise ImportError("Asgard's windows need PySide6 or PyQt6") from failure


NAME = _load()

for _module in MODULES:
    try:
        sys.modules[__name__ + "." + _module] = importlib.import_module(NAME + "." + _module)
    except ImportError:
        pass  # a distribution may split the binding into packages; a caller that needs the module gets ImportError


def image_bytes(image, size):
    """The first `size` bytes of a QImage's pixel memory (PyQt6 returns a sip.voidptr, PySide6 a memoryview)."""
    bits = image.constBits()
    return bytes(bits.asarray(size)) if hasattr(bits, "asarray") else bytes(bits[:size])
