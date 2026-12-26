"""One-entry in-memory cache. File identity checks are not integrity checks.

Several background readers may run when the user switches ISO mid-read, so the
key/report pair is only touched under a lock. The slow inspection itself runs
outside the lock so a stale read cannot block a newer one.
"""
from copy import deepcopy
from pathlib import Path
import threading

def file_identity(filename):
    """Path, device, inode, size and timestamps. Detects changes, not tampering."""
    path = Path(filename).resolve()
    stat = path.stat()
    return (str(path), stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns)


class InspectionCache:
    def __init__(self, inspector):
        self.inspector = inspector
        self.key = None
        self.report = None
        self.lock = threading.Lock()

    def read(self, filename, force=False):
        """Return (report, reused, identity); identity is the file state the report belongs to."""
        before = file_identity(filename)
        with self.lock:
            if not force and self.key == before:
                return deepcopy(self.report), True, before
        report = self.inspector(before[0])
        if file_identity(filename) != before:
            raise ValueError('镜像在读取过程中发生变化，请重新检查。')
        with self.lock:
            self.key, self.report = before, deepcopy(report)
        return report, False, before
