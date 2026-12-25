"""Version 1 qualification reports for the M3 UEFI installer tests."""
from contextlib import ExitStack, contextmanager
import errno
import fcntl
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import time

from image_integrity import collect_reads


def read_totals(entries):
    return {key: sum(entry[key] for entry in entries)
            for key in ("bytes", "operations", "duration_ns")}


@contextmanager
def lock_m3_directories(directories):
    """Hold each distinct build directory until all reports and cleanup finish."""
    with ExitStack() as descriptors:
        unique = {}
        for directory in directories:
            fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
            descriptors.callback(os.close, fd)
            info = os.fstat(fd)
            unique.setdefault((info.st_dev, info.st_ino), (directory, fd))

        for identity in sorted(unique):
            directory, fd = unique[identity]
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError as exc:
                raise SystemExit(f"BLOCKED M3 preflight: qualification directory busy: {directory}") from exc
        yield


class M3Report:
    def __init__(self, path, paths, run_start):
        self.path = path
        self._start = run_start
        self._passed = []
        self._inputs = {
            profile: {kind: {"path": str(path), "sha256": None} for kind, path in files.items()}
            for profile, files in paths.items()
        }
        self._data = {
            "version": 1, "revision": None, "started_at": time.time(), "stages": [],
            "preflight_reads": {"ranges": []},
            "firmware": {},
            "isos": {profile: files["iso"] for profile, files in self._inputs.items()},
            "references": {profile: {k: v for k, v in files.items() if k != "iso"}
                           for profile, files in self._inputs.items()},
        }

    def _publish(self, status, current=None, error=None):
        # Recompute from the snapshot so repeated publications never double count.
        groups = [self._data["preflight_reads"], *(s["image_reads"] for s in self._data["stages"])]
        for group in groups:
            group.update(read_totals(group["ranges"]))
        self._data["image_reads"] = read_totals(groups)
        self._data.update(status=status, current_stage=current, error=error,
                          duration_s=time.monotonic() - self._start)
        tmp = tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=self.path.parent,
                                          prefix=".m3-report-", delete=False)
        try:
            with tmp:
                json.dump(self._data, tmp, indent=2)
                tmp.write("\n")
            os.replace(tmp.name, self.path)
        finally:
            Path(tmp.name).unlink(missing_ok=True)

    def _publish_failure(self, status, current, error):
        try:
            self._publish(status, current, error)
        except (Exception, KeyboardInterrupt) as exc:
            reason = str(exc) or type(exc).__name__
            print(f"Cannot publish M3 {status} report {self.path}: {reason}", file=sys.stderr)

    @contextmanager
    def preflight(self):
        try:
            with collect_reads(self._data["preflight_reads"]["ranges"]):
                yield
        except SystemExit as exc:
            self._publish_failure("BLOCKED", "preflight", str(exc))
            raise
        except (OSError, KeyboardInterrupt) as exc:
            reason = str(exc) or type(exc).__name__
            self._publish_failure("BLOCKED", "preflight", reason)
            raise SystemExit(f"BLOCKED M3 preflight: {reason}") from exc

    def start_preflight(self, firmware):
        files = {kind: {"path": str(path), "sha256": None} for kind, path in firmware.items()}
        self._inputs["firmware"] = self._data["firmware"] = files
        self._publish("RUNNING", "preflight")

    def set_revision(self, revision):
        self._data["revision"] = revision

    def record_digest(self, profile, kind, digest):
        self._inputs[profile][kind]["sha256"] = digest

    def _logs(self, directory):
        snapshot = {}

        def record(path, fd=None):
            try:
                info = os.stat(path if fd is None else path.name, dir_fd=fd, follow_symlinks=False)
            except FileNotFoundError:
                return  # Removed between enumeration and stat.
            if stat.S_ISREG(info.st_mode):
                snapshot[path] = (info.st_mtime_ns, info.st_ctime_ns, info.st_size, info.st_ino)

        for path in directory.glob("*installer*.*"):
            if path.suffix in (".log", ".json"):
                record(path)
        if "desktop" in self._inputs:
            for folder in directory.glob("desktop-uefi-*"):
                # Pin the directory so a concurrent symlink swap cannot redirect stat.
                try:
                    fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
                except OSError as exc:
                    if exc.errno not in (errno.ENOENT, errno.ENOTDIR, errno.ELOOP):
                        raise
                    continue
                try:
                    for name in os.listdir(fd):
                        path = folder / name
                        if path.suffix in (".log", ".json", ".ppm"):
                            record(path, fd)
                finally:
                    os.close(fd)
        return snapshot

    @contextmanager
    def stage(self, name, directory=None):
        if directory is None:
            directory = self.path.parent
        entry = dict(name=name, status="RUNNING", duration_s=None, artifacts=[], error=None,
                     image_reads={"ranges": []})
        self._data["stages"].append(entry)
        start = time.monotonic()
        end = None
        previous = None
        failure = None
        try:
            self._publish("RUNNING", name)
            print(f"RUN M3 {name}", flush=True)
            try:
                previous = self._logs(directory)
                with collect_reads(entry["image_reads"]["ranges"]):
                    yield
            except (Exception, SystemExit, KeyboardInterrupt) as exc:
                failure = exc
            end = time.monotonic()
            entry["duration_s"] = end - start
            if previous is not None:
                try:
                    current = self._logs(directory)
                    paths = sorted((p for p in current if current[p] != previous.get(p)), key=current.get)
                    entry["artifacts"] = list(map(str, paths))
                except OSError as exc:
                    failure = failure or exc
            if failure is None:
                entry["status"] = "PASS"
                self._publish("RUNNING")
                print(f"DONE M3 {name}: {end - start:.3f}s", flush=True)
                self._passed.append(name)
                return
        except KeyboardInterrupt as exc:
            failure = failure or exc
            if end is None:
                end = time.monotonic()
            entry["duration_s"] = end - start

        # SystemExit and the JSON report do not render traceback notes automatically.
        reason = "\n".join([str(failure) or type(failure).__name__, *getattr(failure, "__notes__", ())])
        entry.update(status="FAIL", error=reason)
        self._publish_failure("FAIL", name, reason)
        artifacts = "\n".join(entry["artifacts"]) or "none"
        raise SystemExit(f"FAIL M3 {name}: {reason}\nStage: {end - start:.3f}s, total: {end - self._start:.3f}s\n"
                         f"Logs:\n{artifacts}\n"
                         f"Passed: {', '.join(self._passed) or 'none'}") from failure

    def finish(self):
        self._publish("PASS")
        print(f"PASS M3: {', '.join(self._passed)} (total: {self._data['duration_s']:.3f}s)", flush=True)
