"""Offline host checks. No live chooser, home folder or game data."""
from pathlib import Path
import os
import shutil
import tempfile
import unittest

from android_documents import DocumentExport, MAX_EXPORT


class ExportProofTests(unittest.TestCase):
    def setUp(self):
        self.directory = Path(tempfile.mkdtemp(prefix="document-proof-"))
        self.addCleanup(shutil.rmtree, self.directory)
        self.target = self.directory / "chosen"
        self.requests = []
        self.pid = 1721
        self.host = DocumentExport(self.choose)
        self.addCleanup(self.host.close)

    def choose(self, name, mime):
        self.requests.append((name, mime))
        return None if name == "cancel" else self.target

    def selected(self):
        grant = self.host.select(self.pid, "name.txt", "text/plain")["id"]
        self.assertNotIn(str(self.target), grant)
        self.assertFalse(self.target.exists())
        return grant

    def test_selection_is_separate_from_publication(self):
        grant = self.selected()
        fd = self.host.start(self.pid, grant)
        with self.assertRaises(OSError):
            os.read(fd, 1)  # The guest receives a write-only pipe, not the file.
        os.write(fd, b"proof\0data")
        os.close(fd)
        self.assertFalse(self.target.exists())
        self.host.finish(self.pid, grant)
        self.assertEqual(self.target.read_bytes(), b"proof\0data")
        self.assertEqual({p.name for p in self.directory.iterdir()}, {"chosen"})
        with self.assertRaises(PermissionError):
            self.host.start(self.pid, grant)

    def test_cancel_has_no_filesystem_output(self):
        self.assertEqual(self.host.select(self.pid, "cancel", "text/plain"), {})
        grant = self.selected()
        self.host.cancel(self.pid, grant)
        self.assertFalse(list(self.directory.iterdir()))

    def test_caller_and_session_must_match_while_the_grant_is_live(self):
        grant = self.selected()
        other = DocumentExport(self.choose)
        self.addCleanup(other.close)
        with self.assertRaises(PermissionError):
            self.host.start(self.pid + 1, grant)
        with self.assertRaises(PermissionError):
            other.start(self.pid, grant)
        with self.assertRaises(PermissionError):
            self.host.finish(self.pid + 1, grant)
        os.close(self.host.start(self.pid, grant))
        self.host.finish(self.pid, grant)
        self.assertEqual(self.target.read_bytes(), b"")

    def test_never_overwrite_a_file(self):
        self.target.write_bytes(b"existing")
        self.assertEqual(self.host.select(self.pid, "", "text/plain"), {})
        self.target.unlink()
        grant = self.selected()
        fd = self.host.start(self.pid, grant)
        os.write(fd, b"export bytes")
        self.target.write_bytes(b"created externally after selection")
        os.close(fd)
        with self.assertRaisesRegex(OSError, "nothing was replaced"):
            self.host.finish(self.pid, grant)
        self.assertEqual(self.target.read_bytes(), b"created externally after selection")
        self.assertEqual({p.name for p in self.directory.iterdir()}, {"chosen"})

    def test_session_exit_and_expiry_drop_uncommitted_bytes(self):
        grant = self.selected()
        fd = self.host.start(self.pid, grant)
        os.write(fd, b"not finished")
        os.close(fd)
        self.host.close()
        self.assertFalse(list(self.directory.iterdir()))
        with self.assertRaises(PermissionError):
            self.host.finish(self.pid, grant)
        now = [0.0]
        other = DocumentExport(self.choose, clock=lambda: now[0])
        self.addCleanup(other.close)
        late = other.select(self.pid, "later", "text/plain")["id"]
        now[0] = 100.0
        with self.assertRaises(PermissionError):
            other.start(self.pid, late)

    def test_hint_does_not_pass_a_path_to_the_chooser(self):
        result = self.host.select(self.pid, "dir/example", "not a mime")
        self.assertIn("id", result)
        self.assertEqual(self.requests, [("document", "application/octet-stream")])

    def test_size_limit_cannot_publish_partial_file(self):
        grant = self.selected()
        fd = self.host.start(self.pid, grant)
        with os.fdopen(fd, "wb") as f:
            f.write(b"z" * (MAX_EXPORT + 1))
        with self.assertRaises(OSError):
            self.host.finish(self.pid, grant)
        self.assertFalse(list(self.directory.iterdir()))


if __name__ == "__main__":
    unittest.main()
