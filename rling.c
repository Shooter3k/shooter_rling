#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _LARGEFILE64_SOURCE
#define _FILE_OFFSET_BITS 64
#include <unistd.h>
#ifndef _WIN32
#include <sys/uio.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <zlib.h>
#ifndef _AIX
#include <getopt.h>
#endif
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <lzma.h>
#include <bzlib.h>
#include <zstd.h>
#ifdef _WIN32
#include <io.h>
#define ffs(value) __builtin_ffs((int)(value))
#endif


#include "yarn.h"

/* ---- transparent decompressing reader (plain/gzip/xz/bzip2/zstd) --------
 * Drop-in replacement for the zlib gzFile reader rling used before.  The
 * format is detected from the first bytes read and those same bytes are
 * fed forward into the decoder -- the input is never seeked or reopened,
 * so stdin, named pipes and process substitution work for every format.
 * gzip and plain were the original behaviour; xz, bzip2 and zstd are new.
 * A truncated or corrupt stream is FATAL, never a silent short read, so a
 * partial decode can never masquerade as a clean run. */
enum { CRD_PLAIN = 0, CRD_GZIP, CRD_XZ, CRD_BZ2, CRD_ZSTD };
#define CRD_INBUF (256*1024)

typedef struct crd {
    int fd;
    int type;
    int started;
    int done;            /* no more decompressed output will come */
    int fd_eof;          /* read() hit end of file/pipe */
    const char *name;
    unsigned char in[CRD_INBUF];
    size_t in_len;       /* valid bytes in `in` */
    size_t in_pos;       /* PLAIN/ZSTD: next unconsumed byte of `in` */
    z_stream z;
    lzma_stream xz;
    bz_stream bz;
    ZSTD_DStream *zds;
    size_t zr;           /* zstd: last decode hint (0 == frame boundary) */
    size_t member_out;   /* gzip/bz2: output produced in current member */
    int had_member;      /* gzip/bz2: >=1 full member decoded */
    int recover_io, error; /* many-to-many plain input: return read errors */
} CRD;

static void crd_fatal(CRD *c, const char *why) {
    fprintf(stderr, "FATAL: %s:%d decompressing \"%s\": %s\n",
            __FILE__, __LINE__, c->name ? c->name : "(input)", why);
    exit(1);
}

/* True if the first n bytes carry a magic rling can decompress. */
static int crd_is_compressed(const unsigned char *b, size_t n) {
    if (n >= 2 && b[0] == 0x1f && b[1] == 0x8b) return 1;                 /* gzip */
    if (n >= 6 && b[0] == 0xFD && b[1]=='7' && b[2]=='z' &&
        b[3]=='X' && b[4]=='Z' && b[5]==0x00) return 1;                   /* xz   */
    if (n >= 4 && b[0]==0x28 && b[1]==0xB5 && b[2]==0x2F && b[3]==0xFD)
        return 1;                                                        /* zstd */
    if (n >= 10 && b[0]=='B' && b[1]=='Z' && b[2]=='h' &&
        b[3]>='1' && b[3]<='9' &&
        ((b[4]==0x31&&b[5]==0x41&&b[6]==0x59&&b[7]==0x26&&b[8]==0x53&&b[9]==0x59) ||
         (b[4]==0x17&&b[5]==0x72&&b[6]==0x45&&b[7]==0x38&&b[8]==0x50&&b[9]==0x90)))
        return 1;                                                        /* bzip2 */
    return 0;
}

/* Read one buffer from fd into `in`.  Returns bytes read, 0 at eof. */
static size_t crd_fill(CRD *c) {
    ssize_t n;
    if (c->fd_eof) return 0;
    n = read(c->fd, c->in, sizeof(c->in));
    if (n < 0) crd_fatal(c, strerror(errno));
    if (n == 0) { c->fd_eof = 1; return 0; }
    c->in_len = (size_t)n;
    return (size_t)n;
}

static void crd_detect(CRD *c) {
    unsigned char *b = c->in;
    size_t n;
    c->started = 1;
    /* Gather enough of a header to recognise any magic, tolerant of a pipe
     * that dribbles a few bytes per read. */
    while (c->in_len < 16 && !c->fd_eof) {
        ssize_t r = read(c->fd, c->in + c->in_len, sizeof(c->in) - c->in_len);
        if (r < 0) {
            if (c->recover_io) {
                c->error = errno ? errno : EIO;
                return;
            }
            crd_fatal(c, strerror(errno));
        }
        if (r == 0) { c->fd_eof = 1; break; }
        c->in_len += (size_t)r;
    }
    n = c->in_len;
    if (n >= 2 && b[0]==0x1f && b[1]==0x8b) {
        c->type = CRD_GZIP;
        c->z.zalloc = Z_NULL; c->z.zfree = Z_NULL; c->z.opaque = Z_NULL;
        c->z.next_in = Z_NULL; c->z.avail_in = 0;
        if (inflateInit2(&c->z, 15+32) != Z_OK) crd_fatal(c, "inflateInit2 failed");
        c->z.next_in = c->in; c->z.avail_in = (uInt)n;
    } else if (n >= 6 && b[0]==0xFD && b[1]=='7' && b[2]=='z' &&
               b[3]=='X' && b[4]=='Z' && b[5]==0x00) {
        lzma_stream tmp = LZMA_STREAM_INIT;
        c->type = CRD_XZ;
        c->xz = tmp;
        if (lzma_stream_decoder(&c->xz, UINT64_MAX, LZMA_CONCATENATED) != LZMA_OK)
            crd_fatal(c, "lzma_stream_decoder init failed");
        c->xz.next_in = c->in; c->xz.avail_in = n;
    } else if (n >= 10 && b[0]=='B' && b[1]=='Z' && b[2]=='h' &&
               b[3]>='1' && b[3]<='9' &&
               ((b[4]==0x31&&b[5]==0x41&&b[6]==0x59&&b[7]==0x26&&b[8]==0x53&&b[9]==0x59) ||
                (b[4]==0x17&&b[5]==0x72&&b[6]==0x45&&b[7]==0x38&&b[8]==0x50&&b[9]==0x90))) {
        c->type = CRD_BZ2;
        memset(&c->bz, 0, sizeof(c->bz));
        if (BZ2_bzDecompressInit(&c->bz, 0, 0) != BZ_OK)
            crd_fatal(c, "BZ2_bzDecompressInit failed");
        c->bz.next_in = (char *)c->in; c->bz.avail_in = (unsigned)n;
    } else if (n >= 4 && b[0]==0x28 && b[1]==0xB5 && b[2]==0x2F && b[3]==0xFD) {
        c->type = CRD_ZSTD;
        c->zds = ZSTD_createDStream();
        if (!c->zds) crd_fatal(c, "ZSTD_createDStream failed");
        ZSTD_initDStream(c->zds);
        c->in_pos = 0;
    } else {
        c->type = CRD_PLAIN;
        c->in_pos = 0;
    }
}

static int crd_read(CRD *c, void *buf, size_t len) {
    unsigned char *out = buf;
    if (!c->started) crd_detect(c);
    if (c->error) {
        errno = c->error;
        return -1;
    }
    if (c->done || len == 0) return 0;

    if (c->type == CRD_PLAIN) {
        size_t got = 0;
        if (c->in_pos < c->in_len) {          /* serve leftover sniff bytes */
            size_t avail = c->in_len - c->in_pos;
            size_t take = avail < len ? avail : len;
            memcpy(out, c->in + c->in_pos, take);
            c->in_pos += take; got += take;
        }
        if (got < len && !c->fd_eof) {
            ssize_t n = read(c->fd, out + got, len - got);
            if (n < 0) {
                if (c->recover_io) {
                    c->error = errno ? errno : EIO;
                    return -1;
                }
                crd_fatal(c, strerror(errno));
            }
            if (n == 0) c->fd_eof = 1;
            got += (size_t)n;
        }
        if (got == 0) c->done = 1;
        return (int)got;
    }

    if (c->type == CRD_GZIP) {
        c->z.next_out = out; c->z.avail_out = (uInt)len;
        while (c->z.avail_out > 0) {
            size_t before; int r;
            if (c->z.avail_in == 0) {
                if (crd_fill(c) == 0) {
                    if (c->had_member && c->member_out == 0) { c->done = 1; break; }
                    crd_fatal(c, "gzip input truncated (ended inside a member)");
                }
                c->z.next_in = c->in; c->z.avail_in = (uInt)c->in_len;
            }
            before = c->z.avail_out;
            r = inflate(&c->z, Z_NO_FLUSH);
            c->member_out += before - c->z.avail_out;
            if (r == Z_STREAM_END) {
                c->had_member = 1; c->member_out = 0;
                if (c->z.avail_in > 0 || !c->fd_eof) {
                    if (inflateReset(&c->z) != Z_OK) crd_fatal(c, "inflateReset failed");
                    continue;
                }
                c->done = 1; break;
            } else if (r == Z_OK || r == Z_BUF_ERROR) {
                continue;                     /* need input/output; loop refills */
            } else {
                if (c->had_member && c->member_out == 0) { c->done = 1; break; }
                crd_fatal(c, c->z.msg ? c->z.msg : "gzip decode error");
            }
        }
        return (int)(len - c->z.avail_out);
    }

    if (c->type == CRD_XZ) {
        c->xz.next_out = out; c->xz.avail_out = len;
        while (c->xz.avail_out > 0) {
            lzma_ret r;
            if (c->xz.avail_in == 0 && !c->fd_eof) {
                size_t fn = crd_fill(c);
                if (fn) { c->xz.next_in = c->in; c->xz.avail_in = fn; }
            }
            r = lzma_code(&c->xz, c->fd_eof ? LZMA_FINISH : LZMA_RUN);
            if (r == LZMA_STREAM_END) { c->done = 1; break; }
            if (r != LZMA_OK)
                crd_fatal(c, r == LZMA_BUF_ERROR ? "xz input truncated" : "xz decode error");
        }
        return (int)(len - c->xz.avail_out);
    }

    if (c->type == CRD_BZ2) {
        c->bz.next_out = (char *)out; c->bz.avail_out = (unsigned)len;
        while (c->bz.avail_out > 0) {
            unsigned before; int r;
            if (c->bz.avail_in == 0) {
                if (crd_fill(c) == 0) {
                    if (c->had_member && c->member_out == 0) { c->done = 1; break; }
                    crd_fatal(c, "bzip2 input truncated");
                }
                c->bz.next_in = (char *)c->in; c->bz.avail_in = (unsigned)c->in_len;
            }
            before = c->bz.avail_out;
            r = BZ2_bzDecompress(&c->bz);
            c->member_out += before - c->bz.avail_out;
            if (r == BZ_STREAM_END) {
                /* Save BOTH cursors: BZ2_bzDecompressInit (after the memset)
                 * resets the whole stream, so the output position must be
                 * carried across or the next read loses its place. */
                char *ni = c->bz.next_in;  unsigned ai = c->bz.avail_in;
                char *no = c->bz.next_out; unsigned ao = c->bz.avail_out;
                c->had_member = 1; c->member_out = 0;
                if (ai > 0 || !c->fd_eof) {    /* concatenated .bz2 members */
                    BZ2_bzDecompressEnd(&c->bz);
                    memset(&c->bz, 0, sizeof(c->bz));
                    if (BZ2_bzDecompressInit(&c->bz, 0, 0) != BZ_OK)
                        crd_fatal(c, "BZ2_bzDecompressInit failed");
                    c->bz.next_in = ni;  c->bz.avail_in = ai;
                    c->bz.next_out = no; c->bz.avail_out = ao;
                    continue;
                }
                c->done = 1; break;
            } else if (r == BZ_OK) {
                continue;
            } else {
                if (c->had_member && c->member_out == 0) { c->done = 1; break; }
                crd_fatal(c, "bzip2 decode error");
            }
        }
        return (int)(len - c->bz.avail_out);
    }

    if (c->type == CRD_ZSTD) {
        ZSTD_outBuffer ob = { out, len, 0 };
        while (ob.pos < ob.size) {
            ZSTD_inBuffer ib;
            if (c->in_pos >= c->in_len) {
                if (crd_fill(c) == 0) {
                    if (c->zr != 0) crd_fatal(c, "zstd input truncated");
                    c->done = 1; break;
                }
                c->in_pos = 0;
            }
            ib.src = c->in; ib.size = c->in_len; ib.pos = c->in_pos;
            c->zr = ZSTD_decompressStream(c->zds, &ob, &ib);
            c->in_pos = ib.pos;
            if (ZSTD_isError(c->zr)) crd_fatal(c, ZSTD_getErrorName(c->zr));
        }
        return (int)ob.pos;
    }
    return 0;
}

static int crd_eof(CRD *c) {
    if (!c->started) return 0;
    if (c->type == CRD_PLAIN)
        return c->done || (c->fd_eof && c->in_pos >= c->in_len);
    return c->done;
}

static CRD *crd_dopen(int fd) {
    CRD *c;
    if (fd < 0) return NULL;
    c = calloc(1, sizeof(CRD));
    if (!c) return NULL;
    c->fd = fd; c->name = "(stdin)";
    return c;
}

static CRD *crd_open(const char *name) {
    CRD *c;
    int fd = open(name, O_RDONLY
#ifdef O_BINARY
                  | O_BINARY
#endif
                  );
    if (fd < 0) return NULL;
    c = calloc(1, sizeof(CRD));
    if (!c) { close(fd); return NULL; }
    c->fd = fd; c->name = name;
    return c;
}

static void crd_close(CRD *c) {
    if (!c) return;
    switch (c->type) {
        case CRD_GZIP: inflateEnd(&c->z); break;
        case CRD_XZ:   lzma_end(&c->xz); break;
        case CRD_BZ2:  BZ2_bzDecompressEnd(&c->bz); break;
        case CRD_ZSTD: if (c->zds) ZSTD_freeDStream(c->zds); break;
        default: break;
    }
    if (c->fd >= 0) close(c->fd);
    free(c);
}

/*
 * rling is a tool that allows files to be processed in several ways.
 * The main purpose is to remove lines that exist in one or more "remove"
 * files from an input file, without altering line order.  By default,
 * it also removes duplicate lines from the input file (but that can be
 * suppressed with -n).  It's designed to be very (very) fast for very
 * large file sizes (10s to 100s of gigabytes, with hundreds of millions
 * or billions of lines).  Small files are processed effectively instantly
 * (sub second).  The most common use of rling is to remove already processed
 * data from large input sets, for example candidate passwords from a
 * dictionary.
 *
 * Lines are sequences of zero or more characters, terminated by a
 * \n (but \r\n line termination is accepted, and changed to \n).
 *
 * rling uses two (selectable) methods for this:  Hash, and binary search.
 *
 * Hash is the default mode, and usually the fastest.  In this mode, each
 * line is read and the XXHASH64 value is computed, and stored in a hash
 * table.  Duplicates are removed as the input file is processed.  The
 * hash table is automatically sized to the next power of two for the input
 * data, which permits shift-and-mask bucket selection instead of division.
 * This can be overridden with the -p option; non-power-of-two sizes use
 * modulo bucket selection.
 *
 * Binary search is selected with the -b option.  Binary search is
 * usually a bit slower than hash, but uses about half of the memory
 * which may be important with large files and small memory systems.
 *
 * By default, rling uses the maximum number of threads permitted on your
 * system.  You can override this with the -t option, requesting more
 * or fewer threads to be used.  In general, the number of threads
 * used is not important until you get to hundreds of thousands of lines.
 * For example, processing a 1 gigabyte 100,000,000 line file takes 2
 * to 8 seconds on a Power8 system.
 *
 * rling can also output the lines "common" to a group of files (present in
 * both the input, and one or more of the "remove" files).  The -c switch
 * enables this feature.
 *
 * Here are some typical uses:
 *
 * rling infile outfile file1 file2
 * This reads infile, removes duplicates from it, and then removes any
 * lines matching the lines in file1 and file2, then writes the result to
 * outfile.
 *
 * rling infile infile
 * Reads infile, removes duplicate lines, and writes the output back to
 * infile when done.
 *
 * rling -b infile infile
 * Same as above, but uses binary search instead, to reduce memory usage.
 *
 * rling -bc infile outcommon file1 file2
 * Reads infile and outputs to outcommon any lines which exist in infile
 * and file1 or file2.
 *
 * There is no built-in limit on the number of "remove" files that can be
 * applied to a given "input" file.  In fact, you can also use stdin and
 * stdout if you like to augment this.
 *
 * find /dict -type f -print | xargs gzcat | rling infile outfile stdin
 *
 * This will find all files in /dict, then use gzcat to decompress them,
 * piping the output to rling, which then reads infile and then all of
 * stdin, then finally writing the result to outfile.
 *
 * rling was inspired by the "rli" utility from Hashcat, and
 * tychotithonus.  His suggestions, and extensive testing, were
 * foundational.  blazer and hops contributed extensively to the
 * code base - thank you blazer for the qsort_mt code, and hops for
 * multiple suggestions and the xxHash integration.  Thanks also to
 * Cyan4973 for the great work on xxHash
 *
 * Waffle - July, 2020
 *
 * Built with qsort_mt.c 1.8 from 1.88 on: the thread-pool race that could
 * leave one subrange unsorted, with no error, is fixed there.
 */

extern char *optarg;
extern int optind;
extern int optopt;
extern int opterr;
extern int optreset;

#define RLING_VERSION "1.89-shooter.13"
#define RLING_UPSTREAM_VERSION "1.89"
/*
 * $Log: rling.c,v $
 * Shooter release 1.89-shooter.13  2026/12/06
 * Per-file errors no longer terminate many-to-many runs. Log and skip bad
 * inputs/outputs, exclude failed reads from deduplication, and use compact
 * staging names for long basenames. Preserve failed direct-write results
 * separately before continuing.
 *
 * Shooter release 1.89-shooter.12  2026/12/06
 * Disk-backed many-to-many estimates partition temp space, then reserves each
 * partition's expected size plus 25% before creating the next file. DrivePool
 * can place partitions across disks using the updated free-space balance.
 *
 * Shooter release 1.89-shooter.11  2026/12/05
 * Many-to-many progress ETA uses the last ten minutes of progress and the
 * later of the file and byte projections; averaging the two fractions read
 * near zero for hours while millions of small files were left.
 *
 * Shooter release 1.89-shooter.10  2026/12/04
 * Disk-backed (-f) many-to-many rewrites files on the -j threads.  The main
 * thread merges the drop lists and queues each file with its own drops; the
 * queue is bounded by the memory budget.  About 3x faster locally.
 *
 * Shooter release 1.89-shooter.9  2026/12/04
 * Disk-backed (-f) many-to-many gives each file a sequence range as long as
 * its size instead of 24 file bits + 40 line bits, removing the 16,777,215
 * file limit ("too many files for disk-backed mode").
 *
 * Shooter release 1.89-shooter.8  2026/12/04
 * Many-to-many file lists are sorted in parallel with qsort_mt (pointer sort,
 * then one move per record) with a locale-free case-insensitive path compare.
 * 100M-file sets previously sat silent for hours in msvcrt qsort/_stricmp.
 *
 * Shooter release 1.89-shooter.7  2026/12/04
 * Disk-backed (-f) many-to-many shows a Deduplicating progress bar (partitions,
 * temporary bytes processed, rate, ETA) for its second pass.
 *
 * Shooter release 1.89-shooter.6  2026/12/04
 * Many-to-many "input changed" checks ask Windows by path, by directory
 * listing and through an open handle, and accept the file if any answer
 * matches.  Duplicated pooled drives (StableBit DrivePool) answer each way
 * from a different copy whose times can differ by seconds.
 *
 * Shooter release 1.89-shooter.5  2026/12/03
 * Many-to-many writes like upstream rling's output, in -j threads: each file
 * that loses lines is opened and its kept lines are written from memory over
 * it (then the rest is cut off), with no temporary file or rename.  Files
 * that lose no lines are never opened for writing, even with CRLF endings or
 * no final newline.  File times are restored through the open handle.
 *
 * Shooter release 1.89-shooter.4  2026/12/03
 * Many-to-many replaces each file as soon as its own result is written and
 * checked (one "Rewriting" phase, as -f does); --stage-all restores staging
 * and verifying the whole set before any replacement.  Replacements no
 * longer wait for the disk unless --write-through is given.
 *
 * Shooter release 1.89-shooter.3  2026/12/03
 * Many-to-many cleanup of staging files: Ctrl+C, Ctrl+Break, closing the
 * console window, SIGTERM or SIGHUP delete this run's unfinished
 * <file>.rling-<pid>-<n>.tmp files and exit with status 130.  Leftovers from
 * earlier killed runs met while collecting inputs are deleted when their
 * original still exists and their pid is not a running rling process.
 *
 * Shooter release 1.89-shooter.2  2026/12/02
 * Many-to-many mode: deduplicate a whole set of files in place, as if they
 * were one file, keeping each line only in the oldest file (creation time on
 * Windows) that contains it.  Selected by -m, by a single operand, or by two
 * wildcard operands; folders are walked recursively without following links.
 * -e filters by extension.  -f (or an automatic switch when the estimate
 * exceeds -M, default half of RAM) uses a disk-backed partitioned variant with
 * byte-identical results.  -j threads scan folders, check each file once,
 * read inputs and stage/replace results; files that lose no lines are not
 * rewritten.  Progress bars per phase (-v restores per-file lines), an end of
 * run summary, compressed inputs skipped with exit status 2, and UTF-8/long
 * path support on Windows through an embedded manifest.
 *
 * Revision 1.89  2026/11/13 13:58:37  dlr
 * Transparent xz, bzip2 and zstd decompression of input and remove files. A streaming reader (crd_) detects the format from the first bytes and feeds them forward into the decoder, never seeking or reopening the input, so every format works on stdin, pipes and FIFOs as well as regular files; gzip and plain are unchanged. Files of several concatenated streams read as one list. A truncated or corrupt stream is fatal, not a silent short read. zip and 7z are not added, as they need random access. The mmap-staging and plain-versus-stream routing now recognise every compressed magic, not only gzip. Links liblzma, libbz2 and libzstd.
 *
 * Revision 1.88  2026/11/07 19:18:39  dlr
 * Release carrying qsort_mt.c 1.8. That revision fixes a race in allocate_thread that could leave one contiguous subrange unsorted while qsort_mt returned normally, so a sort, dedupe or -L run could produce out-of-order output with no error. No change to rling.c logic; a header note records the qsort_mt revision it is built with.
 *
 * Revision 1.87  2026/09/15 16:29:25  dlr
 * add -L, a stable linear length sort applied after all removal passes
 *
 * Revision 1.86  2026/08/29 14:48:26  dlr
 * Fix the repair map bit set on LLP64 targets (issue #49).
 *
 * SetRepair() built its bit mask with 1UL, which is 64 bits on the LP64
 * platforms but only 32 on Windows.  A shift of 32 or more is undefined there,
 * and x86 masks the count to five bits, so roughly half the repair flags were
 * written to the wrong bit of the word.  Those lines were never re-seated, and
 * their groups kept a later occurrence instead of the first, while the counts
 * and the timings looked entirely correct.  Use (uint64_t)1, matching the
 * existing Commonset/Bloomset macros.
 *
 * Windows only.  The macOS, Linux, FreeBSD and ppc64le builds were never
 * affected.  Reported by delins, whose test duplicates each line at a random
 * earlier position, so that dedupe of the result must reproduce the original
 * file exactly.
 *
 * Verified by cross-building rling.exe and running it under wine: the 1.85
 * binary fails that test, the fixed binary passes.  Also verified on the
 * reporter's file shape at full scale, 60982913 unique lines in 365897478, and
 * against 1.84 across the option matrix.
 *
 * Revision 1.85  2026/08/29 01:00:08  dlr
 * Parallelise the first-occurrence fixup (issue #49).
 * Settle duplicate survivors by ADDRESS rather than by index, which is the
 * criterion comp1() already applies when sorting, so the hash and the sorted
 * dedupe paths agree by construction rather than by coincidence.  A line that
 * loses to a keeper sitting later in the file flags itself in a repair map;
 * the new JOB_FIXUP re-seats only those groups, and runs on every thread,
 * because lowest-address-wins is a minimum and so does not depend on the order
 * in which the repairs are applied.  The serial fixup pass is removed.
 *
 * Duplicates already resolved in file order flag nothing and cost nothing.
 * Determinism now costs 1.2-1.8x over an unguaranteed run instead of 8-10x:
 * 300M lines with 150M duplicates goes from 62.07s to 12.93s, and the old
 * linear-in-duplicates curve is flat.  Output is byte-identical to 1.84 across
 * the mode matrix, is invariant over thread count, and equals the single
 * threaded result.  Costs one bit per line for the repair map.
 *
 * Note in the usage text that the -D duplicate stream contains the same lines
 * every run but its ORDER varies unless -t 1 is used.
 * Shooter release 1.84-shooter.1  2026/09/01
 * Large-file performance improvements, native Windows build fixes, and
 * concurrent remove-file readers with configurable -j/--remove-jobs support.
 *
 * Revision 1.84  2026/07/03 05:52:30  dlr
 * Fix -q word field missing tab separator (regression from rev 1.76 issue #18 TAB rewrite): word field emitted no trailing separator, so -qwc header and rows ran Line and Count together and were unparseable. Add trailing tab to word field in header and data row, matching all other -q fields.
 *
 * Revision 1.83  2026/04/02 16:12:02  dlr
 * Minor cosmetic improvement on very large file reading.
 *
 * Revision 1.82  2026/03/22 17:24:36  dlr
 * Add transparent gzip reading: all input/remove files can be .gz compressed. Uses zlib gzopen/gzread/gzeof. Output always plain. Static-linked libz.a.
 *
 * Revision 1.81  2026/02/28 16:50:56  dlr
 * Rename JOB_WRITE to JOB_WRITEOUT to avoid winspool.h collision
 *
 * Revision 1.79  2026/02/28 14:51:37  dlr
 * Remove spurious revision 1.1 log entry.
 *
 * Revision 1.78  2026/02/28 14:50:02  dlr
 * Improve fixup pass performance for large files (issue #49).
 * Fix CAS retry loop to check for duplicate matches during retry walk,
 * preventing double-insert race condition. Replace O(N) full hash table
 * rebuild with targeted scan that only processes duplicate-marked lines.
 *
 * Revision 1.77  2026/02/23 14:51:00  dlr
 * Fix mode 0 vs mode 1 dedup disagreement (issue #44):
 * 1. Hash/comparison mismatch for embedded CR characters - comparison functions
 *    skip \r but hash included it, causing lines differing only in \r to hash
 *    to different buckets and never be compared. Added hash_line_strip_cr()
 *    helper that strips \r matching comparison behavior before hashing.
 * 2. Stale unique/duplicate counters after fixup pass - parallel JOB_GENHASH
 *    counters were not recalculated after the single-threaded fixup rebuilt
 *    the hash table. Now sets Unique_global and Currem_global from Occ_global.
 * 3. Added missing eol > key bounds check in JOB_GENHASH before accessing
 *    eol[-1] for \r detection, preventing out-of-bounds read on empty lines.
 *
 * Revision 1.76  2026/02/22 06:12:50  dlr
 * Multiple fixes, added a bunch of new features.
 *
 * Revision 1.74  2020/08/24 14:25:43  dlr
 * Fix for abort during write when <8 cores are present on system
 *
 * Revision 1.73  2020/08/23 18:19:40  dlr
 * Another improvement to write performance, and another factor of 3 for sorted writes.
 * This applies primarily to very high speed disk systems (>1gbyte/sec).
 *
 * Revision 1.72  2020/08/22 03:16:37  dlr
 * Improved write speed for already-sorted files, when sort requested.
 *
 * Revision 1.71  2020/08/21 18:03:25  dlr
 * Check incoming list for lexical order.  If already sorted, no need to re-sort.
 *
 * Revision 1.70  2020/08/19 15:58:36  dlr
 * Remove write vector code, replace with buffer.  3x or so faster now
 *
 * Revision 1.69  2020/08/19 04:38:52  dlr
 * Improved read performance on files
 *
 * Revision 1.68  2020/08/17 16:23:25  dlr
 * Fix CRLF vs LF transitions for Windows.  This was working, but I broke it adding mmap
 * support a couple of versions back.
 *
 * Revision 1.67  2020/08/13 06:18:14  dlr
 * Add notes on options
 *
 * Revision 1.66  2020/08/13 03:22:19  dlr
 * Refix typos
 *
 * Revision 1.65  2020/08/12 17:57:15  dlr
 * Add -l option for length-based limits on compare
 *
 * Revision 1.62  2020/08/11 05:32:41  dlr
 * Remove external database, and create my own "virtual memory" for processing large files.
 * This uses mmap to "read" the input file, and to create a temp file for the large
 * internal Sortlist array.  Also, if the input file is not a regular file (if you are
 * using stdin or reading from a named pipe), a staging file is created automatically.
 *
 * This removes the limitations of memory size.  Yes, it is not as fast as reading
 * into real memory, and very large files will still make your disk work very hard,
 * but it should make those with smaller memory systems very happy.  Use the -f
 * mode as before to keep the standard order, or -fs for a faster output, by sorting
 * the final file (yes, sorted output is faster than non-sorted).
 *
 * Revision 1.61  2020/08/10 02:40:24  dlr
 * Add check to see if remove file is the input file - trivial check, so you can force i
 * it by including a trivial path, etc.
 *
 * Revision 1.60  2020/08/05 15:50:06  dlr
 * Add -D to allow duplicates in the input file to be written to a separate file
 *
 * Revision 1.59  2020/08/04 03:52:31  dlr
 * Minor fix - lines (not files) > 2gigabytes handled better now.
 *
 * Revision 1.58  2020/08/03 23:37:22  dlr
 * Add back Log comments
 *
 * Revision 1.57  2020/08/03 22:57:12  dlr
 * Better support for writev on Windows
 *
 * Revision 1.55  2020/08/03 19:32:52  dlr
 * Improve write performance of rling for -s and -c.  This was a two-phase
 * approach: split the load between the cores, and use writev to take
 * advantage of "vectorized" gather capabilities of modern systems.  This
 * more than doubles the speed, going from 112 seconds to 47 seconds to
 * write a billion lines (10 gigabytes).  Still not as fast as the 34 seconds
 * of the linear writes afforded by the default (input file order) but not bad.
 *
 * Revision 1.54  2020/08/03 14:28:17  dlr
 * Fix for last line in remove file not containing line terminator, found by Farid
 *
 * Revision 1.53  2020/08/01 14:07:55  dlr
 * Better handle lines > 25megabytes in length for -f and remove modes
 *
 * Revision 1.52  2020/08/01 03:30:47  dlr
 * Last fix for 0-length lines.
 *
 * Revision 1.51  2020/07/31 23:12:03  dlr
 * fix 0-length lines for -f
 *
 * Revision 1.50  2020/07/31 20:48:33  dlr
 * Shard the database (-f) option.  BDB gets snarky with lots of entries.
 *
 * Revision 1.49  2020/07/30 23:01:44  dlr
 * Portability for clang
 *
 * Revision 1.48  2020/07/30 16:07:46  dlr
 * Add total runtime
 *
 * Revision 1.47  2020/07/29 07:10:54  dlr
 * Improve -2 mode - no third file required.
 *
 * Revision 1.46  2020/07/27 20:08:07  dlr
 * Add statistics option to -q main output.  -q cslw will output count, sstats,
 * length, then the word.  Great to show you the "50%" return point.
 *
 * Revision 1.45  2020/07/25 18:26:37  dlr
 * Improved speed by using qsort_mt for Frequency analysis.  Add better
 * histogram reporting to -q h and -q a options.
 *
 * Revision 1.44  2020/07/24 07:34:14  dlr
 * Added -q for detailed output analysis
 *
 * Revision 1.43  2020/07/23 14:28:31  dlr
 * Minor changes, and bug fix for -n with -f mode
 *
 * Revision 1.42  2020/07/23 13:28:24  dlr
 * Fixed typo on stdin for rli2.  Added additional error checks for the line
 * length.  Line lengths are not limited, but there must be room in the cache
 * for at least 2 lines.
 *
 * Revision 1.40  2020/07/23 05:45:27  dlr
 * add -2 to help
 *
 * Revision 1.39  2020/07/23 05:41:21  dlr
 * Ensure -n and -d dedupe code works for -2 as well.
 *
 * Revision 1.38  2020/07/23 05:11:29  dlr
 * Improve rli2 messages and add time info
 *
 * Revision 1.36  2020/07/22 13:49:16  dlr
 * Chavnge from leveldb to Berkeley db for a 3x improvement in performance.
 *
 * Revision 1.35  2020/07/21 06:48:58  dlr
 * Make -v mode the default.  Will re-use -v later for debug
 *
 * Revision 1.34  2020/07/21 06:22:10  dlr
 * Fix poor linecount performance, add -c mode support for -f
 *
 * Revision 1.33  2020/07/21 02:32:44  dlr
 * added -f option to use filesystem instead of memory to resolve duplicates.
 * Uses leveldb, and performance is... ok.
 *
 * Revision 1.32  2020/07/20 16:13:05  dlr
 * Minor wording change on error message
 *
 * Revision 1.31  2020/07/20 02:45:24  dlr
 * Minor typo, improve stat in early read abort.
 *
 * Revision 1.30  2020/07/19 20:07:24  dlr
 * Make error messages more verbox
 *
 * Revision 1.29  2020/07/19 16:22:50  dlr
 * Minor typo
 *
 * Revision 1.28  2020/07/19 15:39:44  dlr
 * Minor change to define findeol, if no alternative implementations available.
 *
 * Revision 1.27  2020/07/19 03:06:48  dlr
 * Improve portability for AIX and MacOSX
 *
 * Revision 1.26  2020/07/18 15:18:39  dlr
 * Add some comments, improve findeol for intel
 *
 * Revision 1.25  2020/07/17 20:36:28  dlr
 * Left in a debugging line
 *
 * Revision 1.24  2020/07/17 20:20:20  dlr
 * Fix error on line count - end-of-block pointing to a zero-length line would hang
 *
 * Revision 1.23  2020/07/16 06:27:07  dlr
 * Portability for Windows, better EOL handling for CR LF
 *
 * Revision 1.22  2020/07/16 04:31:17  dlr
 * Rounding error on small files with large number of threads
 *
 * Revision 1.21  2020/07/14 17:31:42  dlr
 * Better locking for hash table, append to end of list now.  No more goto :-)
 *
 * Revision 1.20  2020/07/14 04:55:00  dlr
 * Slightly better global locking performance, better handling of hashtable
 *
 * Revision 1.19  2020/07/13 20:21:42  dlr
 * Minor fix for race condition on removing duplicates
 *
 * Revision 1.18  2020/07/13 12:32:06  dlr
 * Better memory estimates, smaller code size
 *
 * Revision 1.17  2020/07/13 07:00:23  dlr
 * Better progress, added hashprime/hashmask autocode
 *
 * Revision 1.16  2020/07/13 06:08:27  dlr
 * Somewhat better progress on hash build, add -i option and input file checking.
 *
 * Revision 1.15  2020/07/13 05:42:37  dlr
 * Fix obscure error on binary-search file write
 *
 * Revision 1.14  2020/07/13 02:01:13  dlr
 * Add back in locking for now
 *
 * Revision 1.13  2020/07/13 01:14:03  dlr
 * Added dynamic memory allocation, effectively unlimited string length.
 *
 * Revision 1.12  2020/07/08 12:33:11  dlr
 * Added -v and debug code for time on each section
 *
 * Revision 1.11  2020/07/08 03:58:17  dlr
 * cleanup, fix uninitialized variables, delete TASK structures
 *
 * Revision 1.10  2020/07/08 00:51:46  dlr
 * Fix findeol bug
 *
 * Revision 1.9  2020/07/07 18:28:07  dlr
 * Minor help change
 *
 * Revision 1.8  2020/07/07 18:25:58  dlr
 * Allow stdin/stdout to be used for files.  Change all human output to stderr
 *
 * Revision 1.7  2020/07/07 17:31:20  dlr
 * made output faster
 *
 * Revision 1.6  2020/07/07 17:01:16  dlr
 * add -c for common line production
 *
 * Revision 1.5  2020/07/07 15:11:03  dlr
 * New qsort_mt code
 *
 * Revision 1.4  2020/07/07 06:04:48  dlr
 * Fix memory init problems
 *
 * Revision 1.3  2020/07/07 03:19:50  dlr
 * Add binary and multithreaded code
 *
 * Revision 1.1  2020/07/03 23:01:50  dlr
 * Initial revision
 *
 *
 */

#include "xxh3.h"


#ifdef POWERPC
/*
#define XXH_VECTOR XXH_VSX
*/
#include <altivec.h>
#endif
#ifdef INTEL
#include <emmintrin.h>
#include <xmmintrin.h>
#endif

extern void qsort_mt(void *a, size_t n, size_t es, int (*cmp)(const void *, const void *), int maxthreads, int forkelem);


/* After LINELIMIT lines, threads kick in */
/* Maximume line length now 4gigabytes */
#define LINELIMIT 100000
#define MEMCHUNK (1024*1000+16)
/* Writemax is the maximum value that writev can handle */
#define WRITEMAX 2147483647

/* Bloom filter size in bits */
#define BLOOMSIZE (1LL << 30)
#define BLOOMMASK ((BLOOMSIZE/8)-1)

#define MAXCHUNK (50*1024*1024)
#define MAXLINE (((MAXCHUNK/2)-16)/2)
#define MAXLINEPERCHUNK (MAXCHUNK/2/8)
#define RINDEXSIZE (MAXLINEPERCHUNK)
struct LineInfo {
    unsigned int offset;
    unsigned int len;
} *Readindex;
static int Cacheindex;
char *Readbuf;


struct WorkUnit {
    struct WorkUnit *next;
    lock *wulock;
    char **Sortlist;
    uint64_t ssize,count,start,end;
} *WUList;


struct Freq {
    uint32_t count,len;
    char *key;
} *Freq;
uint64_t *Histogram;
uint64_t FreqSize;

struct Infiles {
    CRD *fi;		/* for read (remove files) — crd_open/crd_read */
    FILE *fo;		/* for write (output file, index 1 only) — fopen/fwrite */
    char *fn;
    uint64_t line;
    char *Buffer;
    size_t size, curpos, end, eof, unique, dup;
    char *curline;
    uint64_t curlen;
} *Infile;

struct InHeap {
    struct Infiles *In;
};

struct RemoveFileTask;

struct JOB {
    struct JOB *next;
    uint64_t start,end;
    int startline, numline;
    char *readbuf, *fn;
    struct WorkUnit *wu;
    struct LineInfo *readindex;
    struct RemoveFileTask *remove_task;
    char *writeindex;
    FILE *fo;
    int writesize,func;
} *Jobs;

struct RemoveFileTask {
    char *filename;
    uint64_t matched;
    int status;
    int error_code;
    char error_text[256];
};

#define REMOVE_FILE_OK 0
#define REMOVE_FILE_SAME_INPUT 1
#define REMOVE_FILE_DIRECTORY 2
#define REMOVE_FILE_OPEN_ERROR 3
#define REMOVE_FILE_READ_ERROR 4
#define REMOVE_READ_CHUNK (4*1024*1024)


#define JOB_COUNT 1
#define JOB_DEDUPE 2
#define JOB_SEARCH 3
#define JOB_FINDHASH 4
#define JOB_GENHASH 5
#define JOB_WRITEOUT 6
#define JOB_FANAL 7
#define JOB_FIXUP 8
#define JOB_REMOVE_BUFFER 9
#define JOB_DONE 99

struct JOB *FreeHead, **FreeTail;
struct JOB *WorkHead, **WorkTail;
struct WorkUnit *WUHead, **WUTail;

lock *FreeWaiting,*WorkWaiting, *WUWaiting;
lock *Currem_lock, *ReadBuf0, *ReadBuf1;
lock *Common_lock, *Dupe_lock;

FILE *Dupe_fo;
char *Dupe_fn;

uint64_t Currem_global,Unique_global,Write_global, Occ_global;
uint64_t RemoveMatched_global;
uint64_t Maxdepth_global, Maxlen_global, Minlen_global;
uint64_t Line_global, HashPrime, HashMask, HashSize;
int Maxt, Workthread, ProcMode, LenMatch, IsSorted, DoAnalysis;
int RemoveJobs = 8;

char *Modes[] = {
	"Hash (no switch, default mode)",
	"Binary search (-b)",
	"File with Binary search (-f)",
	"Sorted lists (-2)",
	"Analysis mode (-q)",
};


/* Wildcard expansion for Windows is handled by expand_wildcards() below */

#ifdef MAXPATHLEN
#define MDXMAXPATHLEN (MAXPATHLEN)
#else
#define MDXMAXPATHLEN 5000
#endif

char TempPath[MDXMAXPATHLEN+16];


char *Fileinmem, *Fileend;
uint64_t Filesize;
uint64_t WorkUnitLine, WorkUnitSize, MaxMem;
char **Sortlist;

struct Memscale {
    double size, scale;
    char *name;
} Memscale[] = {
{1024,1, "bytes"},
{1024*1024,1024, "kbytes"},
{1024LL*1024L*1024L,1024L*1024L, "Mbytes"},
{1024LL*1024L*1024L*1024L,1024L*1024L*1024L, "Gbytes"},
{1024LL*1024L*1024L*1024L*1024L,1024LL*1024L*1024L*1024L,"Tbytes"}
};

struct Linelist {
    struct Linelist *next;
} *Linel;

struct Linelist **HashLine;

/*
 * Repair map, and stripe locks covering the hash buckets.
 *
 * The parallel hash pass keeps whichever occurrence of a duplicate line
 * wins the insert race, which is not necessarily the one earliest in the
 * file.  A line that loses to a keeper at a HIGHER address flags itself
 * here, and JOB_FIXUP re-seats those groups so the lowest address - the
 * first occurrence - survives.  Address order is file order, and is the
 * same criterion comp1() applies when sorting, so the hash and the sorted
 * dedupe paths agree by construction rather than by coincidence.
 *
 * Lowest-address-wins is a minimum, so it does not care in which order
 * the repairs are applied.  That is what lets this run on all threads;
 * the stripe lock serialises only repairs landing in the same bucket.
 */
uint64_t *Repair;
#define SetRepair(l)  __sync_fetch_and_or(&Repair[(l)>>6],(uint64_t)1<<((l)&63))
#define TestRepair(l) ((Repair[(l)>>6] >> ((l)&63)) & 1)
#define AddrOf(l)     ((uint64_t)Sortlist[l] & 0x7fffffffffffffffL)

#define NSTRIPE 8192
#define LockBucket(j)   while (__sync_lock_test_and_set(&Stripelock[(j)&(NSTRIPE-1)],1))
#define UnlockBucket(j) __sync_lock_release(&Stripelock[(j)&(NSTRIPE-1)])
volatile int Stripelock[NSTRIPE];


struct timespec inittime;
int Dedupe = 1;
int DoCommon = 0, SortOut = 0, SortLen = 0;
uint64_t *Common, *Bloom;
#define Commonset(offset) {__sync_or_and_fetch(&Common[(uint64_t)(offset)/64],(uint64_t)1L << ((uint64_t)(offset) & 0x3f)); }
#define Bloomset(offset) (__sync_fetch_and_or(&Bloom[(uint64_t)(offset)/64],(uint64_t)1L << ((uint64_t)(offset) & 0x3f)) & ((uint64_t)1L <<((uint64_t)(offset) & 0x3f)))
#define Commontest(offset) (Common[(uint64_t)(offset)/64] & (uint64_t)1L << ((uint64_t)(offset) & 0x3f))

/*
 * MarkD(pointer to char*, 64 bit value)
 * MarkD marks a particular entry in the Sortlist array as being a "deleted"
 * line, by setting the most significant bit of the address.  This is not
 * portable, but saves memory.  The validity of the use of this bit is
 * tested for in main, by checking the range of memory used to store the
 * file read in.
 */
uint64_t inline _MarkD(uint64_t *ptr, uint64_t val) {
    return __sync_fetch_and_or(ptr,val);
}
#define MarkDeleted(line) _MarkD((uint64_t *)&Sortlist[line],0x8000000000000000L)





/*
 * prstr prints a \n terminated string, or up to n characters
 */

void prstr(char *s, int n) {
     uint64_t RC = (uint64_t)(s) & 0x7fffffffffffffffL;
     if (s != (char *)RC) fprintf(stderr,"(deleted) ");
     s = (char *)RC;
     while (n-- && *s != '\n') {if (*s >= ' ' && *s < 0x7f) fputc(*s++,stderr); else fprintf(stderr,"0x%02x",*s);}
     fputc(*s,stderr);
}

#ifdef __MACH__
#include <mach/clock.h>
#include <mach/mach.h>
#endif
void current_utc_time(struct timespec *ts) {
#ifdef __MACH__ // OS X does not have clock_gettime, use clock_get_time
    clock_serv_t cclock;
    mach_timespec_t mts;
    host_get_clock_service(mach_host_self(), CALENDAR_CLOCK, &cclock);
    clock_get_time(cclock, &mts);
    mach_port_deallocate(mach_task_self(), cclock);
    ts->tv_sec = mts.tv_sec;
    ts->tv_nsec = mts.tv_nsec;
#else
    clock_gettime(CLOCK_REALTIME, ts);
#endif
}

/* Set by many-to-many mode: a thread that fails because an interrupt handler
   is deleting its staging file waits for the handler instead of exiting. */
static void (*FatalExitHook)(void);

void fatal_exit(void) {
    struct timespec curtime;
    double wtime;
    if (FatalExitHook)
        FatalExitHook();
    current_utc_time(&curtime);
    wtime = (double)curtime.tv_sec + (double)(curtime.tv_nsec) / 1000000000.0;
    wtime -= (double)inittime.tv_sec + (double)(inittime.tv_nsec) / 1000000000.0;
    fprintf(stderr, "Total runtime %.4f seconds\n", wtime);
    exit(1);
}

/*
 * Grow or shrink a file without streaming zero-filled buffers through stdio.
 * The -f sort index can be tens of gigabytes, so writing every byte merely to
 * establish its length is needlessly expensive.  Both ftruncate() and
 * _chsize_s() create the required logical extent directly.
 */
static int resize_file(FILE *file, uint64_t size) {
    if (fflush(file) != 0)
	return -1;
    if (size > (uint64_t)INT64_MAX) {
	errno = EFBIG;
	return -1;
    }
#ifdef _WIN32
    return _chsize_s(_fileno(file), size) == 0 ? 0 : -1;
#else
    return ftruncate(fileno(file), (off_t)size);
#endif
}

static void *resize_mapping(void *mapping, uint64_t old_size,
	uint64_t new_size, FILE *file) {
    void *new_mapping;

    if (resize_file(file,new_size) != 0)
	return MAP_FAILED;
#ifdef __linux__
    new_mapping = mremap(mapping,old_size,new_size,MREMAP_MAYMOVE);
#else
    if (munmap(mapping,old_size) != 0)
	return MAP_FAILED;
    new_mapping = mmap(NULL,new_size,PROT_READ|PROT_WRITE,
	MAP_FILE|MAP_SHARED,fileno(file),0L);
#endif
    return new_mapping;
}

/*
 * findeol(pointer, length)
 *
 * findeol searches for the next eol character (\n, 0x0a) in a string
 *
 * The Intel version uses SSE to process 64 bits at a time.  This only
 * is able to work because I ensure that the Fileinmem buffer has adequate
 * space (16 bytes) following it to ensure that reading past the end won't
 * read memory not available and cause a fault.
 *
 * This is important to the operation of this program, and care should be
 * taken to ensure that the performance of this function is kept fast
 */

#if !defined(POWERPC) && !defined(INTEL)
#define findeol(a,b) memchr(a,10,b)
#endif

#ifdef POWERPC
#define findeol(a,b) memchr(a,10,b)
#endif

#ifdef INTEL
inline char *findeol(char *s, int64_t l) {
  unsigned int align, res, f;
  __m128i cur, seek;

  if (l <=0) return (NULL);

  seek = _mm_set1_epi8('\n');
  align = ((uint64_t) s) & 0xf;
  s = (char *) (((uint64_t) s) & 0xfffffffffffffff0L);
  cur = _mm_load_si128((__m128i const *) s);
  res = _mm_movemask_epi8(_mm_cmpeq_epi8(seek, cur)) >> align;

  f = ffs(res);
  res <<= align;
  if (f && (f <= l))
    return (s + ffs(res) - 1);
  s += 16;
  l -= (16 - align);

  while (l >= 16) {
    cur = _mm_load_si128((__m128i const *) s);
    res = _mm_movemask_epi8(_mm_cmpeq_epi8(seek, cur));
    f = ffs(res);
    if (f)
      return (s + f - 1);
    s += 16;
    l -= 16;
  }
  if (l > 0) {
    cur = _mm_load_si128((__m128i const *) s);
    res = _mm_movemask_epi8(_mm_cmpeq_epi8(seek, cur));
    f = ffs(res);
    if (f && (f <= l)) {
      return (s + f - 1);
    }
  }
  return (NULL);
}
#endif

/*
 * Write_dupe(pointer to line, max line length)
 * Write_dupe appends the current line to the Dupe_fo file, which is opened in
 * response to a -D command line option.  This is called when a duplicate line is
 * detected.  Because any number of threads may attempt to call, this locks
 * prior to writing.
 */

void Write_dupe(char *line, uint64_t len) {
    char *eol;
    uint64_t llen;

    if (!Dupe_fo || !Dedupe) return;
    eol = findeol(line,len);
    if (!eol) eol = &line[len];
    llen = (eol-line)+1;
    possess(Dupe_lock);
    if (fwrite(line,llen,1,Dupe_fo) != 1) {
        fprintf(stderr,"Writing duplicates file failed.  Disk full?\n");
	perror(Dupe_fn);
	fatal_exit();
    }
    release(Dupe_lock);
}
    
/* get_nprocs
 *
 * Returns the available number of threads that this program has access to
 * and this value is used to set the number of simultaneous work threads
 * for large files.
 */
#ifdef _SC_NPROCESSORS_ONLN
#ifdef MACOSX
#include <sys/sysctl.h>
int get_nprocs() {
    int numCPUs;
    size_t len = sizeof(numCPUs);
    int mib[2] = { CTL_HW, HW_NCPU };
    if (sysctl(mib, 2, &numCPUs, &len, NULL, 0))
      return 1;
    return numCPUs;
}
#else
int get_nprocs() {
    int numCPUs;
    numCPUs = sysconf(_SC_NPROCESSORS_ONLN);
    if (numCPUs <=0)
      numCPUs = 1;
    return(numCPUs);
}
#endif
#endif
#ifdef SPARC
#ifndef AIX
int get_nprocs() { return(1); }
#endif
#endif
#ifdef _WIN32
#include <windows.h>

int get_nprocs() {
    SYSTEM_INFO SysInfo;
    ZeroMemory(&SysInfo,sizeof(SYSTEM_INFO));
    GetSystemInfo(&SysInfo);
    return SysInfo.dwNumberOfProcessors;
}

/*
 * expand_wildcards - expand glob patterns in argv for Windows
 *
 * Windows cmd.exe does not expand wildcards before passing args to programs,
 * so we do it manually using FindFirstFileA/FindNextFileA.
 * Only args at index >= start are expanded (to skip input/output files).
 * Returns a new argv array (caller must free), or NULL on allocation failure.
 * On failure, the caller should fall back to the original argv.
 */
static char **expand_wildcards(int argc, char **argv, int start, int *new_argc) {
    int cap = argc + 64;
    int count = 0;
    char **nargv = (char **)malloc(cap * sizeof(char *));
    if (!nargv) return NULL;

    /* Copy args before start index as-is */
    for (int i = 0; i < start && i < argc; i++) {
        nargv[count++] = argv[i];
    }

    for (int i = start; i < argc; i++) {
        /* Check if this arg contains wildcard characters */
        if (!strchr(argv[i], '*') && !strchr(argv[i], '?')) {
            if (count >= cap) {
                cap *= 2;
                char **tmp = (char **)realloc(nargv, cap * sizeof(char *));
                if (!tmp) { free(nargv); return NULL; }
                nargv = tmp;
            }
            nargv[count++] = argv[i];
            continue;
        }

        /* Extract directory prefix from the pattern */
        char dir[MDXMAXPATHLEN+16];
        dir[0] = '\0';
        const char *last_sep = strrchr(argv[i], '/');
        const char *last_bsep = strrchr(argv[i], '\\');
        if (last_bsep && (!last_sep || last_bsep > last_sep))
            last_sep = last_bsep;
        if (last_sep) {
            size_t dlen = (size_t)(last_sep - argv[i] + 1);
            if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
            memcpy(dir, argv[i], dlen);
            dir[dlen] = '\0';
        }

        WIN32_FIND_DATAA fd;
        HANDLE hFind = FindFirstFileA(argv[i], &fd);
        if (hFind == INVALID_HANDLE_VALUE) {
            /* No matches - keep original pattern so downstream reports error */
            if (count >= cap) {
                cap *= 2;
                char **tmp = (char **)realloc(nargv, cap * sizeof(char *));
                if (!tmp) { free(nargv); return NULL; }
                nargv = tmp;
            }
            nargv[count++] = argv[i];
            continue;
        }

        int matched = 0;
        do {
            /* Skip directories */
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;

            if (count >= cap) {
                cap *= 2;
                char **tmp = (char **)realloc(nargv, cap * sizeof(char *));
                if (!tmp) { FindClose(hFind); free(nargv); return NULL; }
                nargv = tmp;
            }

            /* Allocate full path: dir + filename */
            size_t dlen = strlen(dir);
            size_t flen = strlen(fd.cFileName);
            char *path = (char *)malloc(dlen + flen + 1);
            if (!path) { FindClose(hFind); free(nargv); return NULL; }
            memcpy(path, dir, dlen);
            memcpy(path + dlen, fd.cFileName, flen + 1);
            nargv[count++] = path;
            matched++;
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);

        /* If nothing matched (all were directories), keep original */
        if (!matched) {
            if (count >= cap) {
                cap *= 2;
                char **tmp = (char **)realloc(nargv, cap * sizeof(char *));
                if (!tmp) { free(nargv); return NULL; }
                nargv = tmp;
            }
            nargv[count++] = argv[i];
        }
    }

    *new_argc = count;
    return nargv;
}
#endif



/*
 * commify takes a large integer (long long), and returns a char *
 * to a static space with commas inserted to make large numbers more
 * readable.
 */
static char Commify[128];
char *commify(uint64_t source) {
  char temp[128];
  char *s, *d;
  int len, targlen, x;

  sprintf(temp, "%"PRIu64, source);
  len = strlen(temp);
  targlen = len + ((len - 1) / 3);
  d = &Commify[targlen];
  s = &temp[len];
  *d-- = *s--;
  for (x = 1; x <= len && d >= Commify; x++) {
    *d-- = *s--;
    if ((x % 3) == 0 && x && d >= Commify)
      *d-- = ',';
  }
  return (Commify);
}

/*
 * mystrcmp compares two \n-terminated strings
 * Just like strcmp, but instead of nul termination...
 */
int mystrcmp(const char *a, const char *b) {
  const unsigned char *s1 = (const unsigned char *) a;
  const unsigned char *s2 = (const unsigned char *) b;
  unsigned char c1, c2;
      do
	{
	  c1 = (unsigned char) *s1++;
	  if (c1 == '\r')
	      c1 = (unsigned char) *s1++;
	  c2 = (unsigned char) *s2++;
	  if (c2 == '\r') 
	      c2 = (unsigned char) *s2++;
	  if (c1 == '\n')
	    return (c2 == '\n') ? 0 : -1;
	  if (c2 == '\n')
	    return 1;
	}
      while (c1 == c2);
      return c1 - c2;
}

int mylstrcmp(const char *a, const char *b) {
  const unsigned char *s1 = (const unsigned char *) a;
  const unsigned char *s2 = (const unsigned char *) b;
  unsigned char c1, c2;
  int len, ilen = LenMatch;
  if (ilen == 0) {
      do
	{
	  c1 = (unsigned char) *s1++;
	  if (c1 == '\r')
	      c1 = (unsigned char) *s1++;
	  c2 = (unsigned char) *s2++;
	  if (c2 == '\r') 
	      c2 = (unsigned char) *s2++;
	  if (c1 == '\n')
	    return (c2 == '\n') ? 0 : -1;
	  if (c2 == '\n')
	    return 1;
	}
      while (c1 == c2);
      return c1 - c2;
  } else {
      len = 0;
      do
	{
	  c1 = (unsigned char) *s1++;
	  if (c1 == '\r')
	      c1 = (unsigned char) *s1++;
	  c2 = (unsigned char) *s2++;
	  if (c2 == '\r') 
	      c2 = (unsigned char) *s2++;
	  if (c1 == '\n')
	    return (c2 == '\n') ? 0 : -1;
	  if (c2 == '\n')
	    return 1;
	}
      while (c1 == c2 && ++len < ilen);
      return c1 - c2;
  }
}


/*
 * comp1 compares two Sortline[] strings, and removes the "deleted"
 * bit in case one ore more of the strings are in the deleted state.
 */
int comp1(const void *a, const void *b) {
    char *a1 = *((char **)a);
    char *b1 = *((char **)b);
    a1 = (char *)((uint64_t)a1 & 0x7fffffffffffffffL);
    b1 = (char *)((uint64_t)b1 & 0x7fffffffffffffffL);
    int r = mystrcmp(a1,b1);
    if (r) return(r);
    if (a1 < b1) return(-1);
    if (a1 > b1) return(1);
    return(0);
}
/*
 * comp2 compares a key against the (potentially deleted) Sortline[] entry
 * it removes the deleted bit before comparison
 */
int comp2(const void *a, const void *b) {
    char *a1 = (char *)a;
    char *b1 = (char *)(((uint64_t)*((char **)b)) & 0x7fffffffffffffffL);
    return(mylstrcmp(a1,b1));
}
/* comp3 compares the addresses pointed to by the Sortline[] array.
 * This is used to sort the array back into input-file line order, but also
 * moves all of the deleted lines to the end.
 */
int comp3(const void *a, const void *b) {
    uint64_t a1 = (uint64_t)(*((char **)a));
    uint64_t b1 = (uint64_t)(*((char **)b));
    if (a1 > b1) return(1);
    if (a1 < b1) return(-1);
    return(0);
}


/*
 * linelen returns the length the WRITER will use: up to the newline, less one
 * trailing \r.  Taking it from the same place the output does keeps the
 * ordering and the written lines in agreement.  The deleted bit is masked off
 * first, so a removed line still has a length and is simply carried along.
 */
static inline uint64_t linelen(char *p) {
    char *key = (char *)((uint64_t)p & 0x7fffffffffffffffL);
    char *eol = findeol(key, Fileend - key);
    if (!eol) eol = Fileend;
    if (eol > key && eol[-1] == '\r') eol--;
    return (uint64_t)(eol - key);
}

/*
 * comp6 orders by line length and falls back to comp1, so the result is a
 * total order and a run is reproducible.  This is only reached when the
 * counting sort cannot obtain its working array; the counting sort is both
 * faster and stable, and is preferred.
 */
int comp6(const void *a, const void *b) {
    uint64_t la = linelen(*((char **)a));
    uint64_t lb = linelen(*((char **)b));
    if (la < lb) return(-1);
    if (la > lb) return(1);
    return(comp1(a,b));
}

/*
 * comp5 is used for the frequency analysis. The sort here
 * does double duty, in that there can be "gaps" in the frequency
 * table structure, because it is processed with many threads.
 * If all words in the list are unique, there will be no gaps
 * If there are, comp5 helps to sort them to the end of the list
 * by looking for null pointers
 */
int comp5(const void *a, const void *b) {
    struct Freq *a1 = (struct Freq *)a;
    struct Freq *b1 = (struct Freq *)b;
    if (!a1->key || !b1->key) {
	if (!a1->key) return(1);
	if (!b1->key) return(-1);
	return(0);
    }
    if (a1->count < b1->count) return(1);
    if (a1->count > b1->count) return(-1);
    return(mystrcmp(a1->key,b1->key));
}


/*
 * MDXALIGN forces the process to start on an appropriate boundary.  Windows
 * gets picky about the offset of a particular thread function
 */
#ifdef MDX_BIT32
#ifndef NOTINTEL
#define MDXALIGN __attribute__((force_align_arg_pointer))
#else
#define MDXALIGN
#endif
#else
#define MDXALIGN
#endif

/*
 * hash_line_strip_cr - compute XXH3 hash with \r characters stripped.
 *
 * The comparison functions (mystrcmp/mylstrcmp) skip \r characters,
 * so two lines differing only in embedded \r compare as equal.
 * The hash must be consistent: lines that compare equal must hash equal.
 * Fast path (no \r in line) calls XXH3_64bits directly.
 */
static uint64_t hash_line_strip_cr(const char *key, int64_t llen) {
    if (llen <= 0)
	return XXH3_64bits(key, 0);
    if (!memchr(key, '\r', llen))
	return XXH3_64bits(key, llen);
    /* Strip \r matching comparison behavior: if byte is \r, take next byte */
    char smallbuf[4096];
    char *buf = (llen <= (int64_t)sizeof(smallbuf)) ? smallbuf : malloc(llen);
    const unsigned char *src = (const unsigned char *)key;
    const unsigned char *end = src + llen;
    int64_t newlen = 0;
    unsigned char c;
    while (src < end) {
	c = *src++;
	if (c == '\r' && src < end)
	    c = *src++;
	buf[newlen++] = c;
    }
    uint64_t hash = XXH3_64bits(buf, newlen);
    if (buf != smallbuf) free(buf);
    return hash;
}

static uint64_t remove_match_line(char *key, int ch);

/*
 * procjob is the main processing thread function.  It runs as a separate
 * thread, and up to Maxt threads can be running simultaneously.
 * In most cases, jobs are pulled from the head of the WorkWaiting
 * list, processed, and then the job is returned to the FreeWaiting list.
 * The exception is JOB_DONE, which stays on the head of the list, to
 * allow a single job to terminate all of the active procjob threads.
 *
 * JOB_COUNT is the first operation called. It finds each line in the file
 * and returns Sortlist[]-style entries into a buffer (which is temporarily
 * allocated from the remove-file-read-buffers).  This is done so that
 * Sortlist can be allocated from contiguous space, making realloc much
 * cheaper (both on time and memory). Large numbers of lines can then
 * expands the Sortlist until the whole file is processed.  The test
 * cases for rling have hundreds of millions of lines, or billions.  This
 * is also the process that removes Windows-style (\r\n) line termination
 * from the input file.
 *
 * JOB_DEDUPE is used only when Sortlist has been sorted into lexical order
 * (which usually means -b).  It takes the lines from job->start to job->end
 * and looks for duplicates.  The caller must ensure than duplicate lines
 * don't cross the job->end boundaries.
 *
 * JOB_SEARCH does a binary search on a block of input lines read from the
 * remove files.  If matches are found, the matching line(s) are marked
 * as deleted.  This is only used in -b mode.
 *
 * JOB_FINDHASH does a hash lookup search on a block of input lines read
 * from the remove files.  If matches are found, the matching lines
 * are marked as deleted.  This is only used in -h mode
 *
 * JOB_GENHASH generates the hash table for groups of lines.  This
 * use a compare-and-swap method of locking the linked list built from the
 * hash table, rather than a global lock on the hash table, improving
 * performance somewhat.  It is a linked list, however, and is searched
 * sequentially.
 *
 * JOB_WRITEOUT finds all non-deleted lines in a given range, and assembles
 * them as a contiguous memory block, so that a single fwrite() call can
 * write a large block of memory.  The output file is kept in order by
 * having each thread wait-its-turn after the memory block is created,
 * before writing.
 *
 * JOB_DONE leaves the job on the work list, and terminates the thread.
 */

MDXALIGN void procjob(void *dummy) {
    struct JOB *job;
    struct WorkUnit *wu, *wulast, *wunext;
    struct Linelist *cur, *next, *last;
    char **sorted, *key, *newline, *eol;
    uint64_t x, unique, occ, rem,thisnum, crc, index, j, RC, COM, thisend;
    int64_t llen, maxdepth, minlen, maxlen;
    int res, curline, numline, ch, delflag, outcount;
    int issorted;

    while (1) {
        possess(WorkWaiting);
	wait_for(WorkWaiting, NOT_TO_BE, 0);
	job = WorkHead;
	if (!job || job->func == 0) {
	    fprintf(stderr,"Job null - exiting\n");
	    fatal_exit();
	}
	if (job->func == JOB_DONE) {
	    release(WorkWaiting);
	    return;
	}
	WorkHead = job->next;
	if (WorkHead == NULL)
	    WorkTail = &WorkHead;
	twist(WorkWaiting, BY, -1);
	job->next = NULL;

	switch(job->func) {
	    case JOB_COUNT:
	        wu = job->wu;
		j = wu->count = 0;
		index = job->start;
		wu->start = index;
		minlen = (uint32_t) -1L;
		maxlen = 0;
		issorted = IsSorted;
		do {
		    newline = &Fileinmem[index];
		    wu->Sortlist[j++] = newline;
		    eol = findeol(newline,job->end-index);
		    if (!eol)
		       eol = &Fileinmem[job->end];
		    llen = eol - newline;
		    index += llen + 1;
		    if (llen > maxlen) maxlen = llen;
		    if (llen < minlen) minlen = llen;
		    if (index >= job->end || j >= wu->ssize) {
		        wu->count = j;
		        wu->end = index;
			possess(WUWaiting);
			possess(wu->wulock);
			wu->next = NULL;
			for (wulast = NULL, wunext = WUHead; wunext; wulast=wunext,wunext = wunext->next)
			    if (wu->start < wunext->start)
			        break;
			if (wunext == NULL) {
			    *WUTail = wu;
			    WUTail = &(wu->next);
			} else {
			   if (wulast == NULL) {
			       WUHead = wu;
			       wu->next = wunext;
			    } else {
			        if (WUTail == &(wunext->next)) {
				    *WUTail = wu;
				    WUTail = &(wu->next);
				} else {
				    wu->next = wunext;
				    wulast->next = wu;
				}
			    }
			}
			twist(wu->wulock, BY, +1);
			twist(WUWaiting,BY,+1);
			possess(wu->wulock);
			wait_for(wu->wulock,TO_BE,0);
			release(wu->wulock);
			wu->start = index;
			j = wu->count = 0;
		    }
		    if (issorted) {
			if (index < job->end && mystrcmp(newline,&Fileinmem[index]) > 0) {
			    issorted = 0;
			    while (issorted != IsSorted)
				__sync_val_compare_and_swap(&IsSorted,IsSorted,issorted);
			}
		    }
		} while (index < job->end);
		while (maxlen > Maxlen_global)
		    __sync_val_compare_and_swap(&Maxlen_global,Maxlen_global,maxlen);
		while (minlen < Minlen_global)
		    __sync_val_compare_and_swap(&Minlen_global,Minlen_global,minlen);
		break;

	    case JOB_DEDUPE:
		key = Sortlist[job->start];
		unique = 1; rem =0;
		for (index=job->start+1; index < job->end; index++) {
		    if (mylstrcmp(key,Sortlist[index]) == 0) {
			rem++;
			Write_dupe(Sortlist[index],Fileend - Sortlist[index]);
			MarkDeleted(index);
		    } else {
			unique++;
			key = Sortlist[index];
		    }
		}
		__sync_add_and_fetch(&Currem_global,rem);
		__sync_add_and_fetch(&Unique_global,unique);
		break;


	    case JOB_SEARCH:
		rem = 0;
		numline = 0;
	        for (curline = job->startline; numline < job->numline; curline++,numline++) {
  		    key = &job->readbuf[job->readindex[curline].offset];
		    key[job->readindex[curline].len] = '\n';

		    sorted = bsearch(
			    key,
			    &Sortlist[job->start],
			    job->end,
			    sizeof (char **),
			    comp2);
		    if (sorted) {
			uint64_t work;

			for (work = sorted - Sortlist;work < job->end  && comp2(key,&Sortlist[work]) == 0; work--) {
			    RC = MarkDeleted(work);
			    if ((RC & 0x8000000000000000L) == 0) {
				if (DoCommon)
				    Commonset(RC-(uint64_t)(Fileinmem));
				rem++;
			    }
			}
			for (work = (sorted - Sortlist) + 1;work < job->end && comp2(key,&Sortlist[work]) == 0; work++) {
			    RC = MarkDeleted(work);
			    if ((RC & 0x8000000000000000L) == 0) {
				if (DoCommon)
				    Commonset(RC-(uint64_t)(Fileinmem));
				rem++;
			    }
			}
		    }
		}
		if (rem) {
		    __sync_add_and_fetch(&Currem_global,rem);
		}
		if (job->readbuf == Readbuf) {
		    possess(ReadBuf0);
		    twist(ReadBuf0,BY, -1);
		} else {
		    possess(ReadBuf1);
		    twist(ReadBuf1,BY, -1);
		}
		break;

	    case JOB_FINDHASH:
		rem = 0;
		numline = 0;
		if (HashMask) {
		    for (curline=job->startline; numline<job->numline; curline++,numline++) {

			key = &job->readbuf[job->readindex[curline].offset];
			ch = job->readindex[curline].len;
			key[ch] = '\n';
			crc = XXH3_64bits(key,ch);
			for (cur = HashLine[crc&HashMask];cur;cur = cur->next) {
			    thisnum = cur - Linel;
			if (((((uint64_t)Sortlist[thisnum])&0x8000000000000000L) == 0) && comp2(key, &Sortlist[thisnum]) == 0) {
				RC = MarkDeleted(thisnum);
				if ((RC & UINT64_C(0x8000000000000000)) == 0) {
				    if (DoCommon)
					Commonset(RC - (uint64_t)Fileinmem);
				    rem++;
				}
			    }
			}
		    }
		} else {
		    for (curline=job->startline; numline<job->numline; curline++,numline++) {

			key = &job->readbuf[job->readindex[curline].offset];
			ch = job->readindex[curline].len;
			key[ch] = '\n';
			crc = XXH3_64bits(key,ch);
			for (cur = HashLine[crc%HashPrime];cur;cur = cur->next) {
			    thisnum = cur - Linel;
			if (((((uint64_t)Sortlist[thisnum])&0x8000000000000000L) == 0) && comp2(key, &Sortlist[thisnum]) == 0) {
				RC = MarkDeleted(thisnum);
				if ((RC & UINT64_C(0x8000000000000000)) == 0) {
				    if (DoCommon)
					Commonset(RC - (uint64_t)Fileinmem);
				    rem++;
				}
			    }
			}
		    }
		}
		if (rem) {
		    __sync_add_and_fetch(&Currem_global,rem);
		}
		if (job->readbuf == Readbuf) {
		    possess(ReadBuf0);
		    twist(ReadBuf0,BY, -1);
		} else {
		    possess(ReadBuf1);
		    twist(ReadBuf1,BY, -1);
		}
		break;

	    case JOB_REMOVE_BUFFER:
		rem = 0;
		key = job->readbuf;
		eol = job->readbuf + job->end;
		while (key < eol) {
		    char *line_end = memchr(key,'\n',eol-key);
		    size_t line_len;
		    if (!line_end)
			line_end = eol;
		    line_len = line_end-key;
		    if (line_len < MAXLINE) {
			if (line_len && key[line_len-1] == '\r') {
			    key[line_len-1] = '\n';
			    line_len--;
			}
			rem += remove_match_line(key,(int)line_len);
		    }
		    key = line_end < eol ? line_end+1 : eol;
		}
		if (rem) {
		    __sync_add_and_fetch(&job->remove_task->matched,rem);
		    __sync_add_and_fetch(&RemoveMatched_global,rem);
		}
		free(job->readbuf);
		job->readbuf = NULL;
		job->remove_task = NULL;
		break;

	    case JOB_GENHASH:
		occ = unique = rem = 0;
		maxdepth = 0;
	        ch = Dedupe;
		if (HashMask) {
		    int lastp = 99, progress;
		    for (index = job->start; index < job->end; index++) {
			if (job->start == 0){
			    progress = (index*100)/job->end;
			    if (progress != lastp) {
				lastp = progress;
				fprintf(stderr,"%c%c%c%c%3d%%",8,8,8,8,progress);fflush(stderr);
			    }
			}
			key = Sortlist[index];
			eol = findeol(key,Fileend-key);
			if (!eol) eol = Fileend;
			if (eol > key && eol[-1] == '\r') eol--;
			llen = eol - key;
			crc = hash_line_strip_cr(key,llen);
			j = crc & HashMask;
		        next = &Linel[index];
		        next->next = HashLine[j];
			if (!next->next && __sync_bool_compare_and_swap(&HashLine[j],next->next,next)) {
			    unique++;occ++;
			    continue;
			}
			delflag =  (((uint64_t)Sortlist[index]) & 0x8000000000000000L) ? 1 : 0;
			for (x=0,last = cur = HashLine[j]; !delflag && cur; x++) {
			    if (ch) {
				res = comp2(key,&Sortlist[cur - Linel]);
				if (res == 0) {
				    if (((uint64_t)key & 0x7fffffffffffffffL) < AddrOf(cur - Linel))
				        SetRepair(index);
				    delflag = 1;
				    Write_dupe(key,llen);
				    MarkDeleted(index);
				    rem++;
				    break;
				}
			    }
			    last = cur;
			    cur = cur->next;
			}
			if (x > maxdepth) maxdepth = x;
			if (!delflag) {
			    next->next = NULL;
			    while (last) {
			        if (__sync_bool_compare_and_swap(&last->next,next->next,next))
				break;
				last = last->next;
				if (last && ch && comp2(key,&Sortlist[last - Linel]) == 0) {
				    if (((uint64_t)key & 0x7fffffffffffffffL) < AddrOf(last - Linel))
				        SetRepair(index);
				    delflag = 1;
				    Write_dupe(key,llen);
				    MarkDeleted(index);
				    rem++;
				    break;
				}
			    }
			    if (!delflag)
				unique++;
			}
		    }
		} else {
		    int lastp = 99, progress;
		    for (index = job->start; index < job->end; index++) {
			if (job->start == 0){
			    progress = (index*100)/job->end;
			    if (progress != lastp) {
				lastp = progress;
				fprintf(stderr,"%c%c%c%c%3d%%",8,8,8,8,progress);fflush(stderr);
			    }
			}
			key = (char *)((uint64_t)Sortlist[index] & 0x7fffffffffffffffL);
			eol = findeol(key,Fileend-key);
			if (!eol) eol = Fileend;
			if (eol > key && eol[-1] == '\r') eol--;
			llen = eol - key;
			crc = hash_line_strip_cr(key,llen);
			j = crc % HashPrime;
		        next = &Linel[index];
		        next->next = HashLine[j];
			if (!next->next && __sync_bool_compare_and_swap(&HashLine[j],next->next,next)) {
			    unique++;occ++;
			    continue;
			}
			delflag =  (((uint64_t)Sortlist[index]) & 0x8000000000000000L) ? 1 : 0;
			for (x=0,last = cur = HashLine[j]; !delflag && cur; x++) {
			    if (ch) {
				res = comp2(key,&Sortlist[cur - Linel]);
				if (res == 0) {
				    if (((uint64_t)key & 0x7fffffffffffffffL) < AddrOf(cur - Linel))
				        SetRepair(index);
				    delflag = 1;
				    Write_dupe(key,llen);
				    MarkDeleted(index);
				    rem++;
				    break;
				}
			    }
			    last = cur;
			    cur = cur->next;
			}
			if (x > maxdepth) maxdepth = x;
			if (!delflag) {
			    next->next = NULL;
			    while (last) {
			        if (__sync_bool_compare_and_swap(&last->next,next->next,next))
				break;
				last = last->next;
				if (last && ch && comp2(key,&Sortlist[last - Linel]) == 0) {
				    if (((uint64_t)key & 0x7fffffffffffffffL) < AddrOf(last - Linel))
				        SetRepair(index);
				    delflag = 1;
				    Write_dupe(key,llen);
				    MarkDeleted(index);
				    rem++;
				    break;
				}
			    }
			    if (!delflag)
				unique++;
			}
		    }

		}
		if (maxdepth > Maxdepth_global) {
		    while (!__sync_bool_compare_and_swap(&Maxdepth_global,Maxdepth_global,maxdepth));
		}
		__sync_add_and_fetch(&Currem_global, rem);
		__sync_add_and_fetch(&Unique_global, unique);
		__sync_add_and_fetch(&Occ_global, occ);
		break;

	    case JOB_FIXUP:
		/*
		 * Re-seat the groups flagged by the hash pass so that the
		 * first occurrence in the file is the survivor.  Only
		 * flagged lines are examined, so a run whose duplicates
		 * were already resolved in file order pays nothing here.
		 */
		for (index = job->start; index < job->end; index++) {
		    if (!TestRepair(index)) continue;
		    key = (char *)((uint64_t)Sortlist[index] & 0x7fffffffffffffffL);
		    eol = findeol(key,Fileend-key);
		    if (!eol) eol = Fileend;
		    if (eol > key && eol[-1] == '\r') eol--;
		    llen = eol - key;
		    crc = hash_line_strip_cr(key,llen);
		    if (HashMask)
			j = crc & HashMask;
		    else
			j = crc % HashPrime;

		    LockBucket(j);
		    last = NULL;
		    for (cur = HashLine[j]; cur; last = cur, cur = cur->next) {
			if (comp2(key,&Sortlist[cur - Linel]) == 0) {
			    thisnum = cur - Linel;
			    if ((uint64_t)key < AddrOf(thisnum)) {
				MarkDeleted(thisnum);
				Sortlist[index] = key;
				Linel[index].next = cur->next;
				if (last)
				    last->next = &Linel[index];
				else
				    HashLine[j] = &Linel[index];
			    }
			    break;
			}
		    }
		    UnlockBucket(j);
		}
		break;

	    case JOB_WRITEOUT:
		unique = 0;
		thisend = (uint64_t)Fileend;
		if (DoCommon || (SortOut && !IsSorted) || ProcMode == 2 || SortLen) {
		    uint64_t twrite;
		    twrite = 0;
		    newline = job->writeindex;
		    for (outcount=0,index = job->start; index < job->end; index++) {
			RC = (uint64_t)Sortlist[index];
		        if (DoCommon) {
			    RC &= 0x7fffffffffffffffL;
			    if(Commontest(RC-(uint64_t)Fileinmem) == 0)
				continue;
			} else {
			    if (RC & 0x8000000000000000L) continue;
			}
			unique++;
			key= (char*)RC;
			eol = findeol(key,thisend-RC);
			if (!eol) eol = (char *)thisend;
			if (eol > key && eol[-1] == '\r') eol--;
			llen = eol-key;
			if ((twrite + llen +1) >= job->writesize) {
			    possess(Common_lock);
			    wait_for(Common_lock, TO_BE,job->startline);
			    if (twrite && fwrite(job->writeindex,twrite,1,job->fo) != 1) {
				fprintf(stderr,"Write error. Disk full?\n");
				perror(job->fn);
				fatal_exit();
			    }
			    release(Common_lock);
			    twrite = 0;
			    newline = job->writeindex;
			}
			if ((llen+1) >= job->writesize) {
			    possess(Common_lock);
			    wait_for(Common_lock, TO_BE,job->startline);
			    if (fwrite(key,llen,1,job->fo) != 1 || fwrite("\n",1,1,job->fo) != 1) {
				fprintf(stderr,"Write error. Disk full?\n");
				perror(job->fn);
				fatal_exit();
			    }
			    release(Common_lock);
			    continue;
			}
			if (llen) memcpy(newline,key,llen);
			newline += llen;
			*newline++ = '\n';
			twrite += llen+1;
		    }
		    possess(Common_lock);
		    wait_for(Common_lock, TO_BE,job->startline);
		    if (twrite && fwrite(job->writeindex,twrite,1,job->fo) != 1) {
			fprintf(stderr,"Write error. Disk full?\n");
			perror(job->fn);
			fatal_exit();
		    }
		} else {
		    for (index=job->start;index < job->end; index++) {
			RC = (uint64_t)Sortlist[index];
			if (!(RC & 0x8000000000000000L)) break;
		    }
		    thisnum = (((uint64_t)Sortlist[index]) & 0x7fffffffffffffffL);
		    newline = (char *)thisnum;
		    for (; index < job->end; index++) {
			RC = (uint64_t)Sortlist[index];
			if (!(RC & 0x8000000000000000L)) {
			    unique++;
			    key= (char*)RC;
			    eol = findeol(key,thisend-RC);
			    if (!eol) eol = (char *)thisend;
			    if (eol > key && eol[-1] == '\r') eol--;
			    llen = eol-key;
			    if (llen && key != newline) memcpy(newline,key,llen);
			    newline[llen] = '\n'; newline += llen + 1;
			}
		    }
		    possess(Common_lock);
		    key = (char *)thisnum;
		    wait_for(Common_lock, TO_BE, job->startline);
		    if ((newline-key) && fwrite(key,newline-key,1,job->fo) != 1) {
			fprintf(stderr,"Write error. Disk full?\n");
			perror(job->fn);
			fatal_exit();
		    }
		}
		fflush(job->fo);
		Write_global += unique;
		twist(Common_lock,BY, +1);
		break;


	    case JOB_FANAL:
		key = Sortlist[job->start];
		unique = 1; rem = 0;
		thisnum = job->start;
		j = 1;
		for (index=job->start+1; index < job->end; index++) {
		    if (mystrcmp(key,Sortlist[index]) == 0) {
			j++;
			rem++;
			MarkDeleted(index);
		    } else {
			unique++;
			Freq[thisnum].key = key;
			Freq[thisnum].count = j;
			eol = findeol(key,Fileend - key);
			if (!eol) eol = Fileend;
			if (eol > key && eol[-1] == '\r') eol--;
			llen = eol - key;
			Freq[thisnum++].len = llen;
			if (Histogram) __sync_fetch_and_add(&Histogram[llen],1);
			key = Sortlist[index];
			j = 1;
		    }
		}
		// flush final accumulated record
		Freq[thisnum].key = key;
		Freq[thisnum].count = j;
		eol = findeol(key,Fileend - key);
		if (!eol) eol = Fileend;
		if (eol > key && eol[-1] == '\r') eol--;
		llen = eol - key;
		Freq[thisnum].len = llen;
		if (Histogram) __sync_fetch_and_add(&Histogram[llen],1);
		__sync_add_and_fetch(&Currem_global,rem);
		__sync_add_and_fetch(&Unique_global,unique);
		break;


	    default:
	        fprintf(stderr,"Unknown job function: %d\n",job->func);
		fatal_exit();
	}
	job->func = 0;
	possess(FreeWaiting);
	*FreeTail = job;
	FreeTail = &(job->next);
	twist(FreeWaiting, BY, +1);
    }
}

/*
 * filljob is used to supply data to the JOB_COUNT operation of the procjob.
 *
 * It is run as a separate thread in order to make the mainline code as
 * simple as possible - this just fills the WorkWaiting list with
 * data blocks for the JOB_COUNT function, and when it is out of data,
 * waits for the queue to drain and exits.
 */
MDXALIGN void filljob(void *dummy) {
    struct JOB *job;
    uint64_t work,filesize;
    uint64_t index;
    char *eol, *thisline;
    int issorted;


    IsSorted = issorted = 1;
    filesize = Filesize;
    work = 0;
    while (work < filesize) {
	possess(FreeWaiting);
	wait_for(FreeWaiting, NOT_TO_BE,0);
	job = FreeHead;
	FreeHead = job->next;
	if (FreeHead == NULL) FreeTail = &FreeHead;
	twist(FreeWaiting, BY, -1);
	job->next = NULL;
	job->func = JOB_COUNT;
	job->start = work;
	job->end = work + WorkUnitLine;
	if (job->end >= filesize) {
	    job->end = filesize;
	} else {
	    eol = findeol(&Fileinmem[job->end],filesize-job->end);
	    if (!eol || eol > &Fileinmem[filesize]) {
		job->end = filesize;
	    } else {
		if (issorted) {
		    for (index=job->end-1; index > job->start; index--) {
			if (Fileinmem[index] == '\n') {
			    index++;
			    break;
			}
		    }
		    if (mystrcmp(&Fileinmem[index],eol+1) > 0) {
			issorted = 0;
			while (issorted != IsSorted)
			    __sync_val_compare_and_swap(&IsSorted,IsSorted,issorted);
		    }
		}
		job->end = (eol-Fileinmem) + 1;
	    }
	}
	work = job->end;
	if (Workthread < Maxt) {
	    launch(procjob,NULL);
	    Workthread++;
	}
	possess(WorkWaiting);
	*WorkTail = job;
	WorkTail = &(job->next);
	twist(WorkWaiting,BY,+1);
    }
    possess(FreeWaiting);
    wait_for(FreeWaiting, TO_BE, Maxt);
    release(FreeWaiting);
    possess(Common_lock);
    twist(Common_lock,TO,+1);
    return;
}


/*
 * cacheline is called from main, and reads the input file into buffers
 * By double-buffering, and using locks to keep track of the buffer
 * usage, it is able to keep the input data busy.  It breaks each
 * buffer into "lines", by looking for the eol (\n).  If there is a
 * Windows-style eol (\r\n), this is changed to \n\n, and the length
 * reduced by one.
 *
 * While the input file lines are truly "any length", the remove file
 * lines are limited to a bit less than half the buffer size in length.
 * So, if the buffers are 50 megabytes, then the maximum line length permitted
 * is around 25 megabytes.
 *
 * In practice, I doubt this will affect anyone, but it is something to
 * be aware of
 */
unsigned int cacheline(CRD *fi,char **mybuf,struct LineInfo **myindex) {
    char *curpos,*readbuf, *f;
    static unsigned int nextline;
    unsigned int dest, curline,len, Linecount, rlen;
    struct LineInfo *readindex;
    int cacheindex;
    static char *Lastleft;
    static int Lastcnt;
    int curcnt, curindex, doneline, x;

    cacheindex = Cacheindex;
    curpos = Readbuf;
    readindex = Readindex;
    if (cacheindex) {
        possess(ReadBuf1);
	wait_for(ReadBuf1, TO_BE,0);
	release(ReadBuf1);
	curpos += MAXCHUNK/2;
	readindex += RINDEXSIZE;
    } else {
        possess(ReadBuf0);
	wait_for(ReadBuf0, TO_BE,0);
	release(ReadBuf0);
    }
    readbuf = curpos;
    curcnt = 0;
    Linecount = 0;
    *mybuf = readbuf;
    *myindex = readindex;
    if (Lastcnt) {
        memmove(curpos,Lastleft,Lastcnt);
	curcnt = Lastcnt;
	curpos += Lastcnt;
	Lastcnt = 0;
	Lastleft = NULL;
    }
    curindex = 0;
    x = 0;
    while (!crd_eof(fi)) {
	x = crd_read(fi,curpos,(MAXCHUNK/2)-curcnt-1);
	if (x >0) {
	    f = findeol(curpos,x-1);
	    if (f) break;
	} else
	   x = 0;
    }
    curpos = readbuf;
    curcnt += x;

    while (curindex < curcnt) {
	readindex[Linecount].offset = curindex;
	len = 0;
	doneline = 0;
	f = findeol(&curpos[curindex],curcnt-curindex-1);
	if (f) {
	    doneline = 1;
	    rlen = len = f - &curpos[curindex];
	    if (len > 0 && f[-1] == '\r') {
	        f[-1] = '\n';
		rlen--;
	    }
	    if (rlen < 0) rlen = 0;
	    readindex[Linecount].len = rlen;
	    curpos[curindex+rlen] = '\n';
	    curindex += len + 1;
	} else {
	    if (crd_eof(fi)) {
	        curpos[curcnt] = '\n';
		rlen = len = (curcnt - curindex);
		if (rlen < 0) rlen = 0;
		if (rlen > 0 && curpos[curindex+rlen-1] == '\n') rlen--;
		if (rlen > 0 && curpos[curindex+rlen-1] == '\r') rlen--;
		if (rlen < 0) rlen = 0;
		readindex[Linecount].len = rlen;
		if (rlen < MAXLINE) {Linecount++; doneline = 1;}
		break;
	    }
	    Lastleft = &curpos[curindex];
	    Lastcnt = curcnt - curindex;
	    if (Lastcnt >= MAXLINE) {
		Lastcnt = 0;
	    }
	    break;
	}
	if (len >= MAXLINE) continue;
	if (doneline) {
	    if (++Linecount >= RINDEXSIZE) {
	        if (curindex < curcnt) {
		    Lastleft = &curpos[curindex];
		    Lastcnt = curcnt - curindex;
		}
		break;
	    }
	}
    }
    Cacheindex ^= 1;
    return(Linecount);
}


/*
 * Atomically match one remove-file line against the input index.  Several
 * remove files can contain the same line, so the deleted bit must be claimed
 * with an atomic fetch-and-or before the match is counted.
 */
static uint64_t remove_match_line(char *key, int ch) {
    struct Linelist *cur;
    char **sorted;
    uint64_t crc, index, RC, rem = 0;

    if (ProcMode == 0) {
	crc = hash_line_strip_cr(key,ch);
	index = HashMask ? (crc & HashMask) : (crc % HashPrime);
	for (cur = HashLine[index]; cur; cur = cur->next) {
	    uint64_t thisnum = cur - Linel;
	    if ((((uint64_t)Sortlist[thisnum]) &
		    UINT64_C(0x8000000000000000)) == 0 &&
		    comp2(key,&Sortlist[thisnum]) == 0) {
		RC = MarkDeleted(thisnum);
		if ((RC & UINT64_C(0x8000000000000000)) == 0) {
		    if (DoCommon)
			Commonset(RC-(uint64_t)Fileinmem);
		    rem++;
		}
	    }
	}
	return rem;
    }

    sorted = bsearch(key,Sortlist,Line_global,sizeof(char **),comp2);
    if (sorted) {
	index = sorted - Sortlist;
	for (;;) {
	    if (comp2(key,&Sortlist[index]) != 0)
		break;
	    RC = MarkDeleted(index);
	    if ((RC & UINT64_C(0x8000000000000000)) == 0) {
		if (DoCommon)
		    Commonset(RC-(uint64_t)Fileinmem);
		rem++;
	    }
	    if (index == 0)
		break;
	    index--;
	}
	for (index = (sorted - Sortlist) + 1; index < Line_global; index++) {
	    if (comp2(key,&Sortlist[index]) != 0)
		break;
	    RC = MarkDeleted(index);
	    if ((RC & UINT64_C(0x8000000000000000)) == 0) {
		if (DoCommon)
		    Commonset(RC-(uint64_t)Fileinmem);
		rem++;
	    }
	}
    }
    return rem;
}


static int queue_remove_buffer(struct RemoveFileTask *task,
	char *buffer, size_t size) {
    struct JOB *job;

    possess(FreeWaiting);
    wait_for(FreeWaiting,NOT_TO_BE,0);
    job = FreeHead;
    FreeHead = job->next;
    if (FreeHead == NULL)
	FreeTail = &FreeHead;
    twist(FreeWaiting,BY,-1);
    job->next = NULL;
    job->func = JOB_REMOVE_BUFFER;
    job->start = 0;
    job->end = size;
    job->readbuf = buffer;
    job->remove_task = task;
    possess(WorkWaiting);
    *WorkTail = job;
    WorkTail = &(job->next);
    twist(WorkWaiting,BY,+1);
    return 0;
}


/* Stream one remove file and feed complete-line blocks to the CPU workers. */
static void remove_file_worker(void *payload) {
    struct RemoveFileTask *task = payload;
    CRD *fi;
    char *pending = NULL;
    size_t pending_len = 0, pending_capacity = REMOVE_READ_CHUNK+1;
    int discard_line = 0, read_count = 0;

    if (strcmp(task->filename,"stdin") == 0) {
	fi = crd_dopen(dup(0));
#ifdef _WIN32
	setmode(0,O_BINARY);
#endif
    } else
	fi = crd_open(task->filename);
    if (!fi) {
	task->status = REMOVE_FILE_OPEN_ERROR;
	task->error_code = errno;
	return;
    }

    pending = malloc(pending_capacity);
    if (!pending) {
	task->status = REMOVE_FILE_READ_ERROR;
	task->error_code = ENOMEM;
	snprintf(task->error_text,sizeof(task->error_text),
	    "not enough memory for remove-file read buffer");
	crd_close(fi);
	return;
    }

    while (__sync_fetch_and_add(&RemoveMatched_global,0) < Unique_global) {
	char *first_eol, *last_eol;
	size_t tail_len, needed;

	needed = pending_len + REMOVE_READ_CHUNK + 1;
	if (needed > pending_capacity) {
	    char *larger;
	    size_t new_capacity = pending_capacity;
	    while (new_capacity < needed)
		new_capacity += new_capacity >> 1;
	    larger = realloc(pending,new_capacity);
	    if (!larger) {
		task->status = REMOVE_FILE_READ_ERROR;
		task->error_code = ENOMEM;
		snprintf(task->error_text,sizeof(task->error_text),
		    "not enough memory for a long remove-file line");
		goto done;
	    }
	    pending = larger;
	    pending_capacity = new_capacity;
	}

	read_count = crd_read(fi,pending+pending_len,REMOVE_READ_CHUNK);
	if (read_count <= 0)
	    break;
	pending_len += (size_t)read_count;

	if (discard_line) {
	    first_eol = memchr(pending,'\n',pending_len);
	    if (!first_eol) {
		pending_len = 0;
		continue;
	    }
	    tail_len = pending_len-(size_t)(first_eol+1-pending);
	    memmove(pending,first_eol+1,tail_len);
	    pending_len = tail_len;
	    discard_line = 0;
	}

	last_eol = NULL;
	if (pending_len) {
	    char *scan = pending+pending_len;
	    while (scan > pending) {
		if (*--scan == '\n') {
		    last_eol = scan;
		    break;
		}
	    }
	}
	if (last_eol) {
	    size_t complete_len = (size_t)(last_eol+1-pending);
	    char *next_buffer;
	    size_t next_capacity;

	    tail_len = pending_len-complete_len;
	    next_capacity = tail_len + REMOVE_READ_CHUNK + 1;
	    if (next_capacity < REMOVE_READ_CHUNK+1)
		next_capacity = REMOVE_READ_CHUNK+1;
	    next_buffer = malloc(next_capacity);
	    if (!next_buffer) {
		task->status = REMOVE_FILE_READ_ERROR;
		task->error_code = ENOMEM;
		snprintf(task->error_text,sizeof(task->error_text),
		    "not enough memory for remove-file read buffer");
		goto done;
	    }
	    if (tail_len)
		memcpy(next_buffer,pending+complete_len,tail_len);
	    queue_remove_buffer(task,pending,complete_len);
	    pending = next_buffer;
	    pending_len = tail_len;
	    pending_capacity = next_capacity;
	} else if (pending_len >= MAXLINE) {
	    /* Preserve the historical maximum remove-line size. */
	    pending_len = 0;
	    discard_line = 1;
	}
    }

    if (!discard_line && pending_len &&
	    __sync_fetch_and_add(&RemoveMatched_global,0) < Unique_global) {
	pending[pending_len++] = '\n';
	queue_remove_buffer(task,pending,pending_len);
	pending = NULL;
    }

done:
    free(pending);
    crd_close(fi);
}



/*
 * heapcmp is used to compare two values on the "remove list" heap
 * It puts the lowest value on the top, and sorts files which are
 * at eof to the bottom of the heap
 */
int heapcmp(const void *a, const void *b) {
    struct InHeap *a1 = (struct InHeap *)a;
    struct InHeap *b1 = (struct InHeap *)b;
    if (a1->In->eof || b1->In->eof) {
	if (a1->In->eof && b1->In->eof)
	    return (0);
        if (a1->In->eof) return(1);
	return(-1);
    }
    if (a1->In->curlen == 0 || b1->In->curlen == 0) {
	if (a1->In->curlen < b1->In->curlen) return(1);
	if (a1->In->curlen > b1->In->curlen) return(-1);
	return(0);
    }
    return(mystrcmp(a1->In->curline,b1->In->curline));
}

/*
 * A classic, but still effective.
 * reheap takes an array arranged as a heap, and ensures that the lowest
 * value is always at position 0 in the array.  This permits high
 * performance for the rli2 function, regardless of how many files contain the
 * sorted remove data.  As items are removed from the top of the heap (using
 * getnextline, a single call to reheap will ensure that the "next" higher
 * value is present on the top of the heap.
 */
void reheap(struct InHeap *InH, int cnt)
{
    struct InHeap tmp;
    int child, parent;

    parent = 0;
    while ((child = (parent*2)+1) < cnt) {
        if ((child+1) < cnt && heapcmp(&InH[child],&InH[child+1]) >0)
            child++;
        if (heapcmp(&InH[child],&InH[parent]) < 0) {
            tmp = InH[child];InH[child]=InH[parent];InH[parent]=tmp;
            parent = child;
        } else break;
    }
}

/*
 * getnextline processes an Infiles structure pointer, by
 * 1. getting the next '\n' terminated line from the buffer
 * 2. if there is not enough data in the buffer, moving the
 *    last line, and what is available of the current line, to
 *    the top of the buffer, adjusting counts, and reading the
 *    opened file to fill the buffer.
 * 3. Removing any '\r' immediately proceeding the '\n', and adjusting
 *    the line length.  Note that the length it returns includes the
 *    '\n', so the minimum line length is 1, not 0.  A 0 line
 *    length means that there is no more data, and should also have
 *    the eof flag set.  This is redundant (setting the flag and returning
 *    0 length line), and you should probably just drop the eof flag.
 * 4. If Dedupe is set, this also skips (and counts) duplicate lines.
 * 5. This also checks file order.  If lines are not in lexically sorted
 *    order, then the program will abend, and display the out-of-order
 *    lines and line numbers.
 * 6. If a line appears which is > half the buffer size (more or less),
 *    then the program abends, and the user is encouraged to use a larger
 *    buffer.
 */
void getnextline(struct Infiles *infile) {
    char *lastline,*eol;
    int lastlen, offset, len, res;
    do {
	if (infile->curpos >= infile->end && infile->eof) {
	    infile->curlen = 0;
	    return;
	}
	lastline = infile->curline;
	lastlen = infile->curlen;
	infile->curline = &infile->Buffer[infile->curpos];
	eol = findeol(infile->curline,infile->end - infile->curpos);
	if (!eol) { /* Can't find eol? */
	    offset = lastline - infile->Buffer;
	    len = &infile->Buffer[infile->end]-lastline;
	    memmove(infile->Buffer,lastline,len);
	    lastline -= offset;
	    infile->curline -= offset;
	    infile->curpos -= offset;
	    infile->end -= offset;
	    len = crd_read(infile->fi,&infile->Buffer[infile->end],infile->size-infile->end);
	    infile->end += len;
	    infile->Buffer[infile->end] = '\n';
	    if (len == 0)
		infile->eof = crd_eof(infile->fi);
	    eol = findeol(infile->curline,infile->end - infile->curpos);
	    if (!eol) {
		if (infile->end >= infile->curpos)
		    eol = &infile->Buffer[infile->end];
		else
		    eol = infile->curline;
	    }
	}
	infile->curlen = eol - infile->curline +1;
	if (infile->curpos >= infile->end) {
	    infile->curlen = 0;
	    infile->eof = crd_eof(infile->fi);
	    return;
	}
	infile->line++;
	infile->curpos +=  infile->curlen;
	if (eol > infile->curline && eol[-1] == '\r') {
	    eol[-1] = '\n'; infile->curlen--;
	}
	if (infile->curlen == 0)
	    infile->eof = crd_eof(infile->fi);
	else {
	    if (infile->curlen > ((infile->size/2)-5)) {
		fprintf(stderr,"Line %"PRIu64" in \"%s\" is too long at %"PRIu64"\n",infile->line,infile->fn,infile->curlen);
		fprintf(stderr,"Increase the memory available using -M\n");
		fprintf(stderr,"Memory is set to %"PRIu64", so try -M %"PRIu64"\n",MaxMem, 2*MaxMem);
		fatal_exit();
	    }
	    res = mylstrcmp(lastline,infile->curline);
	    if (res > 0) {
		fprintf(stderr,"File \"%s\" is not in sorted order at line %"PRIu64"\n",infile->fn,infile->line);
		fprintf(stderr,"Line %"PRIu64": ",infile->line-1);prstr(lastline,lastlen);
		fprintf(stderr,"Line %"PRIu64": ",infile->line);prstr(infile->curline,infile->curlen);
		fatal_exit();
	    }
	    if (res ==0) {
		infile->dup++;
		Write_dupe(infile->curline, infile->curlen);
	    } else
		infile->unique++;
	    if (Dedupe == 0 || res != 0) return;
	}
    } while (1);
}

/*
 * rliwrite will write a buffer to the cache in the supplied Infiles.
 * If the cache is full, the data is flushed to the already-open file
 * attached. You can flush the last cache by using a NULL buffer
 * pointer.
 */
void rliwrite(struct Infiles *outfile,char *buf, size_t len) {
    if (len > outfile->size) {
        fprintf(stderr,"You tried to write %"PRIu64" bytes, but the buffer size is %"PRIu64"\n",(uint64_t)len,(uint64_t)outfile->size);
	fprintf(stderr,"Use -M option to make the buffers bigger\n");
	fatal_exit();
    }
    if (outfile->curpos+len > outfile->size || buf == NULL) {
	if (outfile->curpos && fwrite(outfile->Buffer,outfile->curpos,1,outfile->fo) != 1) {
	    fprintf(stderr,"Write error. Disk full?\n");
	    perror(outfile->fn);
	    fatal_exit();
	}
	outfile->curpos = 0;
    }
    if (buf == NULL) return;
    memcpy(&outfile->Buffer[outfile->curpos],buf,len);
    outfile->curpos += len;
}





/*
 * rli2 takes a list of filenames, in the order
 * inputfile outputfile remove [remove...]
 * It allocates space for the list of files, and divides up the total
 * -M memory available (defauts to about 50 megabytes, via MAXCHUNK)
 *  between all of the files to be used for local caches.
 *  As each file is opened, the first block of the file is read, and
 *  the first line located.  If the first line is too long (bigger than
 *  half the buffer size, more or less) and error message is displayed,
 *  and the program abends.
 *
 *  Once all of the files are opened, the "remove" files are arranged
 *  as a heap, with the smallest lexical line being on top (just qsort,
 *  as there is likely to be just a few.
 *
 *  Next, rli2 process each line from the input file, comparing it
 *  against the top of the heap.  If a match is found then the matching
 *  line is ether added to the output (if -c is in force), or discarded.
 *  The next line is then read from input.
 *
 *  If the top of the heap is smaller than the current input line,
 *  then the next line is read from that remove file, and the heap
 *  adjusted.  This automatically merge-sorts the list of remove files.
 *
 *  If the top of the heap is bigger than the current input line, then the
 *  current line is either written to the output, or discarded, depending
 *  on the -c flag.  This quickly spins through the input until we get
 *  to the next matching "remove" line.
 *
 *  getnextline checks the input order of all of the files, and if any
 *  are out of sort, so this mainline code can happily assume that
 *  all files are perfectly sorted and ready to use.
 *
 *  Once all of the files are read, any last data is flushed, and
 *  all the files are closed.
 *  Allocated memory is not freed, since the next step is to exit
 */
void rli2(int argc, char **argv) {
    struct timespec starttime,curtime;
    double wtime;
    int x, res;
    int64_t lsize, llen, Write, rem;
    char *eol,*linein;
    uint64_t memsize;
    struct InHeap *heap;
    struct Infiles nullfile;
    int heapcnt = argc-2;


    current_utc_time(&starttime);

    lsize = MaxMem / argc;
    Infile = calloc(sizeof(struct Infiles),argc);
    heap = calloc(sizeof(struct InHeap),heapcnt+1);
    if (!Infile || !heap) {
	fprintf(stderr,"Out of memory initializing structures\n");
	fatal_exit();
    }
    if (heapcnt == 0) {
       nullfile.fi =NULL;
       nullfile.fn ="null";
       nullfile.line = 0;
       nullfile.Buffer = "\n";
       nullfile.size=nullfile.curpos=nullfile.end=0;
       nullfile.unique=nullfile.dup = 0;
       nullfile.eof =1;
       nullfile.curline=nullfile.Buffer;
       nullfile.curlen = 0;
       heap[0].In = &nullfile;
    }
    memsize = argc*sizeof(struct Infiles) + heapcnt*sizeof(struct InHeap);
    for (x=0; x < argc; x++) {
	Infile[x].size = lsize;
	Infile[x].Buffer = calloc(lsize+16,1);
	memsize += lsize+16;
	if (!Infile[x].Buffer) {
	    fprintf(stderr,"Could not allocate %"PRIu64" bytes for I/O buffer\n",(uint64_t)lsize);
	    fatal_exit();
	}
	Infile[x].fn = argv[x];
	if (x == 1) {
	    /* Output file — plain FILE*, no compression */
	    if (strcmp(argv[x],"stdout") == 0)
		Infile[x].fo = stdout;
	    else
		Infile[x].fo = fopen(argv[x],"wb");
	    Infile[x].fi = NULL;
	} else {
	    /* Remove files — gzFile, transparent gz/plain */
	    if (strcmp(argv[x],"stdin") == 0)
		Infile[x].fi = crd_dopen(dup(0));
	    else
		Infile[x].fi = crd_open(argv[x]);
	    Infile[x].fo = NULL;
	}
	if ((x == 1 && Infile[x].fo == NULL) || (x != 1 && Infile[x].fi == NULL)) {
	    fprintf(stderr,"Can't open \"%s\"\n",argv[x]);
	    perror(argv[x]);
	    fatal_exit();
	}
	if (x != 1) {
	    Infile[x].end = crd_read(Infile[x].fi,Infile[x].Buffer,lsize);
	    if (Infile[x].end < 0) Infile[x].end = 0;
	    Infile[x].Buffer[Infile[x].end] = '\n';
	    if (Infile[x].end == 0) Infile[x].eof = crd_eof(Infile[x].fi);
	    Infile[x].curline = Infile[x].Buffer;
	    eol = findeol(Infile[x].Buffer,Infile[x].end);
	    if (!eol) eol = &Infile[x].Buffer[Infile[x].end];
	    Infile[x].curlen = eol - Infile[x].curline + 1;
	    Infile[x].curpos = Infile[x].curlen;
	    if (eol > Infile[x].curline && eol[-1] == '\r') {
		eol[-1] = '\n'; Infile[x].curlen--;
	    }
	    if (x > 1 && strcmp(argv[0],argv[x]) == 0) {
	        fprintf(stderr,"Skipping \"%s\" because it is the same as the input file\n",argv[x]);
		Infile[x].eof = 1;
	    }
	    if (Infile[x].curlen == 0)
		Infile[x].eof = 1;
	    Infile[x].unique = Infile[x].line = 1;
	    if (Infile[x].curlen > ((Infile[x].size/2)-5)) {
		fprintf(stderr,"Line %"PRIu64" in \"%s\" is too long at %"PRIu64"\n",Infile[x].line,Infile[x].fn,Infile[x].curlen);
		fprintf(stderr,"Increase the memory available using -M\n");
		fprintf(stderr,"Memory is set to %"PRIu64", so try -M %"PRIu64"\n",MaxMem, 2*MaxMem);
		fatal_exit();
	    }
	}
	if (x>1) {
	    heap[x-2].In = &Infile[x];
	}
    }


    qsort(heap,heapcnt,sizeof(struct InHeap),heapcmp);

    for (x=0 ; x < 4; x++) {
       if (memsize < Memscale[x].size) break;
    }

    current_utc_time(&curtime);
    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
    fprintf(stderr,"Estimated memory required: %s (%.02f%s)\nAllocated in %.4f seconds\n",
	 commify(memsize),(double)memsize/Memscale[x].scale,
	 Memscale[x].name,wtime);
    fprintf(stderr,"Start processing input \"%s\"\n",Infile[0].fn);
    current_utc_time(&starttime);

    Write = rem = 0;
    while (Infile[0].curlen && Infile[0].eof == 0) {
	if (heap[0].In->curlen && heap[0].In->eof == 0) {
	    res = mylstrcmp(Infile[0].curline,heap[0].In->curline);
	    if (res == 0) {
		if (DoCommon) {
		    rliwrite(&Infile[1],Infile[0].curline,Infile[0].curlen);
		    rem++;Write++;
		} else {
		    rem++;
		}
		getnextline(&Infile[0]);
		continue;
	    }
	    if (res < 0) {
		if (DoCommon == 0) {
		    rliwrite(&Infile[1],Infile[0].curline,Infile[0].curlen);
		    Write++;
		}
		getnextline(&Infile[0]);
		continue;
	    }
	    if (res > 0) {
		getnextline(heap[0].In);
		if (heap[0].In->eof) {
		    current_utc_time(&curtime);
		    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
		    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
		    fprintf(stderr,
			    "%s file \"%s\" complete. %"PRIu64" unique (%"PRIu64" dup lines, %.4f seconds elapsed\n",(DoCommon)?"Common":"Remove",heap[0].In->fn,(uint64_t)heap[0].In->unique,(uint64_t)heap[0].In->dup,wtime);
		}
		reheap(heap,heapcnt);
	    }
	} else {
	    if (DoCommon == 0) {
		rliwrite(&Infile[1],Infile[0].curline,Infile[0].curlen);
		Write++;
	    }
	    getnextline(&Infile[0]);
	    continue;
	}
    }
    rliwrite(&Infile[1],NULL,0);
    current_utc_time(&curtime);
    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
    fprintf(stderr,"Input file \"%s\" complete. %"PRIu64" unique (%"PRIu64" dup lines) read. %.4f seconds elapsed\n",Infile[0].fn,(uint64_t)Infile[0].unique,(uint64_t)Infile[0].dup,wtime);
    fprintf(stderr,"%s total lines written, %"PRIu64" lines %s\n",commify(Write),rem,(DoCommon)?"in common":"removed");
    for (x=0; x < argc; x++) {
	if (x == 1 && Infile[x].fo) fclose(Infile[x].fo);
	else if (Infile[x].fi) crd_close(Infile[x].fi);
    }

}

int histcomp(const void *a, const void *b) {
    struct lhist {
	uint64_t len,count;
    } *a1, *b1;
    a1 = (struct lhist *)a;
    b1 = (struct lhist *)b;
    if (a1->count < b1->count) return (1);
    if (a1->count > b1->count) return(-1);
    if (a1->len < b1->len) return (-1);
    if (a1->len > b1->len) return (1);
    return (0);
}
void writeanal(FILE *fo, char *fn, char *qopts, uint64_t Line)
{
    char *t,c, *lopts, *l;
    int ccol, lcol, wcol, dohist = 0, anyvalid = 0;
    uint64_t x, y, totcount, totcumu;
    double curperc, cumuperc;
    struct lhist {
	uint64_t len, count;
    } *lhist = NULL;

    lopts = strdup(qopts);
    if (!lopts) {
	fprintf(stderr,"Fatal memory allocation error\n");
	fatal_exit();
    }
    l = lopts;

    ccol = 8; lcol = 8; wcol = 8;
    for (t=qopts; (c = *t); t++) {
	switch(c) {
	    case 'h':
		dohist = 1;
		break;
	    case 'a':
		fprintf(fo,"Count\tLength\tLine");
		dohist = 1;
		anyvalid = 1;
		*l++ = c;
		break;
	    case 'c':
		if (t[1] == '-' || isdigit(t[1]))
		    ccol = atoi(&t[1]);
		fprintf(fo,"Count\t");
		anyvalid = 1;
		*l++ = c;
		break;
	    case 'l':
		if (t[1] == '-' || isdigit(t[1]))
		    lcol = atoi(&t[1]);
		fprintf(fo,"Length\t");
		anyvalid = 1;
		*l++ = c;
		break;
	    case 'w':
		if (t[1] == '-' || isdigit(t[1]))
		    wcol = atoi(&t[1]);
		fprintf(fo,"Line\t");
		anyvalid = 1;
		*l++ = c;
		break;
	    case 's':
		fprintf(fo,"Percent\tCumul\t");
		*l++ = c;
	    	break;
	    default:
		break;
	}
    }
    if (anyvalid) {fputc('\n',fo);Write_global++;}
    *l = 0;
    totcumu = 0;
    curperc = cumuperc = 0.0;
    for (x=0; anyvalid && x < Line; x++) {
	if (Freq[x].key == NULL) continue;
	for (l=lopts; (c = *l); l++) {
	    switch(c) {
		case 'a':
		    fprintf(fo,"%u\t%u\t",Freq[x].count,Freq[x].len);
		    fwrite(Freq[x].key,Freq[x].len,1,fo);
		    break;
		case 'c':
		    fprintf(fo,"%u\t",Freq[x].count);
		    break;
		case 'l':
		    fprintf(fo,"%u\t",Freq[x].len);
		    break;
		case 's':
		    if (Line) {
			totcumu += Freq[x].count;
			curperc = ((double)Freq[x].count * 100.0)/(double)Line;
			cumuperc = ((double)totcumu* 100.0)/(double)Line;
		    }
		    fprintf(fo,"%.2f%%\t%.2f%%\t",curperc,cumuperc);
		    break;
		case 'w':
		    fwrite(Freq[x].key,Freq[x].len,1,fo);
		    fputc('\t',fo);
		    break;
	    }
	}
	if (anyvalid) {fputc('\n',fo);Write_global++; }
	if (ferror(fo)) {
	    fprintf(stderr,"Write error on \"%s\". Disk full?\n",fn);
	    perror(fn);
	    fatal_exit();
	}
    }

    if (dohist && Histogram) {
	if (anyvalid) {
	    fputc('\n',fo); fputc('\n',fo); fputc('\n',fo); fputc('\n',fo);
	    Write_global += 4;
	}
	for (x=0, y = 0; x <= Maxlen_global; x++)
	    if (Histogram[x]) y++;
	lhist = calloc(y+4,sizeof(struct lhist));
	if (!lhist) {
	    fprintf(stderr,"Histogram memory allocation failed for %"PRIu64" entries\n",y);
	    fatal_exit();
	}
	totcount = 0;
	for (y=x=0; x <=Maxlen_global; x++) {
	    if (Histogram[x]) {
		lhist[y].count = Histogram[x];
		totcount += Histogram[x];
		lhist[y++].len = x;
	    }
	}
	qsort(lhist,y,sizeof(struct lhist),histcomp);
	fprintf(fo,"\t\tHistogram of lengths\n");
	fprintf(fo,"Count     Length    Percent Cumulative\n");
	Write_global += 2;
	totcumu = 0;
        curperc = cumuperc = 0.0;
	for (x=0; x<y; x++) {
	    if (totcount) {
		totcumu += lhist[x].count;
		curperc = ((double)lhist[x].count * 100.0)/(double)totcount;
		cumuperc = ((double)totcumu * 100.0)/(double)totcount;
	    }
	    fprintf(fo,"%-9"PRIu64" %6"PRIu64"    %6.2f%%    %6.2f%%\n",lhist[x].count,lhist[x].len,curperc,cumuperc);
	}
	Write_global += x;
	if (ferror(fo)) {
	    fprintf(stderr,"Write error on \"%s\". Disk full?\n",fn);
	    perror(fn);
	    fatal_exit();
	}
    }
}




  


/* The mainline code.  Yeah, it's ugly, dresses poorly, and smells funny.
 *
 * But it's pretty fast.
 */

#include "rling_many.h"
#include "rling_many_disk.h"

/* Mirrors the in-memory estimate printed after counting lines. */
static uint64_t many_memory_need(uint64_t bytes, uint64_t lines, int mode) {
    uint64_t need = MAXCHUNK + MAXLINEPERCHUNK*2*sizeof(struct LineInfo) + 48 +
		    bytes + lines * sizeof(char **);
    if (mode == 0) {
	uint64_t hash = 1024;
	while (hash < lines && hash <= (UINT64_MAX >> 1))
	    hash <<= 1;
	need += hash * sizeof(struct Linelist *) + lines * sizeof(struct Linelist) +
		((lines + 64) / 64) * sizeof(uint64_t);
    }
    return need;
}

int main(int argc, char **argv) {
    struct timespec starttime,curtime;
    double wtime;
    int64_t llen;
    uint64_t Line, Estline,  RC, Totrem;
    uint64_t work,curpos, thisnum, Currem, mask;
    struct Linelist *cur, *next;
    int ch,  x, y, progress, Hidebit, last, DoDebug, forkelem;
    int ErrCheck;
    int curline, numline, Linecount, dbindex;
    char *readbuf;
    struct LineInfo *readindex;
    CRD *fin, *fi;
    FILE *fo, *vmfile;
    uint64_t crc, memsize, memscale, filecapacity, input_map_size=0;
    uint64_t filesize;
    int readsize, input_mapping_active=0;
    uint64_t HashOpt=0;
    struct JOB *job;
    struct WorkUnit *wu, *wulast;
    struct stat sb1;
    char *linein, *newline, **sorted, *thisline, *eol;
    char DBNAME[MDXMAXPATHLEN*2],DBOUT[MDXMAXPATHLEN*2];
    char *qopts;
    int ManyMode = 0, MaxMemSet = 0;
    uint64_t ManyMemCap = 0, ManyEstimate = 0;
    struct ManyFiles many = {0};
    char *many_args[] = {"many-to-many inputs","matched files"};
#ifndef _AIX
    struct option longopt[] = {
	{"remove-jobs",required_argument,NULL,'j'},
	{"file-jobs",required_argument,NULL,'j'},
	{"version",no_argument,NULL,'V'},
	{"many-to-many",no_argument,NULL,'m'},
	{"ext",required_argument,NULL,'e'},
	{"write-through",no_argument,NULL,256},
	{"stage-all",no_argument,NULL,257},
	{NULL,0,NULL,0}
    };
#endif
    struct stat statb;

#ifdef _WIN32
    /* The embedded manifest makes the process code page UTF-8; match the console. */
    if (GetACP() == CP_UTF8)
	SetConsoleOutputCP(CP_UTF8);
#endif
    qopts = NULL;
    MaxMem = MAXCHUNK;
    Dupe_fo = NULL;
    strcpy(TempPath,".");
    ErrCheck = 1;
    Dedupe = 1;
    DoDebug = 0;
    SortOut = 0;
    SortLen = 0;
    LenMatch = 0;
    Maxdepth_global = 0;
    Workthread = 0;
    last = 99;
    mask = 0xffff;

    ProcMode = Hidebit =  DoCommon = 0;
    Maxt = get_nprocs();
    current_utc_time(&starttime);
    current_utc_time(&inittime);
#ifdef _AIX
    while ((ch = getopt(argc, argv, "?2hbsfLicdnvVme:j:q:t:p:l:D:T:M:")) != -1) {
#else
    while ((ch = getopt_long(argc, argv, "?2hbsfLicdnvVme:j:q:t:p:l:D:T:M:",longopt,NULL)) != -1) {
#endif
	switch(ch) {
	    case '?':
	    case 'h':
errexit:
		fprintf(stderr,"rling version: %s (upstream %s)\n\n",
		    RLING_VERSION,RLING_UPSTREAM_VERSION);
		fprintf(stderr,"rling - remove matching lines from a file\n");
		fprintf(stderr,"rling input output [remfil1 remfile2 ...]\n\n");
		fprintf(stderr,"rling -m pattern [pattern ...]  (deduplicate matched files in place)\n");
		fprintf(stderr,"A single operand, or two wildcard operands, also select many-to-many mode.\n");
		fprintf(stderr,"Add -f when the files do not fit in memory (disk-backed, uses -M and -T).\n\n");
		fprintf(stderr,"\t-m, --many-to-many\tKeep each line only once across all matched files\n");
		fprintf(stderr,"\t-e ext[,ext]\tMany-to-many: only process files with these extensions\n\t\t\t(repeatable, case-insensitive; implies -m), e.g. -e txt,lst\n");
		fprintf(stderr,"\t--stage-all\tMany-to-many: write every result to a temporary file\n\t\t\tand check every input before replacing any file\n\t\t\t(default: write each file directly, like rling output)\n");
		fprintf(stderr,"\t--write-through\tMany-to-many: wait until each written file is on\n\t\t\tdisk (slower; safer if power is lost)\n");
		fprintf(stderr,"\t-i\t\tIgnore any error/missing files on remove list\n");
		fprintf(stderr,"\t-d\t\tRemoves duplicate lines from input (on by default)\n");
		fprintf(stderr,"\t-D file\t\tWrite duplicates to file\n");
		fprintf(stderr,"\t\t\t(same lines every run; order varies unless -t 1)\n");
		fprintf(stderr,"\t-n\t\tDo not remove duplicate lines from input\n");
		fprintf(stderr,"\t-c\t\tOutput lines common to input and remove files\n");
		fprintf(stderr,"\t-s\t\tSort output. Default is input order.\n\t\t\tThis will make the -b and -f options substantially faster\n");
		fprintf(stderr,"\t-L\t\tOrder output by line length (bytes), shortest first\n");
		fprintf(stderr,"\t-t number\tNumber of threads to use\n");
		fprintf(stderr,"\t-j number\tFiles to handle concurrently (default: 8, max: 256):\n\t\t\tremove files, or in many-to-many mode the threads that\n\t\t\tscan folders, check, read, write and replace files\n");
		fprintf(stderr,"\t-p size\tForce size of hash table\n");
		fprintf(stderr,"\t-b\t\tUse binary search vs hash (slower, but less memory)\n");
		fprintf(stderr,"\t-2\t\tUse rli2 mode - all files must be sorted. Low mem usage.\n");
		fprintf(stderr,"\t-f\t\tUse files instead of memory (slower, but small memory);\n\t\t\twith many-to-many, the disk-backed partitioned mode\n");
		fprintf(stderr,"\t-l [len]\t\tLimit all matching to a specific length.\n");
		fprintf(stderr,"\t-M memsize\tI/O buffer memory for -2 mode;\n\t\t\tmemory limit for many-to-many (default: half of RAM;\n\t\t\tabove it, -f is used automatically)\n");
		fprintf(stderr,"\t-T path\t\tDirectory to store temp files in\n");
		fprintf(stderr,"\t-q [cahwl]\tDo frequency analysis on input\n\t\t\ta - all output, c - count, l - length, w - word,\n\t\t\ts - running statistics, h - append histogram\n");
		fprintf(stderr,"\t\t\tAdditional files will be matched against input files\n");
		fprintf(stderr,"\t-v\t\tVerbose: section timings; in many-to-many mode one\n\t\t\tline per file instead of progress bars\n");
		fprintf(stderr,"\t-h\t\tThis help\n");
		fprintf(stderr,"\t-V, --version\tDisplay this build's version\n");
		fprintf(stderr,"\n\tstdin and stdout can be used in the place of any filename\n");
		fatal_exit();
		break;

	    case 'V':
		printf("rling %s (based on upstream %s)\n",
		    RLING_VERSION,RLING_UPSTREAM_VERSION);
		return 0;

	    case 'm':
		ManyMode = 1;
		break;

	    case 'e':
		many_add_extensions(optarg);
		ManyMode = 1;
		break;

	    case 'b':
		if (ProcMode) 
		    fprintf(stderr,"Mode was %s, is now %s\n",Modes[ProcMode],Modes[1]);
	        ProcMode = 1;
		break;

	    case 's':
		SortOut = 1;
		break;

	    case 'L':
		SortLen = 1;
		break;

	    case 'f':
		if (ProcMode) 
		    fprintf(stderr,"Mode was %s, is now %s\n",Modes[ProcMode],Modes[2]);
		ProcMode = 2;
		break;

	    case '2':
		if (ProcMode) 
		    fprintf(stderr,"Mode was %s, is now %s\n",Modes[ProcMode],Modes[3]);
		ProcMode = 3;
		break;

	    case 'l':
		LenMatch = atoi(optarg);
		if (LenMatch <= 0) {
		    fprintf(stderr,"Length to match must be positive, not %d\n",LenMatch);
		    fatal_exit();
		}
		break;
	    case 'q':
		DoAnalysis = 1;
		qopts = strdup(optarg);
		y = 0;
		for (x=0; x <strlen(qopts); x++) {
		    if (strchr("cahwls",qopts[x]))
			y = 1;
		}
		if (y == 0) {
		    fprintf(stderr,"No valid -q options.  Please use \"-q a\" for all options, or select one or\nmore of cahwl\n");
		    fatal_exit();
		}
		break;

	    case 'c':
		DoCommon = 1;
		fprintf(stderr,"Will output lines common to input and remove files\n");
		break;

	    case 'd':
	        Dedupe = 1;
		break;

	    case 'i':
		ErrCheck =0;
		break;

	    case 'n':
	        Dedupe = 0;
		break;

	    case 'p':
		{
		    char *endptr;
		    errno = 0;
		    HashOpt = strtoull(optarg, &endptr, 10);
		    if (errno || optarg[0] == '-' || endptr == optarg ||
			*endptr != '\0' || HashOpt == 0) {
		    fprintf(stderr,"Hash size must be a positive integer\n");
		    fatal_exit();
		    }
		}
	        break;

	    case 'j':
		{
		    char *endptr;
		    long requested;
		    errno = 0;
		    requested = strtol(optarg,&endptr,10);
		    if (errno || endptr == optarg || *endptr != '\0' ||
			requested < 1 || requested > 256) {
			fprintf(stderr,"File-read concurrency must be between 1 and 256\n");
			fatal_exit();
		    }
		    RemoveJobs = (int)requested;
		}
		break;

	    case 'M':
	    	RC = atol(optarg);
		if (strlen(optarg)) {
		    ch = optarg[strlen(optarg)-1];
		    switch (ch) {
		        case 'k':
			case 'K':
			    RC *= 1024L;
			    break;
			case 'm':
			case 'M':
			    RC *= 1024L*1024L;
			    break;
			case 'G':
			case 'g':
			    RC *= 1024L*1024L*1024L;
			    break;
			default:
			    break;
		    }
		}
		if (RC <64*1024) {
		    fprintf(stderr,"%"PRIu64" bytes isn't going to be very effective\nTry using more than 64k\n",RC);
		}
		fprintf(stderr,"Memory for cache set to %"PRIu64" bytes (was %"PRIu64")\n",RC,MaxMem);
		MaxMem = RC;
		MaxMemSet = 1;
		linein = malloc(MaxMem);
		if (!linein) {
		    fprintf(stderr,"but allocation for that much failed.  Try using a smaller amount\n");
		    fatal_exit();
		}
		free(linein);
		break;


	    case 'D':
		free(Dupe_fn);
		Dupe_fn = strdup(optarg);
		break;

	    case 'T':
	        if (strlen(optarg) > MDXMAXPATHLEN) {
		    fprintf(stderr,"The path is too long - make it shorter.\n");
		    fatal_exit();
		}
		strcpy(TempPath,optarg);
		fprintf(stderr,"Temporary file path: %s\n",TempPath);
		break;
	    case 't':
	        x = atoi(optarg);
		if (x < 1 || x > 32768) {
		    fprintf(stderr,"Maximum threads invalid: %d\n",x);
		    fatal_exit();
		}
		fprintf(stderr,"Maximum number of threads was %d, now %d\n",Maxt,x);
		Maxt = x;
		break;
	    case 'v':
		DoDebug = 1;
		ManyVerbose = 1;
		break;
	    case 256:
		ManyWriteThrough = 1;
		break;
	    case 257:
		ManyStageAll = 1;
		break;
	}
    }
    argc -= optind;
    argv += optind;

    if (argc == 2 && strpbrk(argv[0],"*?") && strpbrk(argv[1],"*?"))
	ManyMode = 1;
    /* One operand cannot be input plus output, so it is the in-place target. */
    if (argc == 1 && strcmp(argv[0],"stdin") && strcmp(argv[0],"stdout"))
	ManyMode = 1;
    if (MaxMemSet && ProcMode != 3 && !ManyMode)
	fprintf(stderr,"   - but -M has no effect, unless -2 or many-to-many mode is in use\n");
    if (ManyMode) {
	if (!argc || !Dedupe || DoCommon || DoAnalysis || SortOut || SortLen ||
	    LenMatch || ProcMode > 2 || Dupe_fn) {
	    fprintf(stderr,"Many-to-many mode needs file patterns and supports only default deduplication,\n"
			   "-b, or -f (disk-backed, with -M/-T), with -j/-t/-p/-v.\n"
			   "It cannot use -n/-c/-q/-s/-L/-l/-2/-D.\n");
	    fatal_exit();
	}
	many_collect(&many,argc,argv,RemoveJobs);
	ManyEstimate = many_estimate_lines(&many);
	ManyMemCap = MaxMemSet ? MaxMem : md_physical_memory() / 2;
	if (ProcMode != 2) {
	    uint64_t bytes = 0, need;
	    size_t i;
	    for (i=0; i<many.count; i++)
		bytes += (uint64_t)many.files[i].original.st_size + 1;
	    need = many_memory_need(bytes,ManyEstimate,ProcMode);
	    fprintf(stderr,"In-memory many-to-many needs about %s bytes",commify(need));
	    fprintf(stderr," for ~%s lines",commify(ManyEstimate));
	    fprintf(stderr," (limit %s bytes",commify(ManyMemCap));
	    fprintf(stderr,"%s)\n",MaxMemSet ? " from -M" : ", half of RAM; raise with -M");
	    if (need > ManyMemCap) {
		fprintf(stderr,"That exceeds the limit; switching to disk-backed mode (-f)\n");
		ProcMode = 2;
	    }
	}
	if (ProcMode == 2) {
	    many_disk(&many,ManyMemCap,ManyEstimate,Maxt,RemoveJobs,DoDebug);
	    goto finalexit;
	}
	argc = 2;
	argv = many_args;
    }

#ifdef _WIN32
    /* Expand wildcard patterns in remove-file arguments (index 2+) */
    {
        int expanded_argc;
        char **expanded_argv = expand_wildcards(argc, argv, 2, &expanded_argc);
        if (expanded_argv) {
            argc = expanded_argc;
            argv = expanded_argv;
        }
    }
#endif

    if (argc < 2) {
        fprintf(stderr,"Need at least an input and an output file to process.\n");
	goto errexit;
    }

    if (Dupe_fn) {
	Dupe_fo = fopen(Dupe_fn,"wb");
	if (!Dupe_fo) {
	    fprintf(stderr,"Could not open output file for duplicate lines\n");
	    perror(Dupe_fn);
	    fatal_exit();
	}
    }

    if (LenMatch && ProcMode == 0) {
	ProcMode = 1;
	fprintf(stderr,"Length matching requires -b, -2 or -f modes, so set to -b\n");
    }

    /* -L needs the whole result in hand before it can order it, and -2 never
     * has that: rli2() streams a merge and writes each line as the merge
     * decides it, which is the entire reason that mode costs so little memory.
     * Coercing to another mode would silently spend gigabytes on an input
     * chosen for -2 precisely because it must not, so this is refused rather
     * than quietly reinterpreted. */
    if (SortLen && ProcMode == 3) {
	fprintf(stderr,"-L cannot be used with -2.  -2 writes each line as the merge decides it and never holds the whole result, so there is nothing to sort.  Use -b or -f.\n");
	fatal_exit();
    }

    /* -l makes equality ignore everything past the first N characters, so
     * lines of different lengths can be duplicates of one another.  Ordering
     * that result by length asks two contradictory things of one run. */
    if (SortLen && LenMatch) {
	fprintf(stderr,"-L cannot be used with -l.  -l treats lines that differ in length as equal, so ordering the result by length is not well defined.\n");
	fatal_exit();
    }

    if (DoAnalysis && ProcMode == 0) {
	ProcMode = 1;
    }
    if (DoAnalysis && ProcMode == 3) {
	ProcMode = 1;
    }

    if (ErrCheck) {
        for (x=2; x<argc; x++) {
	    if (strcmp(argv[x],"stdin") == 0 || strcmp(argv[x],"stdout") == 0)
		continue;
	    if (stat(argv[x],&sb1)) {
		fprintf(stderr,"File \"%s\" not found.  Aborting (see -i option)\n",argv[x]);
		fatal_exit();
	    }
	}
    }
    if (ProcMode == 3) {
	rli2(argc,argv);
	goto finalexit;
    }

    Minlen_global = (uint64_t)-1L;
    Maxlen_global = 0;
    Readbuf = malloc(MAXCHUNK+16);
    Readindex = malloc(MAXLINEPERCHUNK*2*sizeof(struct LineInfo)+16);
    Jobs = calloc(Maxt,sizeof(struct JOB));
    WUList = calloc(Maxt,sizeof(struct WorkUnit));
    FreeWaiting = new_lock(Maxt);
    WorkWaiting = new_lock(0);
    WUWaiting = new_lock(0);
    Currem_lock = new_lock(0);
    Common_lock = new_lock(0);
    ReadBuf0 = new_lock(0);
    ReadBuf1 = new_lock(0);
    Dupe_lock = new_lock(0);
    if (!Readbuf || !Readindex || !WUList || !Jobs || !FreeWaiting || !WorkWaiting || !WUWaiting || !Currem_lock || !ReadBuf0 || !ReadBuf1 || !Common_lock || !Dupe_lock) {
	fprintf(stderr,"Can't allocate space for jobs\n");
	fprintf(stderr,"This means that you don't have enough memory available to even\nstart processing.  Please make more memory available.\n");
	fatal_exit();
    }
    WorkTail = &WorkHead;
    FreeTail = &FreeHead;
    WUTail = &WUHead;
    last = ((MAXCHUNK)/Maxt)/sizeof(char *);
    y = ((MAXCHUNK)/Maxt);
    if (last < 16 || y < 16) {
	fprintf(stderr,"MAXCHUNK is set too low - please fix\n");
	fatal_exit();
    }
    WorkUnitSize = last;
    for (work=0,x=0; x<Maxt; x++) {
	*FreeTail = &Jobs[x];
	FreeTail = &(Jobs[x].next);
	Jobs[x].writeindex = &Readbuf[x*y];
	Jobs[x].writesize = y;
	WUList[x].Sortlist = (char **)&Readbuf[(x*sizeof(char*))*last];
	WUList[x].ssize = last;
 	WUList[x].wulock = new_lock(0);
	if (!WUList[x].wulock || WUList[x].Sortlist > (char **)(&Readbuf[MAXCHUNK])) {
	    fprintf(stderr,"Can't allocate lock for work unit\n");
	    fatal_exit();
	}
	Jobs[x].wu = &WUList[x];
    }


    if (ManyMode) {
	filesize = many_read(&many,RemoveJobs);
	Line = 0;
	fin = NULL;
    } else {
    if (strcmp(argv[0],"stdin") == 0) {
	fin = crd_dopen(dup(0));
#ifdef _WIN32
  setmode(0,O_BINARY);
#endif
    } else
	fin = crd_open(argv[0]);
    if (!fin) {
	fprintf(stderr,"Can't open:");
	perror(argv[0]);
	fatal_exit();
    }

    if (ProcMode == 2) {
	/* For mmap mode, we need a plain uncompressed file.
	 * Gzip, pipe, or stdin must be decompressed to a staging file first. */
	int need_staging = 0;
	FILE *mmap_fi = NULL;  /* plain FILE* for mmap/fstat */

	if (strcmp(argv[0],"stdin") == 0) {
	    need_staging = 1;
	} else if (stat(argv[0],&statb)) {
	    fprintf(stderr,"Could not stat input file.  This is probably not good news\n");
	    perror(argv[0]);
	    fatal_exit();
	} else if (!(statb.st_mode & S_IFREG)) {
	    need_staging = 1;
	} else {
	    /* Any compressed format must be staged (decompressed) before mmap */
	    FILE *mc = fopen(argv[0],"rb");
	    if (mc) {
		unsigned char hdr[16];
		size_t hn = fread(hdr,1,sizeof(hdr),mc);
		if (crd_is_compressed(hdr,hn))
		    need_staging = 1;
		fclose(mc);
	    }
	}
	if (need_staging) {
	    fprintf(stderr,"Input \"%s\" requires staging. Please wait.\n",argv[0]);
	    sprintf(DBOUT,"%s/%s%d.db",TempPath,"rlingi",getpid());
	    unlink(DBOUT);
	    fo = fopen(DBOUT,"wb");
	    if (!fo) {
		fprintf(stderr,"Could not create temporary file for staging input\n");
		perror(DBOUT);
		fatal_exit();
	    }
	    while (!crd_eof(fin)) {
		x = crd_read(fin,Readbuf,MAXCHUNK);
		if (x > 0)
		    if (fwrite(Readbuf,x,1,fo) != 1) {
			fprintf(stderr,"Write error. Disk full?\n");
			perror(DBOUT);
		        fatal_exit();
		    }
	    }
	    crd_close(fin);
	    fclose(fo);
	    /* Re-open decompressed staging file as plain FILE* for mmap */
	    mmap_fi = fopen(DBOUT,"rb");
	    if (!mmap_fi) {
		fprintf(stderr,"Could not re-open staging file!\n");
		perror(DBOUT);
		fatal_exit();
	    }
	    unlink(DBOUT);  /* fd stays open */
	    fin = NULL;  /* no longer needed */
	    if (fstat(fileno(mmap_fi),&statb)) {
		fprintf(stderr,"Could not stat staging file.\n");
		perror(argv[0]);
		fatal_exit();
	    }
	} else {
	    /* Plain uncompressed regular file — open as FILE* for mmap */
	    crd_close(fin);
	    fin = NULL;
	    mmap_fi = fopen(argv[0],"rb");
	    if (fstat(fileno(mmap_fi),&statb)) {
		fprintf(stderr,"Could not stat input file.\n");
		perror(argv[0]);
		fatal_exit();
	    }
	}
	if (statb.st_size < 0) {
	    fprintf(stderr,"Input file reported a negative size\n");
	    fatal_exit();
	}
	filesize = Filesize = (uint64_t)statb.st_size;
#ifdef _WIN32
	/* A read-only Windows file mapping cannot extend past end-of-file. */
	input_map_size = Filesize;
#else
	input_map_size = Filesize + 4096;
#endif
	if (input_map_size == 0) {
	    Fileinmem = calloc(1,1);
	} else {
#ifdef MAP_POPULATE
	    Fileinmem = mmap (NULL,input_map_size,PROT_READ,MAP_FILE+MAP_PRIVATE+MAP_POPULATE,fileno(mmap_fi),0L);
#else
	    Fileinmem = mmap (NULL,input_map_size,PROT_READ,MAP_FILE+MAP_PRIVATE,fileno(mmap_fi),0L);
#endif
	    if (Fileinmem != (char *)MAP_FAILED)
		input_mapping_active = 1;
	}
	if (Fileinmem == NULL || Fileinmem == (char *)MAP_FAILED) {
	    fprintf(stderr,"Cannot mmap \"%s\".\n",argv[0]);
	    perror(argv[0]);
	    fatal_exit();
	}
	Fileend = &Fileinmem[filesize];
	current_utc_time(&curtime);
	wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	current_utc_time(&starttime);

	fprintf(stderr,"Reading \"%s\"... %"PRIu64" bytes total in %.4f seconds\n",argv[0],filesize,wtime);
    } else {
	fprintf(stderr,"Reading \"%s\"...    ",argv[0]);fflush(stderr);
	/* Check if input is a plain regular file (not gzip, not pipe) */
	int is_plain_regular = 0;
	if (strcmp(argv[0],"stdin") != 0 && !stat(argv[0],&statb) &&
	    (statb.st_mode & S_IFREG)) {
	    /* Plain only if no compressed magic — compressed must stream (its
	     * decompressed size is unknown, so the fixed-size path can't hold it) */
	    FILE *mc = fopen(argv[0],"rb");
	    if (mc) {
		unsigned char hdr[16];
		size_t hn = fread(hdr,1,sizeof(hdr),mc);
		is_plain_regular = !crd_is_compressed(hdr,hn);
		fclose(mc);
	    }
	}
	if (is_plain_regular) {
	    if (statb.st_size < 0 || (uint64_t)statb.st_size > SIZE_MAX - 16) {
		fprintf(stderr,"Input file is too large for this system\n");
		fatal_exit();
	    }
	    filesize = (uint64_t)statb.st_size;
	    filecapacity = filesize + 16;
	    Fileinmem = malloc(filecapacity);
	    if (!Fileinmem) {
	        fprintf(stderr,"File \"%s\" claimed to be a regular file of size %"PRIu64"\nbut not enough memory was available.  Make more memory available, or check file.\n",argv[0],filesize);
		exit (1);
	    }
	    {
		uint64_t totalread = 0;
		int lastp = -1, progress;
		while (totalread < filesize) {
		    uint64_t chunk = filesize - totalread;
		    if (chunk > MAXCHUNK) chunk = MAXCHUNK;
		    readsize = crd_read(fin,&Fileinmem[totalread], chunk);
		    if (readsize <= 0) {
			if (readsize < 0) {
			    fprintf(stderr,"Read error on input file.\n");
			    perror(argv[0]);
			    fatal_exit();
			}
			break;
		    }
		    totalread += (uint64_t)readsize;
		    progress = (int)((totalread * 100) / filesize);
		    if (progress != lastp) {
			lastp = progress;
			fprintf(stderr,"%c%c%c%c%3d%%",8,8,8,8,progress);fflush(stderr);
		    }
		}
		if (totalread < filesize)
		    filesize = totalread;
	    }
	} else {
	    /* Gzip, pipe, or stdin — unknown decompressed size.  Grow the buffer
	     * geometrically so a 20-50 GB stream does not require hundreds of
	     * reallocations (and potentially copy the accumulated input each time). */
	    filecapacity = MAXCHUNK + 16;
	    Fileinmem = malloc(filecapacity);
	    filesize = 0;
	}
	Line = 0;

	while (!is_plain_regular && !crd_eof(fin)) {
	    if (filecapacity - filesize < MAXCHUNK) {
		uint64_t needed, newcapacity;
		char *newbuffer;

		if (filesize > (uint64_t)SIZE_MAX - MAXCHUNK - 16) {
		    fprintf(stderr,"Input is too large for this system\n");
		    fatal_exit();
		}
		needed = filesize + MAXCHUNK + 16;
		newcapacity = filecapacity + (filecapacity >> 1);
		if (newcapacity < filecapacity || newcapacity < needed)
		    newcapacity = needed;
		if (newcapacity > SIZE_MAX)
		    newcapacity = SIZE_MAX;
		newbuffer = realloc(Fileinmem,(size_t)newcapacity);
		if (!newbuffer) {
		    fprintf(stderr,"Can't grow input buffer from %"PRIu64" to %"PRIu64" bytes\n",filecapacity,newcapacity);
		    fprintf(stderr,"Read %"PRIu64" bytes before running out of memory\n",filesize);
		    fatal_exit();
		}
		Fileinmem = newbuffer;
		filecapacity = newcapacity;
	    }
	    readsize = crd_read(fin,&Fileinmem[filesize],MAXCHUNK);
	    if (readsize <= 0) {
		if (crd_eof(fin) || readsize <0) break;
	    }
	    filesize += (uint64_t)readsize;
	}
	current_utc_time(&curtime);
	wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	fprintf(stderr,"   %"PRIu64" bytes total in %.4f seconds\n",filesize,wtime);
	current_utc_time(&starttime);

	Fileinmem = realloc(Fileinmem,(size_t)filesize + 16);
	if (!Fileinmem) {
	    fprintf(stderr,"Could not shrink memory buffer\n");
	    fprintf(stderr,"Probably a bug in the program\n");
	    fatal_exit();
	}
	if (fin) crd_close(fin);

	Fileinmem[filesize] = '\n';
	Fileend = &Fileinmem[filesize];
	Filesize = filesize;
    }
    }
    fprintf(stderr,"Counting lines...    ");fflush(stderr);

    WorkUnitLine = WorkUnitSize * 8;
    if (WorkUnitLine < Maxt)
	WorkUnitLine = filesize;
    thisline = Fileinmem;
    Estline = filesize / 8;
    if (Estline <10) Estline = 10;

    if (ProcMode == 2) {
	sprintf(DBNAME,"%s/%s%d.db",TempPath,"rling",getpid());
	unlink(DBNAME);
	vmfile = fopen(DBNAME,"w+b");
	if (!vmfile) {
	    fprintf(stderr,"Cannot create virtual memory file %s\n",DBNAME);
	    perror(DBNAME);
	    fatal_exit();
	}
	unlink(DBNAME);
	
	Sortlist = NULL;
	RC = (Estline +16) * sizeof(char *);
	if (resize_file(vmfile, RC) != 0) {
	    fprintf(stderr,"Cannot size virtual memory file %s to %"PRIu64" bytes\n",DBNAME,RC);
	    perror(DBNAME);
	    fatal_exit();
	}
	Sortlist = mmap(NULL,RC,PROT_READ|PROT_WRITE,MAP_FILE|MAP_SHARED,fileno(vmfile),0L);
	if (Sortlist == (char **)-1L) Sortlist = NULL;
    } else {
	Sortlist = calloc(Estline,sizeof(char *));
    }
    if (!Sortlist) {
	fprintf(stderr,"Can't allocate %s bytes for sortlist\n",commify(Estline*8));
	fprintf(stderr,"All %"PRIu64" bytes of the input file read ok, but there is\nno memory left to build the sort table.\nMake more memory available, or decrease the size of the input file\n",filesize);
	fatal_exit();
    }


    launch(filljob,NULL);
    for (curpos = 0; curpos < filesize; ) {
	possess(WUWaiting);
	wait_for(WUWaiting, NOT_TO_BE, 0);
	wulast = NULL;
	for (ch = 0,wu = WUHead; wu; wulast = wu, wu = wu->next) {
	    if (wu->start == curpos) {
		if ((Line+wu->count) >= (Estline-2)) {
		    if (filesize)
			RC = Estline + (((filesize - curpos)*Estline)/filesize);
		    else
			RC = Estline + wu->count;
		    if (RC < (Line+wu->count)) RC = Line+wu->count;
		    if (ProcMode == 2) {
			uint64_t old_map_size = (Estline+16) * sizeof(char *);
			uint64_t new_map_size = (RC+16) * sizeof(char *);
			Sortlist = resize_mapping(Sortlist,old_map_size,new_map_size,vmfile);
			if (Sortlist == (char **)MAP_FAILED) {
			    fprintf(stderr,"Could not expand virtual memory sort list to %"PRIu64" bytes\n",new_map_size);
			    perror(DBNAME);
			    fatal_exit();
			}
		    } else {
			Sortlist = realloc(Sortlist,(RC+16) * sizeof(char *));
		    }
		    Estline = RC;
		    if (!Sortlist) {
			fprintf(stderr,"Could not re-allocate for Sortlist\n");
			fprintf(stderr,"This means we read all %"PRIu64"bytes of the input file\nbut we ran out of memory allocating for the sort list\nMake more memory available, or decrease the size of the input file\n",filesize);
			fatal_exit();
		    }
		}
		if (wu->count) {
		    memcpy(&Sortlist[Line],wu->Sortlist,wu->count*sizeof(char *));
		    Line += wu->count;
		}
		curpos = wu->end;
		if (wu == WUHead) {
		    WUHead = wu->next;
		} else {
		    if (wulast != NULL) {
			wulast->next = wu->next;
		    }
		}
		if (WUTail == &(wu->next)) {
		   if (wulast == NULL)
			WUTail = &WUHead;
		   else
			WUTail = &(wulast->next);
		}
		wu->next = NULL;
		possess(wu->wulock);
		twist(wu->wulock,BY,-1);
		ch = -1;
		break;
	    }
	}
	if (ch == 0) {
	    last = peek_lock(WUWaiting);
	    wait_for(WUWaiting, NOT_TO_BE,last);
	}
	twist(WUWaiting, BY, ch);
    }
    possess(Common_lock);
    wait_for(Common_lock, TO_BE, 1);
    twist(Common_lock, BY, -1);
    possess(FreeWaiting);
    if (peek_lock(FreeWaiting) != Maxt) {
	fprintf(stderr,"Line count failure - free waiting is %ld\n",peek_lock(FreeWaiting));
	wait_for(FreeWaiting, TO_BE,Maxt);
    }
    release(FreeWaiting);
    if (ProcMode != 2) {
	Sortlist = realloc(Sortlist,(Line+16) * sizeof(char *));
    }
    if (!Sortlist) {
	fprintf(stderr,"Final Sortlist shrink failed\n");
	fprintf(stderr,"This means we read all %"PRIu64" bytes of the input file,\nand were able to create the sortlist for all %"PRIu64" lines we found\nLikely, there is a bug in the program\n",filesize,Line);
	fatal_exit();
    }
    Sortlist[Line] = NULL;
    current_utc_time(&curtime);
    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
    fprintf(stderr,"%c%c%c%cFound %"PRIu64" line%s in %.4f seconds\n",8,8,8,8,(uint64_t)Line,(Line==1)?"":"s",wtime);
    current_utc_time(&starttime);
    Line_global = Line;
    if (DoCommon) {
	Common = calloc((filesize+64)/64,sizeof(uint64_t));
	if (!Common || !Common_lock) {
	    fprintf(stderr,"Could not allocate space for common array\n");
	    fprintf(stderr,"Make more memory available, or reduce size of input file\n");
	    fatal_exit();
	}
    }

    if (Line) {
	WorkUnitLine =  WorkUnitSize * (filesize/Line);
	if (WorkUnitLine > filesize)
	    WorkUnitLine = filesize;
    }
    RC = (uint64_t)&Fileinmem[0];
    RC |= (uint64_t)&Fileinmem[filesize];
    Hidebit = (RC & (UINT64_C(1)<<63)) ? 0 : 1;
    if (Hidebit == 0) {
	fprintf(stderr,"Can't hide the bit\n");
	fatal_exit();
    }
    memsize = MAXCHUNK +
	      MAXLINEPERCHUNK*2*sizeof(struct LineInfo)+32;
    if (ProcMode != 2)
       memsize	+=
	      filesize +
	      Line * sizeof(char **);

    if (DoAnalysis)
	memsize += Line * sizeof(struct Freq);

    if (ProcMode == 0) {
	HashSize = 1024;
	while (HashSize < Line && HashSize <= (UINT64_MAX >> 1))
	    HashSize <<= 1;
	if (HashSize < Line || HashSize > SIZE_MAX / sizeof(struct Linelist *)) {
	    fprintf(stderr,"Input has too many lines for an in-memory hash table\n");
	    fatal_exit();
	}
	HashMask = HashSize - 1;
	HashPrime = 0;
	fprintf(stderr,"Automatic power-of-two hash size is %"PRIu64" ",HashSize);
	if (HashOpt) {
	    fprintf(stderr,"but user requested %"PRIu64,HashOpt);
	    HashPrime = HashOpt;
	    HashSize = HashPrime;
	    if (HashOpt > 1 && (HashOpt & (HashOpt - 1)) == 0) {
		HashMask = HashOpt - 1;
		HashSize = HashOpt;
		HashPrime = 0;
		fprintf(stderr,"\nRequested value is a power-of-two, HashMask=%"PRIu64"x",HashMask);
	    } else
		HashMask = 0;
	}
	if (HashSize > SIZE_MAX / sizeof(struct Linelist *)) {
	    fprintf(stderr,"Requested hash table is too large for this system\n");
	    fatal_exit();
	}
	fprintf(stderr,"\n");

	memsize += sizeof(struct Linelist *)*HashSize +
		  (Line*sizeof(struct Linelist));
	if (Dedupe)
	    memsize += ((Line+64)/64)*sizeof(uint64_t);
    }


    for (x=0 ; x < 4; x++) {
       if (memsize < Memscale[x].size) break;
    }
    fprintf(stderr,"Estimated memory required: %s (%.02f%s)\n",
	 commify(memsize),(double)memsize/Memscale[x].scale,
	 Memscale[x].name);

    /* Backstop for a poor pre-read line estimate: the exact need is known now,
       before the index is allocated. */
    if (ManyMode && memsize > ManyMemCap) {
	fprintf(stderr,"That exceeds the many-to-many memory limit of %s bytes; ",commify(ManyMemCap));
	fprintf(stderr,"switching to disk-backed mode (-f)\n");
	free(Sortlist);
	Sortlist = NULL;
	free(Fileinmem);
	Fileinmem = NULL;
	many_disk(&many,ManyMemCap,ManyEstimate,Maxt,RemoveJobs,DoDebug);
	goto finalexit;
    }


    switch (ProcMode) {
    	case 0:
	    HashLine = calloc(sizeof(struct Linelist *),HashSize);
	    Linel = malloc(sizeof(struct Linelist)*(Line+2));
	    Repair = NULL;
	    if (Dedupe) {
		Repair = calloc((Line+64)/64,sizeof(uint64_t));
		if (!Repair) {
		    fprintf(stderr,"Can't allocate repair map for lines\n");
		    fatal_exit();
		}
	    }

	    if (!HashLine ||  !Linel) {
		fprintf(stderr,"Can't allocate processing space for lines\n");
		fprintf(stderr,"Make more memory available, or consider using -b option.\n");
		fatal_exit();
	    }

	    Currem = 0;

	    fprintf(stderr,"Processing input list...     ");fflush(stderr);
	    curpos = (Line / Maxt);
	    if (curpos < Maxt) curpos = Line;
	    for (work = 0; work < Line; work += curpos) {
		possess(FreeWaiting);
		wait_for(FreeWaiting, NOT_TO_BE,0);
		job = FreeHead;
		FreeHead = job->next;
		if (FreeHead == NULL) FreeTail = &FreeHead;
		twist(FreeWaiting, BY, -1);
		job->next = NULL; job->func = JOB_GENHASH; job->start = work;
		if ((work + curpos) > Line )
		    job->end = Line;
		else
		    job->end = work + curpos;
		if (Workthread < Maxt) {
		    launch(procjob,NULL);
		    Workthread++;
		}
		possess(WorkWaiting);
		*WorkTail = job;
		WorkTail = &(job->next);
		twist(WorkWaiting,BY,+1);
	    }
	    possess(FreeWaiting);
	    wait_for(FreeWaiting,TO_BE,Maxt);
	    release(FreeWaiting);

	    if (Dedupe && Currem_global > 0) {
		curpos = (Line / Maxt);
		if (curpos < Maxt) curpos = Line;
		for (work = 0; work < Line; work += curpos) {
		    possess(FreeWaiting);
		    wait_for(FreeWaiting, NOT_TO_BE,0);
		    job = FreeHead;
		    FreeHead = job->next;
		    if (FreeHead == NULL) FreeTail = &FreeHead;
		    twist(FreeWaiting, BY, -1);
		    job->next = NULL; job->func = JOB_FIXUP; job->start = work;
		    if ((work + curpos) > Line )
			job->end = Line;
		    else
			job->end = work + curpos;
		    if (Workthread < Maxt) {
			launch(procjob,NULL);
			Workthread++;
		    }
		    possess(WorkWaiting);
		    *WorkTail = job;
		    WorkTail = &(job->next);
		    twist(WorkWaiting,BY,+1);
		}
		possess(FreeWaiting);
		wait_for(FreeWaiting,TO_BE,Maxt);
		release(FreeWaiting);
	    }
	    if (Repair) {
		free(Repair);
		Repair = NULL;
	    }

	    current_utc_time(&curtime);
	    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	    fprintf(stderr,"%c%c%c%c%"PRIu64" unique (%"PRIu64" duplicate lines) in %.4f seconds\n",8,8,8,8,(uint64_t)Unique_global,(uint64_t)Currem_global,wtime);fflush(stderr);
	    current_utc_time(&starttime);

	    fprintf (stderr,"Occupancy is %"PRIu64"/%"PRIu64" %.04f%%, Maxdepth=%"PRIu64"\n",(uint64_t)Occ_global,HashSize ,(double)(Occ_global)*100.0 / (double)(HashSize),Maxdepth_global);
	   break;

    	case 1:
    	case 2:
	    fprintf(stderr,"Sorting...");fflush(stderr);
	    WorkUnitLine = Line / Maxt;
	    if (WorkUnitLine < LINELIMIT)
		WorkUnitLine = LINELIMIT;
	    forkelem = 65536; if (forkelem > Line) forkelem = Line /2; if (forkelem < 1024) forkelem= 1024;
	    if (!IsSorted) qsort_mt(Sortlist,Line,sizeof(Sortlist[0]),comp1,Maxt,forkelem);
	    current_utc_time(&curtime);
	    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	    fprintf(stderr," took %.4f seconds\n",wtime);
	    current_utc_time(&starttime);
	    if (DoAnalysis) {
		Freq = calloc(Line,sizeof(struct Freq));
		if (!Freq) {
		    fprintf(stderr,"Could not allocate memory for frequency table\n");
		    fprintf(stderr,"Make more memory available, or reduce the list size\n");
		    fatal_exit();
		}
		FreqSize = 0;
	    }
	    thisline = Sortlist[0];
	    Unique_global = Line;
	    Currem = 0;
	    if (Dedupe || DoAnalysis) {
		Histogram = NULL;
		if (Maxlen_global < 1000000) {
		    Histogram = calloc(Maxlen_global+4,sizeof(uint64_t));
		    if (!Histogram) {
			fprintf(stderr,"Not enough memory for Histogram - disabling feature\n");
		    }
		}

		fprintf(stderr,"%s",(DoAnalysis) ? "Analyzing:     ":"De-duplicating:     ");fflush(stderr);
		Unique_global = Currem_global = 0;
		work = 0;
		while (work < Line) {
		    possess(FreeWaiting);
		    wait_for(FreeWaiting, NOT_TO_BE,0);
		    job = FreeHead;
		    FreeHead = job->next;
		    if (FreeHead == NULL) FreeTail = &FreeHead;
		    twist(FreeWaiting, BY, -1);
		    job->next = NULL;
		    if (DoAnalysis)
			job->func = JOB_FANAL;
		    else
			job->func = JOB_DEDUPE;
		    job->start = work;
		    curpos = work + WorkUnitLine;
		    if (curpos > Line) curpos = Line;
		    while (curpos >0 && curpos < Line && curpos > work) {
			if (mystrcmp(Sortlist[curpos-1],Sortlist[curpos]) == 0)
			    curpos++;
			else
			    break;
		    }
		    job->end = curpos;
		    work = curpos;
		    possess(WorkWaiting);
		    *WorkTail = job;
		    WorkTail = &(job->next);
		    twist(WorkWaiting,BY,+1);
		}
		possess(FreeWaiting);
		wait_for(FreeWaiting,TO_BE,Maxt);
		release(FreeWaiting);
		if (DoAnalysis) {
		    fprintf(stderr,"\rFrequency:      ");fflush(stderr);
		    forkelem = 65536; if (forkelem > Line) forkelem = Line /2; if (forkelem < 1024) forkelem= 1024;
		    qsort_mt(Freq,Line,sizeof(struct Freq),comp5,Maxt,forkelem);
		}
	    }

	    current_utc_time(&curtime);
	    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	    fprintf(stderr,"%c%c%c%c%"PRIu64" unique (%"PRIu64" duplicate lines) in %.4f seconds\n",8,8,8,8,Unique_global,Currem_global,wtime);fflush(stderr);
	    current_utc_time(&curtime);
	    break;

	case 3:
	    break;

	default:
	    fprintf(stderr,"Unknown ProcMode=%d\n",ProcMode);
	    fatal_exit();
    }

    Totrem = 0;
    if (argc > 2) {
	if (DoAnalysis)
	    fprintf(stderr,"Comparing records in \"%s\" against other files ...\n",argv[0]);
	else if (DoCommon)
	    fprintf(stderr,"Checking for common records in \"%s\" found in other files ...\n",argv[0]);
	else
	    fprintf(stderr,"Removing records from \"%s\" when found in other files ...\n",argv[0]);
    }
    RemoveMatched_global = 0;
    if (RemoveJobs == 1 || argc <= 3) {
    for (x=2; x < argc; x++) {
	Currem_global = 0;
	if (strcmp(argv[0],argv[x]) == 0) {
	    fprintf(stderr,"Skipping \"%s\" because it is the same as the input file\n",argv[x]);
	    continue;
	}
	fprintf(stderr,"Reading \"%s\"... ",argv[x]);
	fflush(stderr);
	stat(argv[x],&sb1);
	if (sb1.st_mode & S_IFDIR) {
	    fprintf(stderr,"skipping directory\n");
	    continue;
	}
	if (strcmp(argv[x],"stdin") == 0) {
		fi = crd_dopen(dup(0));
#ifdef _WIN32
  setmode(0,O_BINARY);
#endif
	} else
	    fi = crd_open(argv[x]);
	if (!fi) {
	    fprintf(stderr,"Can't open:");
	    perror(argv[x]);
	    continue;
	}
	while ((Linecount = cacheline(fi,&readbuf,&readindex))) {
	    if (Unique_global <= Totrem + Currem_global) break;
	    numline = (Linecount / Maxt);
	    if (numline < Maxt) numline = Linecount;
	    for (curline = 0; curline < Linecount; curline += numline) {
		possess(FreeWaiting);
		wait_for(FreeWaiting, NOT_TO_BE,0);
		job = FreeHead;
		FreeHead = job->next;
		if (FreeHead == NULL) FreeTail = &FreeHead;
		twist(FreeWaiting, BY, -1);
		job->next = NULL;
		switch (ProcMode) {
		    case 0:
			job->func = JOB_FINDHASH;
			break;
		    case 1:
		    case 2:
			job->func = JOB_SEARCH;
			break;
		    default:
		        fprintf(stderr,"Unkown ProcMode=%d\n",ProcMode);
			fatal_exit();
		}
		job->start = 0;
		job->end = Line;
		job->startline = curline;
		if ((curline + numline) > Linecount )
		    job->numline = Linecount - curline;
		else
		    job->numline = numline;
		job->readindex = readindex;
		job->readbuf = readbuf;
		if (readbuf == Readbuf) {
		    possess(ReadBuf0);
		    twist(ReadBuf0,BY,+1);
		} else {
		    possess(ReadBuf1);
		    twist(ReadBuf1,BY,+1);
		}
		if (Workthread < Maxt) {
		    launch(procjob,NULL);
		    Workthread++;
		}
		possess(WorkWaiting);
		*WorkTail = job;
		WorkTail = &(job->next);
		twist(WorkWaiting,BY,+1);
		if (ProcMode == 2) {
		    possess(FreeWaiting);
		    wait_for(FreeWaiting, TO_BE, Maxt);
		    release(FreeWaiting);
		}
	    }
	}
	possess(FreeWaiting);
	wait_for(FreeWaiting, TO_BE, Maxt);
	release(FreeWaiting);
	possess(Currem_lock);
	if (DoAnalysis)
	    fprintf(stderr,"%"PRIu64" matched\n",(uint64_t)Currem_global);
	else
	    fprintf(stderr,"%"PRIu64" %s\n",(uint64_t)Currem_global,(DoCommon)?"in common":"removed");
	Totrem += Currem_global;
	release(Currem_lock);
	crd_close(fi);
	if (Unique_global <= Totrem) {
	    if (x+1 < argc)
		fprintf(stderr,"All target lines removed, skipping %d remaining file%s\n",
		    argc-x-1, (argc-x-1)==1?"":"s");
	    break;
	}
    }
    } else {
	struct RemoveFileTask *tasks;
	thread **readers;
	int batch_start;

	tasks = calloc(RemoveJobs,sizeof(*tasks));
	readers = calloc(RemoveJobs,sizeof(*readers));
	if (!tasks || !readers) {
	    fprintf(stderr,"Cannot allocate the remove-file reader pool\n");
	    free(tasks);
	    free(readers);
	    fatal_exit();
	}
	while (Workthread < Maxt) {
	    launch(procjob,NULL);
	    Workthread++;
	}
	fprintf(stderr,"Reading up to %d remove files concurrently\n",RemoveJobs);
	for (batch_start = 2; batch_start < argc; ) {
	    int batch_count = argc - batch_start;
	    int i, batch_end;

	    if (batch_count > RemoveJobs)
		batch_count = RemoveJobs;
	    batch_end = batch_start + batch_count;
	    memset(tasks,0,RemoveJobs*sizeof(*tasks));
	    memset(readers,0,RemoveJobs*sizeof(*readers));

	    for (i=0; i < batch_count; i++) {
		struct RemoveFileTask *task = &tasks[i];
		task->filename = argv[batch_start+i];
		if (strcmp(argv[0],task->filename) == 0) {
		    task->status = REMOVE_FILE_SAME_INPUT;
		    continue;
		}
		if (strcmp(task->filename,"stdin") != 0) {
		    if (stat(task->filename,&sb1)) {
			task->status = REMOVE_FILE_OPEN_ERROR;
			task->error_code = errno;
			continue;
		    }
		    if (sb1.st_mode & S_IFDIR) {
			task->status = REMOVE_FILE_DIRECTORY;
			continue;
		    }
		}
		readers[i] = launch(remove_file_worker,task);
	    }
	    for (i=0; i < batch_count; i++)
		if (readers[i])
		    join(readers[i]);
	    possess(FreeWaiting);
	    wait_for(FreeWaiting,TO_BE,Maxt);
	    release(FreeWaiting);

	    for (i=0; i < batch_count; i++) {
		struct RemoveFileTask *task = &tasks[i];
		switch (task->status) {
		    case REMOVE_FILE_SAME_INPUT:
			fprintf(stderr,"Skipping \"%s\" because it is the same as the input file\n",task->filename);
			break;
		    case REMOVE_FILE_DIRECTORY:
			fprintf(stderr,"Reading \"%s\"... skipping directory\n",task->filename);
			break;
		    case REMOVE_FILE_OPEN_ERROR:
			fprintf(stderr,"Reading \"%s\"... Can't open: %s\n",
			    task->filename,strerror(task->error_code));
			break;
		    case REMOVE_FILE_READ_ERROR:
			fprintf(stderr,"Reading \"%s\"... %"PRIu64" %s; read error: %s\n",
			    task->filename,task->matched,
			    DoAnalysis ? "matched" : (DoCommon ? "in common" : "removed"),
			    task->error_text[0] ? task->error_text : "unknown error");
			break;
		    default:
			fprintf(stderr,"Reading \"%s\"... %"PRIu64" %s\n",
			    task->filename,task->matched,
			    DoAnalysis ? "matched" : (DoCommon ? "in common" : "removed"));
			break;
		}
	    }
	    Totrem = __sync_fetch_and_add(&RemoveMatched_global,0);
	    if (Unique_global <= Totrem) {
		if (batch_end < argc)
		    fprintf(stderr,"All target lines removed, skipping %d remaining file%s\n",
			argc-batch_end,(argc-batch_end)==1 ? "" : "s");
		break;
	    }
	    batch_start = batch_end;
	}
	free(readers);
	free(tasks);
    }
    current_utc_time(&curtime);
    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
    if (DoAnalysis)
	fprintf(stderr,"\n%s total line%s matched in %.4f seconds\n",commify(Totrem),(Totrem==1)?"":"s",wtime);
    else
	fprintf(stderr,"\n%s total line%s %s in %.4f seconds\n",commify(Totrem),(Totrem==1)?"":"s",(DoCommon)?"in common":"removed",wtime);
    current_utc_time(&starttime);
    if (ProcMode == 0 && SortOut) {
	fprintf(stderr,"Final sort ");fflush(stdout);
	forkelem = 65536; if (forkelem > Line) forkelem = Line /2; if (forkelem < 1024) forkelem= 1024;
	if (!IsSorted) qsort_mt(Sortlist,Line,sizeof(Sortlist[0]),comp1,Maxt,forkelem);
	current_utc_time(&curtime);
	wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	fprintf(stderr,"in %.4f seconds\n",wtime);
	current_utc_time(&starttime);
    }
    if ((ProcMode == 2 || ProcMode == 1) && SortOut == 0) {
	fprintf(stderr,"Final sort ");fflush(stdout);
	forkelem = 65536; if (forkelem > Line) forkelem = Line /2; if (forkelem < 1024) forkelem= 1024;
	qsort_mt(Sortlist,Line,sizeof(Sortlist[0]),comp3,Maxt,forkelem);
	current_utc_time(&curtime);
	wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	fprintf(stderr,"in %.4f seconds\n",wtime);
	current_utc_time(&starttime);
    }

    /* Length ordering happens last, after every removal and dedupe pass has
     * finished.  Those work by sorting lexically and collapsing adjacent
     * equals, so ordering by length any earlier would scatter the duplicates
     * apart and they would stop being found at all.
     *
     * A counting sort rather than a comparison sort.  The lengths are small
     * bounded integers whose range the input scan already established, so this
     * is linear where a qsort is n log n, and in the common case of the
     * default mode without -s there is no other final sort to amortise
     * against.
     *
     * It is also stable, which settles the order within one length without
     * inventing a rule for it: whatever the previous stage established is
     * kept.  With -s that is lexical, so -s -L gives length-major and
     * lexical-minor.  Without it, input order survives.
     *
     * Deleted lines keep their top bit and are skipped by the writer wherever
     * they end up, so they are carried along here rather than special-cased.
     */
    if (SortLen) {
	uint64_t *lcount, li, lmax, run, nxt, L;
	char **dest;

	fprintf(stderr,"Length sort ");fflush(stderr);
	lmax = Maxlen_global + 1;
	lcount = calloc(lmax + 2, sizeof(uint64_t));
	dest = malloc((Line + 16) * sizeof(char *));
	if (lcount && dest) {
	    for (li = 0; li < Line; li++) {
		L = linelen(Sortlist[li]);
		if (L > lmax) L = lmax;
		lcount[L]++;
	    }
	    for (run = 0, li = 0; li <= lmax; li++) {
		nxt = lcount[li];
		lcount[li] = run;
		run += nxt;
	    }
	    for (li = 0; li < Line; li++) {
		L = linelen(Sortlist[li]);
		if (L > lmax) L = lmax;
		dest[lcount[L]++] = Sortlist[li];
	    }
	    memcpy(Sortlist, dest, Line * sizeof(char *));
	} else {
	    /* The working array is one pointer per line, which on a list large
	     * enough can fail.  comp6 needs no array, but it is n log n and is
	     * not stable, so it is the fallback and not the design. */
	    fprintf(stderr,"(no room for the counting sort, falling back) ");
	    fflush(stderr);
	    forkelem = 65536; if (forkelem > Line) forkelem = Line /2; if (forkelem < 1024) forkelem= 1024;
	    qsort_mt(Sortlist,Line,sizeof(Sortlist[0]),comp6,Maxt,forkelem);
	}
	free(lcount); free(dest);
	current_utc_time(&curtime);
	wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
	wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
	fprintf(stderr,"in %.4f seconds\n",wtime);
	current_utc_time(&starttime);
    }

    if (ManyMode) {
	many_write(&many,Line,RemoveJobs);
	goto finalexit;
    }

    if (strcmp(argv[1],"stdout") == 0) {
	fo = stdout;
#ifdef _WIN32
  setmode(1,O_BINARY);
#endif
    } else {
	unlink(argv[1]);
	fo = fopen(argv[1],"wb");;
    }
    if (!fo) {
	fprintf(stderr,"Can't create: ");
	perror(argv[1]);
	fatal_exit();
    }
    Currem = 0;
    if (DoAnalysis) {
	fprintf(stderr,"Input file had %s lines, with lengths from %"PRIu64" to %"PRIu64"\n",commify(Line),Minlen_global,Maxlen_global);
	fprintf(stderr,"Writing analysis to \"%s\"\n",argv[1]);
	writeanal(fo,argv[1],qopts,Line);
    } else {
	fprintf(stderr,"Writing %sto \"%s\"\n",(DoCommon)?"common lines ":"",argv[1]);
	if (Workthread) {
	    possess(FreeWaiting);
	    wait_for(FreeWaiting, NOT_TO_BE,0);
	    job = FreeHead;
	    FreeHead = job->next;
	    if (FreeHead == NULL) FreeTail = &FreeHead;
	    twist(FreeWaiting, BY, -1);
	    job->next = NULL;
	    job->func = JOB_DONE;
	    possess(WorkWaiting);
	    *WorkTail = job;
	    WorkTail = &(job->next);
	    twist(WorkWaiting,BY,+1);
	    x = join_all();
	    possess(FreeWaiting);
	    *FreeTail = job;
	    FreeTail = &(job->next);
	    twist(FreeWaiting, BY, +1);
	    possess(WorkWaiting);
	    WorkHead = NULL;
	    WorkTail = &WorkHead;
	    twist(WorkWaiting, TO, 0);
	    Workthread =0;
	}
	if (DoCommon || (SortOut && !IsSorted)) {
	    if (Maxt < 8) {
	 	Jobs = calloc(8,sizeof(struct JOB));
		if (!Jobs) { 
		    fprintf(stderr,"Not enough memory to allocate a few bytes for structures to write\nMake more memory available.\n");
		    fatal_exit();
		}
	    }
	    Maxt = 8;
	    y = MAXCHUNK / Maxt;
	    FreeTail = &FreeHead;
	    for (x=0; x<Maxt; x++) {
		Jobs[x].writeindex = &Readbuf[x*y];
		Jobs[x].writesize = y;
		job = &Jobs[x];
		*FreeTail = job;
		job->next =NULL;
		FreeTail = &(job->next);
	    }
	    possess(FreeWaiting);
	    twist(FreeWaiting,TO,Maxt);
	    work = 0;
	    if (Line) work = (filesize / Line);
	    if (work) work = Jobs[0].writesize /  work;
	} else {
	    work = Line / Maxt;
	}
	if (work < Maxt) work = Line;
	curline = 1;
	possess(Common_lock);
	Write_global = 0;
	twist(Common_lock,TO,curline);
	for (curpos=0; curpos < Line; curpos += work) {
	    possess(FreeWaiting);
	    wait_for(FreeWaiting, NOT_TO_BE,0);
	    job = FreeHead;
	    FreeHead = job->next;
	    if (FreeHead == NULL) FreeTail = &FreeHead;
	    twist(FreeWaiting, BY, -1);
	    job->next = NULL;
	    job->func = JOB_WRITEOUT;
	    job->fo = fo;
	    job->fn = argv[1];
	    job->startline = curline++;
	    job->start = curpos;
	    job->end = curpos + work;
	    if (job->end > Line) job->end = Line;
	    if (Workthread < Maxt) {
		launch(procjob,NULL);
		Workthread++;
	    }
	    possess(WorkWaiting);
	    *WorkTail = job;
	    WorkTail = &(job->next);
	    twist(WorkWaiting,BY,+1);
	}
	possess(FreeWaiting);
	wait_for(FreeWaiting,TO_BE,Maxt);
	release(FreeWaiting);
	possess(Common_lock);
	release(Common_lock);
    }
    fclose(fo);
    current_utc_time(&curtime);
    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
    wtime -= (double) starttime.tv_sec + (double) (starttime.tv_nsec) / 1000000000.0;
    fprintf(stderr,"\nWrote %s lines in %.4f seconds\n",commify(Write_global),wtime);

    if (ProcMode == 2) {
	munmap(Sortlist,(Estline+16)*sizeof(char *));
	if (input_mapping_active)
	    munmap(Fileinmem,input_map_size);
	else
	    free(Fileinmem);
	fclose(vmfile);
	if (fin) crd_close(fin);
    }

finalexit:
    if (Dupe_fo) fclose(Dupe_fo);
    current_utc_time(&curtime);
    wtime = (double) curtime.tv_sec + (double) (curtime.tv_nsec) / 1000000000.0;
    wtime -= (double) inittime.tv_sec + (double) (inittime.tv_nsec) / 1000000000.0;
    fprintf(stderr,"Total runtime %.4f seconds\n",wtime);

    if (ManyErrorLog)
        fclose(ManyErrorLog);

    if (Workthread) {
	possess(FreeWaiting);
	wait_for(FreeWaiting, NOT_TO_BE,0);
	job = FreeHead;
	FreeHead = job->next;
	if (FreeHead == NULL) FreeTail = &FreeHead;
	twist(FreeWaiting, BY, -1);
	job->next = NULL;
	job->func = JOB_DONE;
	possess(WorkWaiting);
	*WorkTail = job;
	WorkTail = &(job->next);
	twist(WorkWaiting,BY,+1);
	x = join_all();
    }


    return(ManyFailedCount ? 3 : ManySkippedCount ? 2 : 0);
}











