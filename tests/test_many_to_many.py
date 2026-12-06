import bz2
import gzip
import lzma
import os
from pathlib import Path
import random
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

try:
    from compression.zstd import compress as zstd_compress
except ImportError:
    zstd_compress = None


ROOT = Path(__file__).resolve().parents[1]
EXE = Path(os.environ.get("RLING_EXE", ROOT / ("rling.exe" if os.name == "nt" else "rling")))
COMPRESSORS = [gzip.compress, lzma.compress, bz2.compress]
if zstd_compress is not None:
    COMPRESSORS.append(zstd_compress)


def set_creation_time(path, unix_ns):
    import ctypes
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateFileW.restype = wintypes.HANDLE
    handle = kernel32.CreateFileW(str(path), 0x100, 0, None, 3, 0x80, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        ticks = unix_ns // 100 + 116444736000000000
        created = wintypes.FILETIME(ticks & 0xFFFFFFFF, ticks >> 32)
        if not kernel32.SetFileTime(wintypes.HANDLE(handle), ctypes.byref(created), None, None):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        kernel32.CloseHandle(wintypes.HANDLE(handle))


class ManyToManyTests(unittest.TestCase):
    def setUp(self):
        self.workspace = tempfile.TemporaryDirectory(prefix="rling-test-", dir=ROOT)
        self.addCleanup(self.workspace.cleanup)
        self.folder = Path(self.workspace.name)

    def file(self, name, data):
        path = self.folder / name
        path.write_bytes(data)
        return path

    def run_rling(self, *args, success=True):
        command = [str(EXE), *map(str, args)]
        with subprocess.Popen(command, cwd=self.folder, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
            try:
                stdout, stderr = process.communicate(timeout=90)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate()
                raise
            finally:
                # Windows cannot unlink the existing -f mappings while open.
                for name in (f"rling{process.pid}.db", f"rlingi{process.pid}.db"):
                    (ROOT / name).unlink(missing_ok=True)
            result = subprocess.CompletedProcess(command, process.returncode, stdout, stderr)
        if success:
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        else:
            self.assertNotEqual(result.returncode, 0)
        return result

    def assert_no_staging_files(self):
        self.assertEqual(list(self.folder.glob("*.rling-*.tmp")), [])

    def test_oldest_file_keeps_shared_lines_and_times_are_preserved(self):
        for mode in ([], ["-f"]):
            with self.subTest(mode=mode):
                for path in self.folder.iterdir():
                    path.unlink()
                older = self.file("z-older.txt", b"shared\nolder\nshared\n")
                newer = self.file("a-newer.txt", b"newer\nshared\n")
                os.utime(older, ns=(1_000_000_000, 1_000_000_000))
                os.utime(newer, ns=(2_000_000_000, 2_000_000_000))
                if os.name == "nt":
                    set_creation_time(older, 1_000_000_000)
                    set_creation_time(newer, 2_000_000_000)
                before = older.stat()
                self.run_rling(*mode, self.folder / "*", self.folder / "*")
                self.assertEqual(older.read_bytes(), b"shared\nolder\n")
                self.assertEqual(newer.read_bytes(), b"newer\n")
                after = older.stat()
                self.assertEqual(after.st_mtime_ns, before.st_mtime_ns)
                if os.name == "nt":
                    self.assertEqual(after.st_birthtime_ns, before.st_birthtime_ns)
                    self.assertEqual(newer.stat().st_mtime_ns, 2_000_000_000)

    def test_in_memory_mode_switches_to_disk_when_over_memory_limit(self):
        long = lambda ch: ch * 300_000 + "\n"
        body = (long("L") + "".join(f"{i}\n" for i in range(1, 400_001)) + long("M") +
                "".join(f"{i}\n" for i in range(400_001, 800_001)) + long("E"))
        # Samples land on the long lines, so only the exact count exceeds 125 MB.
        for limit, message in (("1m", b"exceeds the limit"), ("125000000", b"exceeds the many-to-many memory limit")):
            with self.subTest(limit=limit):
                for path in self.folder.iterdir():
                    path.unlink()
                first = self.file("a.txt", body.encode())
                second = self.file("b.txt", b"1\n2\nzz\n2\n")
                result = self.run_rling("-M", limit, self.folder / "*", self.folder / "*")
                self.assertIn(message, result.stderr)
                self.assertIn(b"switching to disk-backed mode", result.stderr)
                self.assertIn(b"Rewriting    [", result.stderr)
                self.assertEqual(first.read_bytes(), body.encode())
                self.assertEqual(second.read_bytes(), b"zz\n")

    def test_disk_mode_parallel_readers_still_keep_oldest(self):
        shared = b"".join(b"s%d\n" % i for i in range(300_000))
        half = b"".join(b"s%d\n" % i for i in range(150_000))
        older = self.file("z-older.txt", b"o1\n" + half + b"o1\n")
        newer = self.file("a-newer.txt", shared + b"n1\n" + shared)
        small = self.file("m-small.txt", b"s5\nm1\n")
        for path, stamp in ((older, 1), (newer, 2), (small, 3)):
            os.utime(path, ns=(stamp * 1_000_000_000, stamp * 1_000_000_000))
            if os.name == "nt":
                set_creation_time(path, stamp * 1_000_000_000)
        result = self.run_rling("-f", "-j", "8", "-M", "1m", "-T", self.folder,
                                self.folder / "*", self.folder / "*")
        self.assertIn(b"3 readers", result.stderr)
        self.assertEqual(older.read_bytes(), b"o1\n" + half)
        self.assertEqual(newer.read_bytes(), shared[len(half):] + b"n1\n")
        self.assertEqual(small.read_bytes(), b"m1\n")

    def test_matched_directories_are_processed_recursively(self):
        top = self.file("top.txt", b"shared\ntop\n")
        os.utime(top, ns=(1_000_000_000, 1_000_000_000))
        if os.name == "nt":
            set_creation_time(top, 1_000_000_000)
        (self.folder / "sub" / "deeper").mkdir(parents=True)
        middle = self.file("sub/mid.txt", b"shared\nmid\ntop\n")
        deep = self.file("sub/deeper/deep.txt", b"mid\ndeep\nshared\n")
        if os.name == "nt":
            junction = self.folder / "loop"
            subprocess.run(["cmd", "/c", "mklink", "/J", str(junction), str(self.folder)],
                           check=True, capture_output=True)
            self.addCleanup(os.rmdir, junction)
        for mode in ([], ["-f"]):
            with self.subTest(mode=mode):
                result = self.run_rling(*mode, self.folder / "*", self.folder / "*")
                self.assertEqual(top.read_bytes(), b"shared\ntop\n")
                self.assertEqual(middle.read_bytes() + deep.read_bytes(), b"mid\ndeep\n")
                if os.name == "nt":
                    self.assertIn(b"Not following linked directory", result.stderr)
        self.file("sub/deeper/again.txt", b"deep\nnew\n")
        self.run_rling("-m", self.folder / "sub")
        self.assertEqual((self.folder / "sub/deeper/again.txt").read_bytes(), b"new\n")

    def test_single_operand_selects_many_to_many(self):
        (self.folder / "sub").mkdir()
        first = self.file("a.txt", b"shared\na1\nshared\n")
        second = self.file("sub/b.txt", b"b1\nshared\n")
        for operand in (self.folder / "*", self.folder, first):
            with self.subTest(operand=operand):
                self.run_rling(operand)
        self.assertEqual(first.read_bytes() + second.read_bytes(), b"shared\na1\nb1\n")
        self.run_rling("stdin", success=False)

    def test_unicode_file_names(self):
        (self.folder / "Город").mkdir()
        first = self.file("日本.txt", b"shared\na1\n")
        second = self.file("Город/ŻółŤ.txt", b"shared\nb1\n")
        self.run_rling(self.folder / "*")
        lines = (first.read_bytes() + second.read_bytes()).splitlines()
        self.assertEqual(sorted(lines), [b"a1", b"b1", b"shared"])

    def test_extension_filter(self):
        (self.folder / "sub").mkdir()
        first = self.file("a.txt", b"shared\na1\n")
        second = self.file("sub/b.LST", b"shared\nb1\n")
        skipped = self.file("c.csv", b"shared\nc1\n")
        locked = self.file("sub/d.jpg", b"shared\n")
        os.chmod(locked, stat.S_IREAD)
        try:
            with tempfile.TemporaryDirectory() as scratch:
                for disk in ((), ("-f", "-T", scratch)):
                    with self.subTest(disk=bool(disk)):
                        self.run_rling(*disk, "-e", "txt", "--ext=.lst", self.folder)
                        lines = (first.read_bytes() + second.read_bytes()).splitlines()
                        self.assertEqual(sorted(lines), [b"a1", b"b1", b"shared"])
                        self.assertEqual(skipped.read_bytes(), b"shared\nc1\n")
            self.run_rling("-e", "doc", self.folder, success=False)
        finally:
            os.chmod(locked, stat.S_IWRITE | stat.S_IREAD)

    def test_summary_reports_removed_lines(self):
        with tempfile.TemporaryDirectory() as scratch:
            for disk in ((), ("-f", "-T", scratch)):
                with self.subTest(disk=bool(disk)):
                    for name, data in (("a.txt", b"x\ny\nx\n"), ("b.txt", b"y\r\nz\r\n"), ("c.txt", b"x\n")):
                        (self.folder / name).write_bytes(data)
                    report = self.run_rling(*disk, self.folder).stderr.decode()
                    for expected in ("Files processed:          3", "Files with lines removed: 3",
                                     "Files changed:            3", "Files now empty:          1",
                                     "Lines read:               6", "Unique lines kept:        3",
                                     "Duplicate lines removed:  3 (50.00%)",
                                     "Bytes before:             14", "Bytes after:              6 (saved 8, 57.14%)"):
                        self.assertIn(expected, report)

    @unittest.skipUnless(os.name == "nt", "Windows find-data buffer limit")
    def test_names_longer_than_260_utf8_bytes(self):
        long_name = self.folder / ("ภาษาไทย" * 13 + ".doc")
        long_name.write_bytes(b"ignored\n")
        self.assertGreater(len(long_name.name.encode()), 260)
        kept = self.file("a.txt", b"x\nx\n")
        self.run_rling("-e", "txt", self.folder / "*")
        self.run_rling("-e", "txt", self.folder)
        self.assertEqual(kept.read_bytes(), b"x\n")
        self.assertEqual(long_name.read_bytes(), b"ignored\n")

    @unittest.skipUnless(os.name == "nt", "Windows MAX_PATH handling")
    def test_paths_longer_than_max_path(self):
        import winreg
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Control\FileSystem") as key:
                if winreg.QueryValueEx(key, "LongPathsEnabled")[0] != 1:
                    self.skipTest("LongPathsEnabled is off")
        except OSError:
            self.skipTest("LongPathsEnabled is unavailable")
        deep = self.folder / ("a" * 120) / ("b" * 120) / ("c" * 60)
        deep.mkdir(parents=True)
        long_file = deep / "long.txt"
        short_file = self.folder / "short.txt"
        self.assertGreater(len(str(long_file)), 300)
        with tempfile.TemporaryDirectory() as scratch:
            for disk in ((), ("-f", "-T", scratch)):
                with self.subTest(disk=bool(disk)):
                    long_file.write_bytes(b"shared\nlong\n")
                    short_file.write_bytes(b"shared\nshort\n")
                    report = self.run_rling(*disk, self.folder).stderr.decode()
                    self.assertIn("Lines read:               4", report)
                    lines = (long_file.read_bytes() + short_file.read_bytes()).splitlines()
                    self.assertEqual(sorted(lines), [b"long", b"shared", b"short"])

    def test_progress_bar_replaces_per_file_lines(self):
        for n in range(4200):
            self.file(f"f{n}.txt", b"shared\nline%d\n" % n)
        with tempfile.TemporaryDirectory() as scratch:
            for args, bars, absent, read in (
                    (("--stage-all",), ("Estimating [", "Reading   [", "Writing   [", "Verifying [", "Replacing ["),
                     (), "8,400"),
                    ((), ("Estimating [", "Reading   [", "Writing   ["), ("Verifying [", "Replacing ["), "4,201"),
                    (("-f", "-T", scratch), ("Partitioning [", "Rewriting    ["), (), "4,201")):
                with self.subTest(args=args):
                    report = self.run_rling(*args, self.folder).stderr.decode()
                    for bar in bars:
                        self.assertIn(bar, report)
                    for bar in absent:
                        self.assertNotIn(bar, report)
                    self.assertNotIn("Reading many-to-many input", report)
                    self.assertNotIn("Partitioning \"", report)
                    self.assertIn("Lines read:               %s" % read, report)
        report = self.run_rling("-v", self.folder / "f1.txt").stderr.decode()
        self.assertIn("Reading many-to-many input", report)
        self.assertNotIn("Reading   [", report)
        total = sum(len(p.read_bytes().splitlines()) for p in self.folder.glob("*.txt"))
        self.assertEqual(total, 4201)

    def test_unchanged_files_are_not_rewritten(self):
        (self.folder / "sub" / "deeper").mkdir(parents=True)
        older = self.file("older.txt", b"shared\nolder\n")
        newer = self.file("sub/deeper/newer.txt", b"shared\nnewer\n")
        alone = self.file("sub/alone.txt", b"alone\n")
        if os.name == "nt":
            set_creation_time(older, 1_000_000_000)
            set_creation_time(newer, 1_100_000_000)
            set_creation_time(alone, 1_200_000_000)
        else:
            os.utime(older, (1_000_000_000, 1_000_000_000))
            os.utime(newer, (1_100_000_000, 1_100_000_000))
            os.utime(alone, (1_200_000_000, 1_200_000_000))
        before = {p: os.stat(p).st_ino for p in (older, newer, alone)}
        for mode in ((), ("-b",)):
            with self.subTest(mode=mode):
                report = self.run_rling(*mode, "-j", "4", self.folder).stderr.decode()
                self.assertIn("Files changed:            %d" % (0 if mode else 1), report)
        self.assertEqual(older.read_bytes(), b"shared\nolder\n")
        self.assertEqual(newer.read_bytes(), b"newer\n")
        self.assertEqual(alone.read_bytes(), b"alone\n")
        self.assertEqual(os.stat(older).st_ino, before[older])
        self.assertEqual(os.stat(alone).st_ino, before[alone])
        # rewritten in place, like upstream rling's output: same file
        self.assertEqual(os.stat(newer).st_ino, before[newer])

    def test_ordinary_files_resembling_staging_names_are_processed(self):
        for mode in ([], ["-f"]):
            with self.subTest(mode=mode):
                for path in self.folder.iterdir():
                    path.unlink()
                first = self.file("a.txt", b"shared\nfirst\n")
                lookalikes = [
                    self.file("notes.rling-backup.tmp", b"shared\nnotes\nnotes\n"),
                    self.file("orphan.rling-1-0.tmp", b"first\norphan\n"),
                ]
                self.run_rling(*mode, self.folder / "*", self.folder / "*")
                self.assertEqual(first.read_bytes(), b"shared\nfirst\n")
                self.assertEqual(lookalikes[0].read_bytes(), b"notes\n")
                self.assertEqual(lookalikes[1].read_bytes(), b"orphan\n")

    def test_leftover_staging_files_of_finished_runs_are_removed(self):
        finished = subprocess.Popen([sys.executable, "-c", "pass"])
        finished.wait()
        dead = finished.pid
        running = subprocess.Popen([str(EXE), "stdin", "stdout"], stdin=subprocess.PIPE,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(running.wait)
        self.addCleanup(running.stdin.close)
        self.addCleanup(running.kill)
        for mode in ([], ["-f", "-T", self.folder]):
            with self.subTest(mode=mode):
                for path in self.folder.iterdir():
                    shutil.rmtree(path) if path.is_dir() else path.unlink()
                sub = self.folder / "sub"
                sub.mkdir()
                original = self.file("a.txt", b"one\n")
                stale = [self.file(f"a.txt.rling-{dead}-0.tmp", b"stale\n"),
                         self.file(f"sub/b.txt.rling-{dead}-3.tmp", b"stale\n")]
                (sub / "b.txt").write_bytes(b"two\n")
                kept = {
                    # staging file of a rling that is still running
                    self.file(f"a.txt.rling-{running.pid}-0.tmp", b"live\n"): b"live\n",
                    # right shape, but its original does not exist
                    self.file(f"gone.txt.rling-{dead}-0.tmp", b"x\n"): b"x\n",
                    # other .tmp files are never touched
                    self.file("a.txt.tmp", b"y\n"): b"y\n",
                    self.file(f"a.txt.rling-{dead}.tmp", b"z\n"): b"z\n",
                    self.file(f"a.txt.rling-{dead}-0.tmp.bak", b"w\n"): b"w\n",
                    self.file(f"a.txt.rling-{dead}-0x.tmp", b"v\n"): b"v\n",
                    self.file("report.tmp", b"u\n"): b"u\n",
                }
                result = self.run_rling(*mode, "-e", "txt", self.folder)
                for path in stale:
                    self.assertFalse(path.exists(), path)
                for path, data in kept.items():
                    self.assertEqual(path.read_bytes(), data, path)
                self.assertEqual(original.read_bytes(), b"one\n")
                report = result.stderr.decode()
                self.assertIn("Leftover temp files removed: 2", report)
                self.assertIn("Temp files left in place:    1", report)

    @unittest.skipUnless(os.name == "nt", "console control events are Windows-only")
    def test_interrupt_removes_only_this_runs_staging_files(self):
        import signal
        line = b"%08d-padding-to-make-the-files-large-enough\n"
        for mode in ([], ["--stage-all"], ["-f", "-T", self.folder]):
            with self.subTest(mode=mode):
                for path in self.folder.iterdir():
                    path.unlink()
                shared = b"".join(line % i for i in range(20000))
                oldest = self.file("000.txt", shared)
                os.utime(oldest, ns=(1_000_000_000, 1_000_000_000))
                set_creation_time(oldest, 1_000_000_000)
                originals = {}
                for n in range(1, 120):
                    data = shared + b"".join(line % (n * 100000 + i) for i in range(20000))
                    originals[self.file(f"{n:03}.txt", data)] = data
                deduped = {path: data[len(shared):] for path, data in originals.items()}
                foreign = self.file("000.txt.rling-1-0.tmp.keep", b"foreign\n")
                process = subprocess.Popen([str(EXE), *map(str, mode), "-j", "1", self.folder],
                                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                           creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
                staged = f".rling-{process.pid}-"

                def started():
                    if mode:
                        return any(staged in p.name for p in self.folder.iterdir())
                    # in place: wait until the first file has been rewritten
                    return any(p.stat().st_size != len(d) for p, d in originals.items())
                try:
                    while process.poll() is None and not started():
                        pass
                    if process.poll() is not None:
                        self.skipTest("run finished before it could be interrupted")
                    process.send_signal(signal.CTRL_BREAK_EVENT)
                    _, stderr = process.communicate(timeout=60)
                except BaseException:
                    process.kill()
                    process.communicate()
                    raise
                self.assertEqual(process.returncode, 130, stderr.decode(errors="replace"))
                self.assertIn(b"Interrupted: removing" if mode else b"Interrupted.", stderr)
                self.assertEqual([p.name for p in self.folder.iterdir() if staged in p.name], [])
                self.assertEqual(foreign.read_bytes(), b"foreign\n")
                self.assertEqual(oldest.read_bytes(), shared)
                for path, data in originals.items():
                    self.assertIn(path.read_bytes(), (data, deduped[path]), path)

    def test_exact_two_wildcard_command(self):
        first = self.file("a.txt", b"apple\nbanana\napple\n")
        second = self.file("b.txt", b"banana\ncherry\napple\ncherry\n")
        (self.folder / "directory").mkdir()
        pattern = str(self.folder / "*")
        self.run_rling(pattern, pattern)
        self.assertEqual(first.read_bytes(), b"apple\nbanana\n")
        self.assertEqual(second.read_bytes(), b"cherry\n")
        self.assert_no_staging_files()
        self.run_rling(pattern, pattern)
        self.assertEqual(first.read_bytes(), b"apple\nbanana\n")
        self.assertEqual(second.read_bytes(), b"cherry\n")

    def test_explicit_mode_overlapping_patterns_and_aliases(self):
        first = self.file("a file.txt", b"shared\nfirst\n")
        second = self.file("b file.txt", b"second\nshared\n")
        self.run_rling("--many-to-many", second, self.folder / "*.txt", first,
                       self.folder / "." / "a file.txt")
        self.assertEqual(first.read_bytes(), b"shared\nfirst\n")
        self.assertEqual(second.read_bytes(), b"second\n")

    def test_distinct_sets_are_one_union_not_removal_lists(self):
        first = self.file("left.txt", b"left\nshared\n")
        second = self.file("right.txt", b"shared\nright\n")
        self.run_rling(self.folder / "left*.txt", self.folder / "right*.txt")
        self.assertEqual(first.read_bytes(), b"left\nshared\n")
        self.assertEqual(second.read_bytes(), b"right\n")

    def test_file_boundaries_empty_lines_and_crlf_in_both_modes(self):
        for mode, jobs in (([], "1"), ([], "2"), ([], "8"), (["-b"], "2"), (["-f"], "1")):
            with self.subTest(mode=mode, jobs=jobs):
                empty = self.file("a.txt", b"")
                first = self.file("b.txt", b"one\r\n\r\ntwo")
                second = self.file("c.txt", b"two\n\nthree\r\nthree")
                third = self.file("d.txt", b"four\r\nfive\r\nfour")
                self.run_rling("-m", "--file-jobs", jobs, *mode, self.folder / "*.txt")
                self.assertEqual(empty.read_bytes(), b"")
                # loses no lines: left exactly as it was
                self.assertEqual(first.read_bytes(), b"one\r\n\r\ntwo")
                self.assertEqual(second.read_bytes(), b"three\n")
                self.assertEqual(third.read_bytes(), b"four\nfive\n")
                self.assert_no_staging_files()

    def test_all_empty_files(self):
        first = self.file("a.txt", b"")
        second = self.file("b.txt", b"")
        self.run_rling("-m", first, second)
        self.assertEqual(first.read_bytes(), b"")
        self.assertEqual(second.read_bytes(), b"")

    def test_binary_all_lines_removed_from_later_files(self):
        first = self.file("a.txt", b"z\nx\nz\n")
        second = self.file("b.txt", b"x\nz\n")
        self.run_rling("-bm", first, second)
        self.assertEqual(first.read_bytes(), b"z\nx\n")
        self.assertEqual(second.read_bytes(), b"")

    def test_missing_patterns_do_not_stop_valid_files(self):
        first = self.file("a.txt", b"same\nsame\n")
        result = self.run_rling("-m", first, self.folder / "missing*.txt", success=False)
        self.assertEqual(result.returncode, 3)
        self.assertEqual(first.read_bytes(), b"same\n")
        self.assert_no_staging_files()

    def test_long_basename_stages_without_exceeding_component_limit(self):
        long_file = self.file("a" * 240 + ".txt", b"long\nlong\nshared\n")
        other = self.file("b.txt", b"other\nother\n")
        for mode in (("-f",), ("--stage-all",)):
            with self.subTest(mode=mode):
                long_file.write_bytes(b"long\nlong\nshared\n")
                other.write_bytes(b"other\nother\n")
                self.run_rling(*mode, "-m", long_file, other)
                self.assertEqual(long_file.read_bytes(), b"long\nshared\n")
                self.assertEqual(other.read_bytes(), b"other\n")
                self.assertEqual(list(self.folder.glob(".rling-stage-*.tmp")), [])
                self.assert_no_staging_files()

    @unittest.skipUnless(os.name == "nt", "Windows sharing violations")
    def test_locked_input_is_reported_and_other_files_finish(self):
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.restype = wintypes.HANDLE
        bad = self.file("a.txt", b"shared\nbad\nshared\n")
        good = self.file("b.txt", b"shared\ngood\nshared\n")
        for mode in ((), ("-f",), ("--stage-all",)):
            with self.subTest(mode=mode):
                good.write_bytes(b"shared\ngood\nshared\n")
                handle = kernel.CreateFileW(str(bad), 0x80000000, 0, None, 3, 0, None)
                self.assertNotEqual(handle, wintypes.HANDLE(-1).value)
                try:
                    result = self.run_rling(*mode, "-m", bad, good, success=False)
                finally:
                    kernel.CloseHandle(wintypes.HANDLE(handle))
                self.assertEqual(result.returncode, 3, result.stderr.decode(errors="replace"))
                self.assertEqual(bad.read_bytes(), b"shared\nbad\nshared\n")
                self.assertEqual(good.read_bytes(), b"shared\ngood\n")
                self.assertIn(b"File/directory errors:    1", result.stderr)
                self.assert_no_staging_files()

    @unittest.skipUnless(os.name == "nt", "Windows suspended process")
    def test_staging_failure_continues_and_preserves_original(self):
        import ctypes
        from ctypes import wintypes
        nt = ctypes.WinDLL("ntdll")
        nt.NtResumeProcess.argtypes = [wintypes.HANDLE]
        for mode in (("-f",), ("--stage-all",)):
            with self.subTest(mode=mode):
                bad = self.file("a.txt", b"shared\nbad\nshared\n")
                good = self.file("b.txt", b"good\ngood\n")
                command = [str(EXE), *mode, "-m", "-j", "4", str(bad), str(good)]
                with subprocess.Popen(command, cwd=self.folder, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, creationflags=4) as process:
                    blocker = self.folder / f"a.txt.rling-{process.pid}-0.tmp"
                    try:
                        blocker.mkdir()
                        self.assertEqual(nt.NtResumeProcess(wintypes.HANDLE(process._handle)), 0)
                        stdout, stderr = process.communicate(timeout=90)
                    finally:
                        if process.poll() is None:
                            process.kill()
                            process.communicate()
                        blocker.rmdir()
                self.assertEqual(process.returncode, 3, stderr.decode(errors="replace"))
                self.assertEqual(bad.read_bytes(), b"shared\nbad\nshared\n")
                self.assertEqual(good.read_bytes(), b"good\n")
                log = self.folder / f"rling-errors-{process.pid}.log"
                self.assertIn("a.txt", log.read_text())
                self.assertIn(b"File/directory errors:    1", stderr)
                self.assertIn(b"Duplicate lines removed:  1 ", stderr)
                self.assert_no_staging_files()

    @unittest.skipUnless(os.name == "nt", "Windows delete sharing")
    def test_replacement_failure_continues_and_preserves_original(self):
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.restype = wintypes.HANDLE
        for mode in ((), ("-f",), ("--stage-all",)):
            with self.subTest(mode=mode):
                bad = self.file("a.txt", b"bad\nbad\n")
                good = self.file("b.txt", b"good\ngood\n")
                handle = kernel.CreateFileW(str(bad), 0x80000000, 1, None, 3, 0, None)
                self.assertNotEqual(handle, wintypes.HANDLE(-1).value)
                try:
                    result = self.run_rling(*mode, "-m", "-j", "4", bad, good, success=False)
                finally:
                    kernel.CloseHandle(wintypes.HANDLE(handle))
                self.assertEqual(result.returncode, 3, result.stderr.decode(errors="replace"))
                self.assertEqual(bad.read_bytes(), b"bad\nbad\n")
                self.assertEqual(good.read_bytes(), b"good\n")
                self.assertIn(b"File/directory errors:    1", result.stderr)
                self.assert_no_staging_files()

    @unittest.skipUnless(os.name == "nt", "Windows byte-range read errors")
    def test_partial_read_failure_cannot_remove_other_files_keeper(self):
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.restype = wintypes.HANDLE
        # Outside the checking/sampling regions; the first partition buffer
        # is emitted before the next read hits this locked byte.
        bad_data = b"shared\n" * 2_000_000
        for mode in ((), ("-f",)):
            with self.subTest(mode=mode):
                bad = self.file("a.txt", bad_data)
                good = self.file("b.txt", b"shared\ngood\nshared\n")
                set_creation_time(bad, 1_000_000_000)
                set_creation_time(good, 2_000_000_000)
                handle = kernel.CreateFileW(str(bad), 0xC0000000, 7, None, 3, 0, None)
                self.assertNotEqual(handle, wintypes.HANDLE(-1).value)
                self.assertTrue(kernel.LockFile(wintypes.HANDLE(handle), 5 * 1024 * 1024, 0, 1, 0))
                try:
                    result = self.run_rling(*mode, "-m", "-j", "1", bad, good, success=False)
                finally:
                    kernel.CloseHandle(wintypes.HANDLE(handle))
                self.assertEqual(result.returncode, 3, result.stderr.decode(errors="replace"))
                self.assertEqual(bad.read_bytes(), bad_data)
                self.assertEqual(good.read_bytes(), b"shared\ngood\n")
                self.assertIn(b"File/directory errors:    1", result.stderr)
                self.assert_no_staging_files()

    @unittest.skipUnless(os.name == "nt", "Windows shared byte-range lock")
    def test_in_place_write_failure_saves_recovery_and_continues(self):
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.restype = wintypes.HANDLE
        bad = self.file("a.txt", b"bad\nbad\n")
        good = self.file("b.txt", b"good\ngood\n")
        handle = kernel.CreateFileW(str(bad), 0x80000000, 7, None, 3, 0, None)
        self.assertNotEqual(handle, wintypes.HANDLE(-1).value)
        # A shared byte lock permits reading but denies the in-place write.
        overlapped = ctypes.create_string_buffer(32)
        try:
            self.assertTrue(kernel.LockFileEx(wintypes.HANDLE(handle), 0, 0, 1, 0,
                                             ctypes.byref(overlapped)))
            result = self.run_rling("-m", "-T", self.folder, bad, good, success=False)
        finally:
            kernel.CloseHandle(wintypes.HANDLE(handle))
        self.assertEqual(result.returncode, 3, result.stderr.decode(errors="replace"))
        self.assertEqual(good.read_bytes(), b"good\n")
        recovery = list(self.folder.glob("rling-recovery-*.txt"))
        self.assertEqual(len(recovery), 1, result.stderr.decode(errors="replace"))
        self.assertEqual(recovery[0].read_bytes(), b"bad\n")
        self.assertIn(b"complete result saved", result.stderr)
        self.assert_no_staging_files()

    def test_compressed_in_place_input_is_skipped_and_others_processed(self):
        for mode in ([], ["-f"]):
            for compress in COMPRESSORS:
                with self.subTest(mode=mode, compress=compress):
                    for path in self.folder.iterdir():
                        path.unlink()
                    first = self.file("a.txt", b"same\nsame\n")
                    second = self.file("c.txt", b"third\nthird\n")
                    data = compress(b"same\nother\n")
                    compressed = self.file("b.dat", data)
                    result = self.run_rling("-m", *mode, first, compressed, second, success=False)
                    self.assertEqual(result.returncode, 2)
                    stderr = result.stderr.decode(errors="replace")
                    self.assertIn("skipping compressed file", stderr)
                    self.assertIn("Files skipped (compressed, left unchanged): 1", stderr)
                    self.assertEqual(first.read_bytes(), b"same\n")
                    self.assertEqual(second.read_bytes(), b"third\n")
                    self.assertEqual(compressed.read_bytes(), data)
                    self.assert_no_staging_files()

    def test_only_compressed_inputs_change_nothing(self):
        data = gzip.compress(b"same\nsame\n")
        compressed = self.file("b.txt", data)
        for mode in ([], ["-f"]):
            with self.subTest(mode=mode):
                result = self.run_rling("-m", *mode, compressed, success=False)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(compressed.read_bytes(), data)
                self.assert_no_staging_files()

    def test_incompatible_options_do_not_truncate_duplicate_file(self):
        first = self.file("a.txt", b"same\nsame\n")
        other = self.file("b.txt", b"important\n")
        for option in ("-n", "-c", "-s", "-L", "-2"):
            with self.subTest(option=option):
                self.run_rling("-m", option, first, success=False)
                self.assertEqual(first.read_bytes(), b"same\nsame\n")
        self.run_rling("-m", "-D", other, first, success=False)
        self.assertEqual(other.read_bytes(), b"important\n")

    def test_hard_links_rejected_without_changes(self):
        first = self.file("a.txt", b"same\nsame\n")
        alias = self.folder / "b.txt"
        os.link(first, alias)
        self.run_rling("-m", first, alias, success=False)
        self.assertEqual(first.read_bytes(), b"same\nsame\n")
        self.assertEqual(alias.read_bytes(), b"same\nsame\n")

    def test_invalid_parallel_counts_leave_inputs_unchanged(self):
        first = self.file("a.txt", b"same\nsame\n")
        for jobs in ("0", "257", "-1", "abc"):
            with self.subTest(jobs=jobs):
                self.run_rling("-m", "-j", jobs, first, success=False)
                self.assertEqual(first.read_bytes(), b"same\nsame\n")

    def test_parallel_global_first_occurrence(self):
        rng = random.Random(17)
        data = [f"line-{rng.randrange(45000)}".encode() for _ in range(180000)]
        seen = set()
        expected = []
        for offset in range(0, len(data), 60000):
            unique = []
            for line in data[offset:offset + 60000]:
                if line not in seen:
                    unique.append(line)
                    seen.add(line)
            expected.append(b"".join(line + b"\n" for line in unique))
        for mode in ([], ["-b"]):
            with self.subTest(mode=mode):
                files = [
                    self.file(f"{i}.txt", b"".join(line + b"\n" for line in data[i * 60000:(i + 1) * 60000]))
                    for i in range(3)
                ]
                self.run_rling("-m", "-t", "8", *mode, self.folder / "*.txt")
                self.assertEqual([path.read_bytes() for path in files], expected)

    def test_disk_mode_splits_partitions_and_skips_unchanged_files(self):
        rng = random.Random(23)
        lines = [b"w%d" % rng.randrange(60000) + rng.choice([b"", b"\r", b"\r\r"]) for _ in range(150000)]
        lines[5] = b"a\rb"
        lines[9] = b"ab"
        def normal(line):
            # rling drops one trailing CR, then treats "\r<byte>" as "<byte>".
            line = line[:-1] if line.endswith(b"\r") else line
            out, i = bytearray(), 0
            while i < len(line):
                c, i = line[i], i + 1
                if c == 13 and i < len(line):
                    c, i = line[i], i + 1
                out.append(c)
            return bytes(out)

        expected, seen = [], set()
        for offset in range(0, len(lines), 50000):
            kept = []
            for line in lines[offset:offset + 50000]:
                if normal(line) not in seen:
                    seen.add(normal(line))
                    kept.append(line[:-1] if line.endswith(b"\r") else line)
            expected.append(b"".join(line + b"\n" for line in kept))
        files = [self.file(f"{i}.txt", b"".join(line + b"\n" for line in lines[i * 50000:(i + 1) * 50000]))
                 for i in range(3)]
        clean = self.file("z.txt", b"only-here\n")
        leftover = self.file("0.txt.rling-1-0.tmp", b"w1\nw2\n")
        os.utime(clean, ns=(1_000_000_000, 1_000_000_000))
        result = self.run_rling("-f", "-M", "1m", "-T", self.folder, self.folder / "*", self.folder / "*")
        self.assertIn(b"splitting", result.stderr)
        self.assertEqual([path.read_bytes() for path in files], expected)
        self.assertEqual(clean.read_bytes(), b"only-here\n")
        self.assertEqual(clean.stat().st_mtime_ns, 1_000_000_000)
        # pid 1 is not a running rling, so its leftover staging file is removed.
        self.assertFalse(leftover.exists())
        self.assertIn(b"Leftover temp files removed: 1", result.stderr)
        self.assertEqual(sorted(p.name for p in self.folder.iterdir()), ["0.txt", "1.txt", "2.txt", "z.txt"])

    @unittest.skipUnless(os.name == "nt", "directory junctions are Windows-only")
    def test_same_file_through_junction_is_processed_once(self):
        real = self.folder / "real"
        real.mkdir()
        target = real / "a.txt"
        junction = self.folder / "j"
        subprocess.run(["cmd", "/c", "mklink", "/J", str(junction), str(real)],
                       check=True, capture_output=True)
        self.addCleanup(os.rmdir, junction)
        for mode in ([], ["-f"]):
            with self.subTest(mode=mode):
                target.write_bytes(b"one\ntwo\none\n")
                self.run_rling(*mode, real / "*", junction / "*")
                self.assertEqual(target.read_bytes(), b"one\ntwo\n")

    def test_long_line_crosses_read_chunks(self):
        line = b"x" * (4 * 1024 * 1024 + 17)
        first = self.file("a.txt", line)
        second = self.file("b.txt", line + b"\nlast\n")
        self.run_rling("-m", first, second)
        self.assertEqual(first.read_bytes(), line)
        self.assertEqual(second.read_bytes(), b"last\n")

    def test_existing_single_input_and_concurrent_remove_behavior(self):
        for compress in [lambda data: data, *COMPRESSORS]:
            with self.subTest(compress=compress):
                source = self.file("input.dat", compress(b"z\napple\nz\nbanana\n"))
                remove = self.file("remove.dat", compress(b"apple\n"))
                other_remove = self.file("remove2.dat", compress(b"absent\n"))
                output = self.folder / "output.txt"
                self.run_rling(source, output, remove, other_remove)
                self.assertEqual(output.read_bytes(), b"z\nbanana\n")

    def test_existing_processing_modes_and_duplicate_output(self):
        source = self.file("input.txt", b"z\napple\nz\nbanana\n")
        output = self.folder / "output.txt"
        for mode in ([], ["-b"], ["-f"]):
            with self.subTest(mode=mode):
                self.run_rling(*mode, source, output)
                self.assertEqual(output.read_bytes(), b"z\napple\nbanana\n")
        self.run_rling("-L", source, output)
        self.assertEqual(output.read_bytes(), b"z\napple\nbanana\n")
        self.run_rling("-s", source, output)
        self.assertEqual(output.read_bytes(), b"apple\nbanana\nz\n")
        duplicates = self.folder / "duplicates.txt"
        self.run_rling("-t", "1", "-D", duplicates, source, output)
        self.assertEqual(duplicates.read_bytes(), b"z\n")
        self.assertEqual(output.read_bytes(), b"z\napple\nbanana\n")

    def test_truncated_compressed_input_does_not_rewrite_originals(self):
        original = self.file("original.txt", b"important\nimportant\n")
        for compress in COMPRESSORS:
            with self.subTest(compress=compress):
                source = self.file("broken.dat", compress(b"a\nb\na\n")[:-5])
                self.run_rling(source, original, success=False)
                self.assertEqual(original.read_bytes(), b"important\nimportant\n")


if __name__ == "__main__":
    unittest.main()
