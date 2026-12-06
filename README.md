![rling logo](/img/rling_256.png)

# rling - a better rli
> rling is similar to the rli utility found in [hashcat-utils](https://github.com/hashcat/hashcat-utils), but much, much faster

This is the **Shooter3k fork** of [Cynosureprime/rling](https://github.com/Cynosureprime/rling). It identifies itself as **rling 1.89-shooter.5**, based on upstream rling 1.89. Run `rling --version` to verify which executable is active.

The fork adds **many-to-many deduplication**: point rling at a folder (or a set of files) and every line is kept exactly once across all of them, as if they were one big file, with each file rewritten in place.

```bat
rling -j 32 -e txt N:\wordlists
```

See [What's new in this fork](#whats-new-in-this-fork) for the full list of changes.

## Table of contents
* [What's new in this fork](#whats-new-in-this-fork)
* [General info](#general-info)
* [Technologies](#technologies)
* [Setup](#setup)
* [Usage](#usage)
* [Options](#options)
* [Examples](#examples)
* [Features](#features)
* [Status](#status)
* [Inspiration](#inspiration)
* [Contact](#contact)

## What's new in this fork

### 1.89-shooter.13

- Many-to-many runs continue after individual file/directory errors, including
  access failures, failed reads, staging failures and failed replacements.
  Failures are printed immediately and saved to `rling-errors-<pid>.log` in
  the working directory. The run finishes with a summary and exit status 3
  when errors occurred, rather than abandoning all remaining files.
- Long filenames use a short staging filename in the same directory, avoiding
  the component-length limit caused by appending a suffix to the original.
- Partially read failed inputs are excluded from deduplication, so they cannot
  cause valid copies in other files to be removed. Failed staged outputs leave
  originals untouched. A failed direct in-place write saves the complete
  intended result to a separate recovery file before continuing.

### 1.89-shooter.12

- Disk-backed many-to-many (`-f`) estimates the partition temp size and reserves
  each partition's share, plus 25% headroom, as soon as the file is created.
  DrivePool can use that reservation to place successive temp files on disks
  with more free space instead of putting every initially empty partition on
  one disk. A partition can still grow beyond its reservation if needed.

### 1.89-shooter.11

- Progress ETAs are realistic for the tail of small files. The old ETA
  averaged the file and byte fractions; large files go first, so bytes hit
  100% early and the ETA said minutes for hours. It now projects files and
  bytes at their rates over the last ten minutes and shows the later one.

### 1.89-shooter.10

- The `-f` (disk-backed) **Rewriting** phase now uses the `-j` threads. The
  main thread merges the drop lists in age order and hands each file, with its
  own drops, to a rewrite thread; the queue is bounded by the memory budget.
  Locally this went from about 621 to 2,020 files/s with identical output; on
  slow pooled drives, where each file waits on several round trips, the gain
  grows with `-j`. Up to `-j` staged copies can exist at once.

### 1.89-shooter.9

* **`-f` mode has no file-count limit.** Disk-backed mode numbered lines as
  24 bits of file plus 40 bits of line, so it stopped with
  `too many files for disk-backed mode` above 16,777,215 files. Each file now
  gets a range of numbers as long as its size (a file of N bytes has at most N
  lines), which allows any number of files.
* A failure before `-f` starts rewriting now says `No files were changed.`
  instead of `Files already rewritten are complete`.

### 1.89-shooter.8
* **No long silent pause after `Scanning` on huge sets.** The file list was
  sorted (by path, then by identity, then by age) on one thread with the C
  runtime's `qsort` and locale-aware `_stricmp`, moving ~200-byte records. With
  100 million files this ran for a very long time at one CPU core with no
  output, looking hung. Sorting now uses the `-j` threads (`qsort_mt`), sorts
  pointers and moves each record once, and compares paths without the locale
  lookup (same order as before). About 7x faster on 10 million paths; a
  `Sorting N files by path ... X seconds` line is shown for large sets.

### 1.89-shooter.7
* **Progress for `-f` deduplication.** After `Partitioned ... lines`, disk-backed
  mode used to run its deduplication pass silently, which can take hours on
  large sets. It now shows a `Deduplicating` bar with partitions done, bytes of
  temporary data processed, rate and ETA. If a partition is too large and is
  split, the bytes already counted for it are taken back, so the bar stays
  accurate.

### 1.89-shooter.6
* **No false "input changed" on duplicated pooled drives.** StableBit
  DrivePool (and similar pools) keep duplicated files on two or more disks,
  and the copies' modification times can differ by a few seconds. Windows
  then reports a different time depending on how it is asked (by path, by
  directory listing or through an open file), because each is answered from a
  different copy. rling now asks all three ways and treats a file as changed
  only when **no** copy still has the size and modification time recorded
  when it was first opened. Previously `-f` mode could stop with
  `input changed during processing` on an untouched file.

### 1.89-shooter.5
* **Files are written like upstream rling writes its output, but many at a time.** Each of the `-j` threads opens a file that lost lines and writes its kept lines straight from memory. There is no temporary file, rename or reopen. On a local disk this was about 2.7× faster than 1.89-shooter.4; on network or pooled drives the gain should be larger.
* **Files that lose no lines are never written**, even if they have CRLF line endings or no final newline (previously these were rewritten in LF form). Only files that actually lose lines change.
* The phase is now called `Writing` again. `--stage-all` keeps the safer write-everything-first behavior. See [Rewriting modes](#rewriting-modes---stage-all-and---write-through).

### 1.89-shooter.4

* **Faster rewriting.** Many-to-many mode now writes, checks and replaces each file in one pass (a single `Rewriting` progress bar), as `-f` already did, instead of three passes over the whole set (`Writing`, `Verifying`, `Replacing`). Each file is still written to a temporary file and atomically renamed over the original, so it is never half-written.
* **Replacements no longer wait for the disk** by default, which was the main cost of `Replacing` on slow or pooled drives. `--write-through` restores the old wait.
* `--stage-all` restores the old behavior: every result is written and every original checked for outside changes before any file is replaced. See [Rewriting modes](#rewriting-modes---stage-all-and---write-through).

### 1.89-shooter.3

* **Temporary files are cleaned up.** Pressing Ctrl+C or Ctrl+Break, closing the console window, or sending SIGTERM/SIGHUP during a many-to-many run deletes that run's unfinished `<file>.rling-<pid>-<n>.tmp` staging files and exits with status `130` (`128+signal` for SIGTERM/SIGHUP on Unix). Files already replaced stay replaced; all others are unchanged.
* **Leftovers from earlier killed runs are removed** (for example after a crash, power loss or Task Manager kill). See [Temporary files](#temporary-files-and-interrupted-runs) for exactly which files qualify. Only rling's own staging files are ever deleted, never other `.tmp` files.
* The summary reports how many leftover temporary files were removed, left in place, or could not be removed.

### 1.89-shooter.2

**Many-to-many mode (new)**
* `-m` / `--many-to-many` deduplicates a whole set of files **in place**, treating them as one input. Each line survives only in the **oldest** file that contains it (creation time on Windows, modification time elsewhere; ties broken by path), at its first occurrence there, and line order inside each file is kept.
* A single operand (file, folder, or pattern such as `N:\lists\*`), or two wildcard operands (`rling M:\test\* M:\test\*`), selects many-to-many mode automatically.
* Folders are processed **recursively**; junctions and symlinks are not followed. Repeated paths and hard links to the same file are processed once.
* `-e ext[,ext]` / `--ext` limits the run to files with the given extensions (case-insensitive, repeatable), e.g. `-e txt,lst`. Implies `-m`.
* Rewritten files keep their original creation and modification times. Results are staged and verified next to each original and then atomically replaced. Files that lose no lines (and already use LF line endings with a final newline) are **not rewritten**. See [Which lines are kept and which are removed](#which-lines-are-kept-and-which-are-removed).
* Compressed files (gzip, xz, bzip2, zstd, whatever their extension) are reported, left untouched and listed in the summary; the other files are still processed and the exit status is `2`.
* An end-of-run summary: files processed, changed and emptied, lines read and kept, duplicate lines removed (with percentage), bytes before and after, and the files that lost the most lines.

**Scale and memory**
* `-M size` caps memory in many-to-many mode (default: **half of physical RAM**). If the estimate for the in-memory engine is higher, rling switches automatically to the disk-backed mode.
* `-f` with many-to-many uses a **disk-backed, partitioned** engine (up to 512 hash partitions in `-T`) with byte-identical results, for sets far larger than RAM. An interrupted run can simply be repeated.

**Speed**
* `-j N` (1–256, default 8) runs N threads for every per-file phase: a parallel folder walk (`FindFirstFileExW` with large fetch; no file is opened while scanning), a single "check" pass per file, concurrent reading (largest files first), and parallel staging/verification/replacement. On a tree of 657k files the scan and check went from more than a minute to about 11 seconds.
* Remove files in the classic `input output remfile...` mode are also read concurrently with `-j`.
* Faster large-file handling and native Windows build fixes.

**Usability**
* A progress bar for each phase (Scanning, Checking, Estimating, Reading or Partitioning, Writing; plus Verifying and Replacing with `--stage-all`; Deduplicating and Rewriting with `-f`) with counts, bytes, rate and ETA. `-v` prints one line per file instead.
* Windows: long paths (over 260 characters) and Unicode file names work, through an embedded application manifest (UTF-8 code page, Windows 10 1903 or later).
* `-V` / `--version` reports the fork version and the upstream base.
* A Python test suite in `tests/` (`make test`, or `python -B -m unittest discover -s tests`).

> **Back up your data before using many-to-many mode.** It modifies files in place by design.

## General info
In July, 2020, @tychotithonus asked a simple question - theoretically, could rli be faster?  Answering that question took the CynoSurePrime team down several roads, looking for "the better ways" to handle the problem. It ended up in a "how many nanoseconds" race in the end!

The essential task of removing lines from a file (or a database) has been fundamental to computing since the very earliest days, and rli seems "good enough" for most purposes.  But when the files get large, the amount of RAM used by rli is high, and the performance was not sufficient to the task at hand.  @tychotithonus also wanted a few new features.

The performance of rling is impressive (this done on a Power8 system with 80 cores). 1billion.txt is a ~10gigabyte file containing 1,000,000,000 lines.  rem is a file containing 6 lines matching ones scattered throughout the 1billion.txt file.

| Program | Input    |  Remove | Memory | Time |
| ------- | -------- | ------- | ------ | ---- |
| rli | 1billion.txt | rem | 59.7g | 12m37s |
| rli | 1billion.txt | 1billion.txt | 59.7g | 22m14s |
| rling | 1billion.txt | rem | 38.0g | 22s |
| rling | 1billion.txt | 1billion.txt | 38.0g | 1m15s |
| rling -b | 1billion.txt | rem | 17.0g | 55s |
| rling -b | 1billion.txt | 1billion.txt | 17.0g | 1m36s |


## Technologies
* Dynamic sizing\
rling dynamically sizes the memory to be appropriate for the file.  By not having compiled-in limits for things like line lengths for the input lines, users are able to focus on novel use cases for the program.
* Hashing with xxHash\
xxHash is a great new hashing method - its very fast and portable.  By combining a dynamic (overridable) hash table with an excellent hash function, performance was accelerated greatly.  Also, because hash tables are sized dynamically, there is no need to guess "optimal" hash sizes.
* Multi threaded Binary searches and sorts\
Thanks to blazer's multi threaded qsort, sorts are very fast, and make use of all of your system thread and multicore resources.  In general, hashing is faster than binary search, but binary search uses half of the memory, and can be many times faster for certain kinds of input.
* File-backed index for very large files\
If you need to process very large datasets and don't have enough memory, the -f option stores the line index in a memory-mapped temporary file instead of heap memory. This supports much larger files, but you need substantial free disk space; use -T to put the temporary index on a fast local disk (the default is the current directory).
* Memory use estimates\
For large files, memory use can still be high.  rling displays the estimated amount of memory to be used as soon as practical after reading the input files.  This can still be "too late" for some use cases - in general, you need at least 2 times the input file size in memory.
* stdin/stdout/named pipes fully supported\
Thanks to the "read exactly once, write exactly once" method rling uses for file I/O, stdin/stdout and named pipes can be used in any position that requires a file name.  This is great for creating complex workloads.
* Transparent decompression (gzip, xz, bzip2, zstd)\
All input and remove files can be compressed, and rling detects the format automatically from the data itself — no suffix or flag required.  gzip, xz, bzip2 and zstd are all supported, each including files made of several concatenated streams.  Because detection reads the stream forward and never seeks or reopens it, every format works on `stdin` and named pipes just as well as on a regular file.  Plain (uncompressed) files work exactly as before with no performance penalty, and output is always uncompressed.  A truncated or corrupt compressed stream is a fatal error, never a silent short read, so a partial decode can never masquerade as a complete run.  `zip` and `7z` archives are not read — decompress those first, or pipe them through the matching tool.

## Setup
A prebuilt 64-bit Windows binary of this fork is attached to each
[Shooter3k/shooter_rling release](https://github.com/Shooter3k/shooter_rling/releases).
Binaries are not kept in the repository.  To install on Windows:

1. Download `rling-<version>-windows-x64.zip` from the latest release.
2. Extract `rling.exe` to a folder such as `C:\rling`.
3. Add that folder to `PATH` (System Properties > Environment Variables), or
   replace an older `rling.exe` already on `PATH`.
4. Open a new command prompt and check with `rling --version`; `where rling`
   shows which copy runs.

The archive also carries this README and the manual page under `man/man1`.
Upstream binaries for other platforms are on the
[Cynosureprime/rling releases](https://github.com/Cynosureprime/rling/releases)
page; they do not include the many-to-many mode.

To build from source instead, `make` produces `rling`, `getpass`, `rehex` and
`splitlen`.  `rling` links the decompression libraries zlib, liblzma, libbz2 and
libzstd, so install their development packages first:

* Debian/Ubuntu: `zlib1g-dev liblzma-dev libbz2-dev libzstd-dev`
* Fedora/RHEL: `zlib-devel xz-devel bzip2-devel libzstd-devel`
* macOS (Homebrew): `brew install xz zstd` — zlib and bzip2 ship with macOS
* FreeBSD: `pkg install zstd` — lzma, bz2 and z are in the base system

The makefile finds zlib, liblzma and libzstd through `pkg-config` (which gets
the include and library paths right on Linux, the BSDs, Homebrew and MacPorts);
if `pkg-config` is unavailable it falls back to plain `-l` flags plus the usual
macOS prefixes.  So `pkg-config` is recommended, though not required on Linux
where the headers and libraries are already in the default search path.  `make
dedupe` additionally needs libJudy and its headers; if any of these are
somewhere the compiler does not search by default, add the paths, for example
`-I/opt/local/include -L/opt/local/lib`.  Things to watch out for:\
* -DINTEL and -DPOWERPC\
The makefile has a few different options for compiling the code.  There is SSE Intel code used in a rling to improve finding the end of strings.  -DINTEL enables this code.
There was PowerPC specific altivec code, which has been removed (for now) as the code was changed to make the intristic memchr "fast enough" for rling.  On PowerPC platforms you should add -DPOWERPC and include -malitivec to allow for this.  -DAIX is a good idea if compiling on AIX, along with -maix64.
* Threads\
-pthread is used extensively in rling, so make sure you compile with it.
* 64-bit systems are pretty much essential\
While it may be possible to re-write portions of the code to run on 32-bit systems, it's probably going to hurt quite a bit.  Let me know if you do end up porting it to 32 bit, and why you think it was a good plan.

For a native Windows build, put a 64-bit MinGW-w64 toolchain with zlib, liblzma,
libbz2, libzstd, and pthread libraries on `PATH`, then run from the repository:

```powershell
windres -I win32 win32\rling.rc -O coff -o rling_res.o
gcc -O3 -pthread -DINTEL -fgnu89-inline -Iwin32 -static -o rling.exe rling.c yarn.c qsort_mt.c rling_res.o -lz -llzma -lbz2 -lzstd
python -B -m unittest discover -s tests
```

`rling_res.o` embeds `win32\rling.manifest`, which makes rling use UTF-8 for
paths (Windows 10 1903 or later), so file names outside the system code page
work.

On Unix, `make test` builds rling and runs the same tests (Python 3 required).

## Usage

```
rling [options] input output [remfile1 remfile2 ...]
rling [-f] [-j N] [-e ext] -m pattern [pattern ...]
rling [-f] [-j N] [-e ext] file|folder|pattern
```

The first form is the classic rli-style operation. The other two deduplicate the
matched files in place, across all of them (see
[Many-to-many deduplication](#many-to-many-deduplication-in-place)).

Quick start for a folder tree of wordlists:

```bat
rem back up first: files are rewritten in place
rling -j 32 -e txt N:\wordlists
rem too big for RAM: use the disk-backed engine with temp files on a fast disk
rling -f -T E:\tmp -j 16 -e txt N:\wordlists
```

| Argument | Description |
| -------- | ----------- |
| `input` | The input file to read. Use `stdin` to read from standard input. |
| `output` | The output file to write. Use `stdout` to write to standard output. |
| `remfile` | One or more files whose lines will be removed from the input. |

## Options

| Option | Description |
| ------ | ----------- |
| `-m`, `--many-to-many` | Deduplicate all matched files as one input, rewriting each file in place. A single file, folder, or pattern operand (`rling M:\test\*`), or two wildcard operands, also select this mode automatically. |
| `-e ext[,ext]`, `--ext` | Many-to-many: process only files with these extensions (case-insensitive, leading dot optional, repeatable). Implies `-m`. Example: `rling -e txt,lst M:\test` |
| `-i` | Ignore missing or inaccessible files on the remove list instead of aborting. |
| `-d` | Remove duplicate lines from input (on by default). The first occurrence of each line is always kept. |
| `-D file` | Write duplicate lines to `file`. Which lines are written is deterministic, but their **order is not** when more than one thread is used - worker threads append as they encounter them. Use `-t 1` if you need a reproducible ordering. |
| `-n` | Do **not** remove duplicate lines from input. |
| `-c` | Output only lines **common** to both the input and the remove files. |
| `-s` | Sort output. Default is to preserve input order. Sorting makes `-b` and `-f` substantially faster. |
| `-L` | Order output by line length, shortest first. Lengths are in **bytes**, so a multibyte character counts as more than one. Applied after all duplicate and remove passes, and stable, so equal-length lines keep the order the rest of the run gave them: `-s -L` is length-major and lexical-minor, while `-L` alone keeps input order within each length. Cannot be combined with `-2` or `-l`. |
| `-t number` | Number of threads to use (default: all available cores). |
| `-j number` | Files handled concurrently (default: 8, range: 1–256). Classic mode: remove files read in parallel. Many-to-many mode: threads that scan folders, check files, read inputs and rewrite results. Use `-j 1` for sequential operation; on fast SSDs or large trees of small files, 32–64 is often faster. Long forms: `--file-jobs` and `--remove-jobs`. |
| `-p size` | Force the hash table to a specific size. By default rling selects a power of two so bucket selection uses a fast mask; other values use modulo. |
| `-b` | Use binary search instead of hashing. Slower, but uses roughly half the memory. Produces the same output as the default hash mode. |
| `-2` | Use rli2 mode. All files must already be sorted. Very low memory usage. |
| `-f` | Use a memory-mapped, file-backed line index. Slower, but supports very large files with limited RAM. With many-to-many mode, use the disk-backed partitioned mode described below. |
| `-l len` | Compare only the first `len` bytes of each line. Cannot be combined with `-L`. Requires `-b`, `-2`, or `-f`. |
| `-M memsize` | I/O buffer memory for `-2` mode. In many-to-many mode, the memory limit (default: half of physical RAM): above it the disk-backed `-f` engine is used automatically, and with `-f` it is the working budget (e.g., `-M 64g`). |
| `-T path` | Directory to store temporary files in (default: current directory). |
| `-q [cahwsl]` | Frequency analysis on input. Flags: `a` all, `c` count, `h` histogram, `w` word, `l` length, `s` running statistics. Additional files on the command line will be matched against the input. |
| `--stage-all` | Many-to-many: write every result to a temporary file and check every original before replacing any file (three phases: Writing, Verifying, Replacing). Default: each file is written directly, like upstream rling output. Ignored with `-f`. |
| `--write-through` | Many-to-many: wait until each written file has reached the disk before continuing. Slower, especially on network or pooled drives; protects recently written files against power loss. |
| `-v` | Verbose mode. Displays timing for each section of the program. In many-to-many mode, prints one line per file instead of progress bars. |
| `-h` | Display help. |
| `-V`, `--version` | Display this fork's version and its upstream base version. |

`stdin` and `stdout` can be used in place of any filename.

### Output determinism

The output file is fully deterministic. When duplicates are removed, the **first**
occurrence in the input is the one kept - given the input `a b a c b`, the survivors
are lines 1, 2 and 4, and the output is `a b c`. That holds regardless of how many
threads are used, and the hash (default), `-b` and `-2` modes all agree with each
other, so a run can be reproduced or diffed against another machine.

The one exception is the `-D` duplicate stream. It always contains the same lines,
but they are written in whatever order the worker threads encounter them, so the
order varies from run to run. Run with `-t 1` if you need it reproducible.

## Examples

### Many-to-many deduplication (in place)

```powershell
.\rling.exe 'M:\test\*'
.\rling.exe 'M:\test'
.\rling.exe 'M:\test\*' 'M:\test\*'
.\rling.exe --many-to-many 'M:\test\*.txt'
.\rling.exe -m 'M:\first\*.txt' 'M:\second\*.txt'
.\rling.exe -m -j 16 'M:\test\*.txt'
.\rling.exe -e txt,lst 'M:\test'
```

All patterns form **one union of files**, not input and removal lists. Repeated
or overlapping patterns, and hard links to the same file, include it only once.
Matching directories (or directories given as operands) are processed
recursively, including every file in their subfolders; linked directories
(junctions and symlinks) are not followed. **Back up your files before using this mode.**

#### Which lines are kept and which are removed

rling puts every selected file in one order and then reads them as if they were
a single file concatenated in that order. **The first copy of each line in that
combined stream is kept; every later copy is removed**, whether it is in the
same file or in a different one.

1. **File order: oldest first.**
   * Windows: by the file's **creation time** ("Date created" in Explorer).
   * Other systems: by **modification time**.
   * Files with exactly the same time are ordered by full path, alphabetically
     (case-insensitive on Windows). The folder layout and the order of the
     operands on the command line do **not** matter.
2. **Inside a file: top to bottom.** If a line appears twice in the same file,
   the first one is kept and the later one removed.
3. **What counts as "the same line":** an exact byte-for-byte match of the line's
   text.
   * Case matters: `Cherry` and `cherry` are different lines.
   * Spaces and tabs matter: `apple` and `apple ` (trailing space) are different.
   * Line endings do not: `apple` followed by CRLF equals `apple` followed by LF.
   * Blank lines are lines too: only the first blank line in the whole set is
     kept.
   * Text encodings are not converted: the same word in UTF-8 and UTF-16 is
     two different byte sequences.
4. **Nothing is reordered or added.** Kept lines stay in their original file in
   their original order. Files are never merged, moved or deleted, so a newer
   file whose lines all exist in older files ends up **empty** (0 bytes) but
   stays on disk.
5. **Only files that lose lines are written.** A file that loses no lines is
   left byte-for-byte untouched, including CRLF line endings and a missing
   final newline. A file that loses lines is written with LF line endings and
   a final newline.
6. **Ages do not drift.** Rewritten files keep their original creation and
   modification times, so running rling again, or adding new files to the set
   later, gives the same priority. A file you add later only loses lines that
   already exist in older files.

The result is the same in the in-memory and `-f` (disk) modes, for any `-j` or
`-t` value.

Worked example (`old.txt` created before `new.txt`):

| Line | `old.txt` before | `new.txt` before | Result |
| ---- | ---------------- | ---------------- | ------ |
| `apple` | lines 1 (CRLF) and 4 | — | kept at `old.txt` line 1; line 4 removed (same file, later) |
| `banana` | line 2 | lines 1 and 6 | kept in `old.txt`; both copies in `new.txt` removed |
| *(blank)* | line 3 | line 4 | kept in `old.txt`; removed from `new.txt` |
| `Cherry` / `cherry` | `Cherry`, line 5 | `cherry`, line 2 | both kept (case differs) |
| `apple ` (trailing space) | — | line 3 | kept (not the same as `apple`) |
| `date`, `zeta` | — | lines 5 and 7 | kept (only in `new.txt`) |

```text
old.txt before   new.txt before                 old.txt after   new.txt after
apple<CRLF>      banana                         apple           cherry
banana           cherry                         banana          apple␠
<blank>          apple␠                         <blank>         date
apple            <blank>                        Cherry          zeta
Cherry           date<CRLF>
                 banana
                 zeta  (no final newline)
```

(`␠` marks a trailing space.)

To make a particular file win, make it the oldest: give it the earliest
creation time (Windows) or modification time (elsewhere) before running.

In-place many-to-many mode requires writable regular text files; linked files
and unmatched patterns are errors. A compressed file (gzip, xz, bzip2 or zstd,
detected from its contents whatever its name) is reported as an error and left
unchanged, the rest of the set is still processed, the summary lists the
skipped files, and rling exits with status 2. It reads the entire set into
memory and uses one shared hash index, or a smaller binary-search index with
`-b` (or see `-f` below when the set does not fit in RAM). Before reading, rling
samples each file to estimate the memory needed; if that exceeds `-M` (default:
half of physical RAM), it switches to `-f` automatically, and it checks again
with the exact line count before building the index. Eight files are read at
a time by default, largest first; each reader starts the next file as soon as it
finishes one. Use `-j 16`
or `--file-jobs 16` for sixteen readers, or `-j 1` for sequential reads. Readers
write into separate slices of the shared input buffer, so concurrency does not
require a second copy of the dataset or change which duplicate survives.
Each phase (estimating, reading or partitioning, writing or rewriting,
replacing) shows a progress bar with files, bytes, rate and ETA. In `-f` mode
the `Deduplicating` bar counts partitions and the bytes of temporary data
processed (bytes per second instead of files per second). The ETA projects
the remaining files and the remaining bytes at their rates over the last ten
minutes and shows whichever finishes later, so the long tail of small files
after the large ones is not reported as nearly done. Add `-v` to
print one line per file instead. Files are sampled for the estimate, so large
sets do not need a full pre-read. The `-j` threads also scan folders, check
each file (identity, compression, final newline) by opening it once, and write
results. Files that lose no lines are left untouched. `-t` independently controls processing threads. `-p` and `-v` remain available;
`-n`, `-c`, `-q`, `-s`, `-L`, `-l`, `-2`, and `-D` are rejected. Normal
single-input commands retain their existing behavior, including compressed input
support.

#### File errors

Individual file/directory failures are reported and skipped without stopping
the other files. At the end, exit status **3** means the run completed with
errors (taking precedence over status 2 for compressed files). Details are
printed immediately and flushed to `rling-errors-<pid>.log` in the working
directory, if that log can be created. Failed reads do not contribute records
to deduplication. Failed staging or replacement leaves that original untouched;
the failed temporary result is discarded. Files that failed are not reported
as successfully deduplicated.

The default direct-write mode cannot undo a write that has already started.
If a write fails, rling saves its complete intended result as
`rling-recovery-<pid>-<n>.txt` in `-T` (falling back to the working directory)
and reports that path in the error log. Recover that result manually; the
original may be partly written. Use `--stage-all` or `-f` to avoid writing
directly into originals.

Global failures still stop safely where possible: for example, exhausted
memory, unreadable/corrupt shared temp indexes, or inability to save recovery
data. Continuing after those failures could silently remove valid data. Do
not modify, move or delete inputs while a run is processing them.

#### Rewriting modes (`--stage-all` and `--write-through`)

* **Default (one `Writing` phase), like upstream rling's output.** Each of the
  `-j` threads takes the next file that lost lines, opens it, checks that no
  other program changed it since it was read (size and modification time;
  on a duplicated pooled drive, at least one copy must still match),
  writes its kept lines straight from memory over the start of the file, cuts
  off the rest, and restores its modification time. There is no temporary
  file and no rename, the file keeps its identity, creation time and
  permissions, and no extra disk space is normally needed. A failed write may
  need recovery-file space as described above. Files that lose no lines are
  not opened at all.
* **`--stage-all` (`Writing`, `Verifying`, `Replacing`).** Every result is
  first written to a temporary file beside its original, then every original
  is checked for outside changes, and only then is each temporary file
  atomically renamed over its original. A per-file write or verification error
  skips that file, leaving its original untouched, while successful results
  are still replaced. No original is partly written. It needs free space
  for the whole unique output and is slower.

**If a run stops partway** (error, Ctrl+C, crash), files already written are
complete and files not yet started are unchanged. No unique line is lost: a
line is only removed from a file when an earlier copy is kept, and that copy is
present whether or not its file was rewritten. Running the same command again
completes the job.

* **Ctrl+C, Ctrl+Break or closing the window** in the default mode lets the
  files being written finish first, so none is left partly written.
* **A hard kill or power loss** in the default mode can stop a file partway.
  Because kept lines are written over the start of the file and the cut comes
  last, the file's unwritten original lines are still in place after the
  written part. Nothing unique is lost, but the file can contain leftover
  duplicates and one partial line where writing stopped. Running again removes
  the duplicates; the partial line stays (it is a new, unique line). Use
  `--stage-all` if that is not acceptable.

By default writes are not forced to disk immediately; Windows (or the OS)
writes them in the background, which is much faster on network and pooled
drives. `--write-through` waits until each written file is on disk (Windows
`FlushFileBuffers` or `MOVEFILE_WRITE_THROUGH`; elsewhere `fsync`), which
protects recently written files if power is lost.

Quote patterns on shells that expand wildcards (especially Unix shells) so the
two-operand automatic form remains unambiguous. Explicit `-m` also accepts a list
of individual filenames.

#### Temporary files and interrupted runs

With `--stage-all` and with `-f`, each rewritten file is first staged beside its
original as `<file>.rling-<pid>-<n>.tmp` (`<pid>` is rling's process ID) and
then atomically renamed over it. Long basenames instead use
`.rling-stage-<pid>-<serial>-<n>.tmp` in the same directory. The default in-memory mode writes files
directly and creates no such files.

* **Ctrl+C, Ctrl+Break, closing the console window, SIGTERM or SIGHUP**: rling
  stops, finishes any file it is writing in place, deletes the staging files
  *this run* created but has not yet renamed,
  prints how many it removed, and exits with status `130` (on Unix, `128+signal`,
  e.g. `143` for SIGTERM). Files already
  replaced keep their new content; the rest are unchanged. Running the same
  command again finishes the job with the same final result.
* **Hard kills** (Task Manager, `taskkill /F`, `kill -9`, power loss) cannot be
  intercepted and may leave staging files behind. The next many-to-many run
  that meets them deletes a leftover only when **all** of these hold:
  1. its name is exactly `<file>.rling-<digits>-<digits>.tmp`;
  2. `<file>` (the original) still exists as a regular file;
  3. the process ID in the name is not a running process whose program name
     starts with `rling` on this machine.

  This check happens before `-e` filtering, so `-e txt` still removes
  `a.txt.rling-1234-0.tmp`. Leftovers are only met when the operand is a folder
  or a pattern that matches them (`dir` and `dir\*` do; `dir\*.txt` does not).
  Compact `.rling-stage-...tmp` leftovers are skipped and left for manual
  recovery, because their original filenames cannot be inferred safely.
  Leftovers belonging to a running rling are left alone, and every other file,
  including any other `.tmp` file, is processed as an ordinary input. The
  summary shows the counts:

  ```text
  Leftover temp files removed: 3 (from interrupted runs)
  Temp files left in place:    0 (belong to a running rling)
  Temp files not removable:    0
  ```

  `-v` prints each leftover individually. Process IDs are only checked on the
  local machine, so do not run rling on the same files from two computers at
  once.

### Many-to-many when the files do not fit in memory (`-f`)

```powershell
.\rling.exe -f 'M:\test\*' 'M:\test\*'
.\rling.exe -m -f -M 8g -T 'D:\scratch' 'M:\test\*.txt'
```

Adding `-f` gives the same result, byte for byte, using a fixed memory budget
and temporary disk space instead of holding the whole set in RAM:

1. Up to eight files at a time (`-j`, largest first) are streamed, and each line
   is written to one of up to 512 hash partitions in the `-T` directory, tagged
   with its position (file age order, then line number).
2. Up to eight `-t` workers deduplicate one partition at a time. The copy from
   the oldest file (earliest line) wins, and the positions of the other copies
   go to sorted drop lists.
   A partition whose distinct lines do not fit is split again with a new hash
   seed.
3. The drop lists are merged in age order on one thread, and each file is
   handed with its own drops to one of the `-j` rewrite threads. Each file is
   staged beside itself and replaced as soon as it is finished, because the
   file is read and written in the same pass. Files with nothing to remove are
   not touched.

`-M` sets the memory budget (default: half of physical RAM, e.g. `-M 8g`);
rling's own memory stays within it (in practice it peaks near half of it). On
Windows, temporary and rewritten files are written through to disk so the
system's write cache cannot fill RAM outside this budget (the final rename
waits for the disk only with `--write-through`).
`-T` sets the temporary directory (default: the current directory). Temporary
space can reach about three times the input size for very short lines. On
Windows, each partition file reserves its estimated size plus 25% before the
next partition is created; the reservation helps DrivePool distribute files
across disks and is released when the temp file closes. A partition can grow
beyond its reservation if needed. Up to `-j` rewritten copies can exist beside
their inputs at once. Partition files in `-T` are deleted automatically, even if
rling is killed; staging files beside inputs are cleaned up as described in
[Temporary files and interrupted runs](#temporary-files-and-interrupted-runs).
Because files are replaced one at a
time, an interrupted run leaves earlier files finished and later files
unchanged; running the same command again produces the same final result. Only
`-t`, `-j`, `-M`, `-T`, and `-v` affect this mode; `-b` and `-p` do not apply.

### Single-input commands

There are many common, and not so common uses for rling.\
`rling big-file.txt new-file.txt /path/to/old-file.txt /path/to/others/*`\
This will read in big-file.txt, remove any duplicate lines, then check /path/to/old-file.txt and
all files matching /path/to/others/*.  Any line that is found in these files that also exists in big-file.txt will be removed.  Once all files are processed, new-file.txt is written with the lines that don't match.  This is a great way to remove lines from a new dictionary file, if already have them in your existing dictionary lists.

Remove-file wildcards are read concurrently in groups of eight by default. Use `-j 16` to allow sixteen simultaneous readers, or `-j 1` to restore sequential reading. A command such as `rling -j 8 input.txt output.txt M:\wordlists\*` therefore keeps up to eight matching files in flight while preserving the same output and unique-removal counts.

`rling -nb last-names.txt new-names.txt /path/to/names/[a-f]*`\
This will read last-names.txt, *not* remove duplicates (-n switch), and use binary search (-b) to remove any last names that match those lines in the files /path/to/names/[a-f]*.

`rling clean-list.txt clean-list.txt`\
This will read clean-list.txt, remove all duplicate lines, and re-write it (in original order) back to clean-list.txt.  This use is permitted (maybe not recommended, but permitted), because all of the input file is read into memory prior to opening the output file for writing.  Great if you are short on disk space, too.

`rling big-file.txt.xz deduped.txt`\
Compressed input files are handled transparently, with no need to decompress first.  The format (gzip, xz, bzip2 or zstd) is detected from the data, so `big-file.txt.gz`, `big-file.txt.bz2` and `big-file.txt.zst` work the same way.  This reads `big-file.txt.xz`, deduplicates, and writes plain text to `deduped.txt`.

`rling input.txt cleaned.txt old-data.txt.zst archive/*.gz`\
Remove files can also be compressed, in any supported format.  This removes any lines from `input.txt` that appear in `old-data.txt.zst` or any of the compressed files in `archive/`.  Plain and compressed files, and different formats, can be freely mixed.

`rling data.txt.zst /dev/null -q cw`\
Frequency analysis works on compressed input too, in any supported format.  This produces a count+word frequency table from a compressed file without decompressing it to disk first.

`find /path/to/names -type f -print0 | xargs -0 gzcat | rling stdin stdout | gzip -9 > all-names.txt.gz`\
For more complex pipelines, stdin/stdout still work as before.  This example deduplicates across many files via a pipe.

`rling -L words.txt bylen.txt`\
Deduplicate, then write the result ordered by line length, shortest first.  The length ordering is applied after duplicate removal, not before: dedup works by sorting lexically and collapsing adjacent equals, so reordering by length any earlier would scatter the duplicates apart and they would stop being found.

`rling -s -L words.txt sorted.txt`\
Length first, alphabetical within each length.  The length sort is stable, so whatever order the previous stage produced survives inside a length group; `-s` makes that order lexical.

`rling -c all-names.txt matching.txt /path/to/names/[a-f]\*`\
This will read in all-names.txt, then find only names in the input file, and present in one or more of the /path/to/names[a-f] files.  If there are no matching lines, no data is output to matching.txt.

`printf 'apple\nbanana\napple\ncherry\nbanana\ndate\n' | rling stdin stdout`\
Dedup always keeps the first occurrence of each line and preserves input order.  The output will be `apple`, `banana`, `cherry`, `date`; the second `apple` and `banana` are removed.  This is deterministic: every run produces the same result, and both the default hash mode and `-b` agree on the output.

## Frequency Analysis (`-q`)

The `-q` option performs frequency analysis on the input file instead of normal deduplication. Combine one or more flags to control what's reported:

| Flag | Output |
|------|--------|
| `c` | Occurrence count |
| `w` | The line (word) itself |
| `l` | Line length |
| `h` | Length histogram (distribution chart) |
| `s` | Running percentage and cumulative statistics |
| `a` | All of the above |

Flags can be combined: `-q cw` gives count + word, `-q cwl` gives count + word + length, etc. Output is sorted by frequency (most common first). Progress and statistics go to stderr; the analysis table goes to the output file (or stdout).

Additional files on the command line act as match files, and rling reports how many input lines also appear in those files.

### Password length histogram

```bash
rling -q h rockyou.txt stdout
```
```
                Histogram of lengths
Count     Length    Percent Cumulative
2966034        8     20.68%     20.68%
2506271        7     17.48%     38.16%
2191025        9     15.28%     53.43%
2013692       10     14.04%     67.48%
1947795        6     13.58%     81.06%
866035        11      6.04%     87.10%
555291        12      3.87%     90.97%
364164        13      2.54%     93.51%
259169         5      1.81%     95.31%
248468        14      1.73%     97.05%
...
```

Shows that 8-character passwords are the most common (20.7%), and 81% of passwords are 6-10 characters long.

### Word frequency (most common lines)

```bash
printf 'password\n123456\npassword\npassword\n123456\nabc\n' | rling -q cw stdin stdout
```
```
Count   Line
3       password
2       123456
1       abc
```

Shows occurrence count and the line itself, sorted by frequency. Great for finding the most common passwords in a wordlist.

### Full analysis

```bash
printf 'password\n123456\npassword\npassword\n123456\nabc\n' | rling -q a stdin stdout
```
```
Count   Length  Line
3       8       password
2       6       123456
1       3       abc

                Histogram of lengths
Count     Length    Percent Cumulative
2              3     50.00%     50.00%
1              6     25.00%     75.00%
1              8     25.00%    100.00%
```

Combines count, length, word, and histogram in a single report.

### Matching against other files

```bash
rling -q cw passwords.txt stdout known-weak.txt common-words.txt
```

Produces the same frequency table, but also reports how many lines from `passwords.txt` appear in `known-weak.txt` and `common-words.txt`. Useful for measuring overlap between wordlists.

### Analyzing compressed files

```bash
rling -q h wordlist.txt.zst stdout
```

Works directly on compressed files — gzip, xz, bzip2 or zstd, detected automatically — with no need to decompress first.

## Features
I'm looking forward to feedback from the community for new features and options.  We're pretty happy with how it works right now.

To-do list:\
Better portability.

## Status
Project is in progress, and is in "beta" release.  We don't think there are any bugs left, but I'm sure there will be new features.

## Inspiration
Key inspiration for this project came from tychotithonus.  He suggested the project, and this quickly developed into a "who's smaller?" measuring contest of some kind between Waffle, blazer and hops. Breaking the 5 minute mark on 1,000,000,000 lines was easy, but breaking the 60 second mark was first done by blazer/hops.  blazer actually has a better algorithm (using Bloom filters and Judy) which is substantially better than this one.  I figure that this is "good enough" for now

Thank you to blazer for the qsort_mt code!\
Thank you to hops for the xxHash integration, and to Cyan4973 for xxHash.\
And a substantial thank you to Mark Adler, for his yarn code.  That's made my life better for more than 10 years now.

## Contact
Created by Waffle.
