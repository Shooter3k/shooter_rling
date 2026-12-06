#ifndef RLING_MANY_DISK_H
#define RLING_MANY_DISK_H

/*
 * Disk-backed many-to-many mode (-m -f, or -f with two wildcard operands).
 *
 * The in-memory mode needs RAM for every matched file at once.  This mode
 * needs only the -M budget plus temporary disk space in -T:
 *
 *  1. Partition: up to -j files are streamed concurrently.  Each line gets a
 *     sequence number (file position in age order, then line number) and is
 *     written, normalised the same way the in-memory comparison sees it, to
 *     one of up to MD_MAX_PARTS hash partitions.
 *  2. Deduplicate: partitions are processed by -t workers.  The copy with the
 *     smallest sequence number is kept and every other copy's number is added
 *     to sorted drop segments.  A partition whose
 *     distinct lines exceed the worker budget is re-split with a new hash seed.
 *  3. Rewrite: the sorted drop segments are merged while every file is streamed
 *     again; each file is staged beside itself and replaced as soon as it is
 *     done.  Files with nothing to drop and no CR/final-newline fixes are left
 *     untouched.  If interrupted, re-running produces the same final result.
 *
 * Temporary files are opened delete-on-close, so nothing is left behind in -T.
 */

#define MD_MAX_PARTS 512
#define MD_SPLIT_FANOUT 16
#define MD_MAX_LEVEL 6
#define MD_MAX_WORKERS 8
#define MD_READ_CHUNK (4*1024*1024)
#define MD_IO_BUFFER (1024*1024)
#define MD_OFFSET_BITS 40
#define MD_OFFSET_MASK ((UINT64_C(1) << MD_OFFSET_BITS) - 1)

#ifdef _WIN32
#define md_seek(f,o) _fseeki64((f),(__int64)(o),SEEK_SET)
#define md_tell(f) ((uint64_t)_ftelli64(f))
#else
#define md_seek(f,o) fseeko((f),(off_t)(o),SEEK_SET)
#define md_tell(f) ((uint64_t)ftello(f))
#endif

struct MDOut {
    FILE *f;
    char *buf;
    size_t len, cap;
    uint64_t bytes;
};

struct MDIn {
    FILE *f;
    char *buf;
    size_t len, pos, cap;
};

struct MDSegment {
    FILE *f;
    uint64_t offset, count;
};

struct MDPart {
    FILE *f;
    uint64_t bytes;
};

struct MDExcluded {
    uint64_t start, end;
};

struct MDState {
    struct MDPart *parts;
    size_t nparts, next_part;
    struct MDSegment *segments;
    size_t nsegments, capsegments;
    uint64_t worker_budget, duplicates;
    lock *mutex;
    int warned;
    struct ManyProgress progress;   /* pass 2; guarded by mutex */
    struct MDExcluded *excluded;
    size_t nexcluded;
};

#define MD_PROGRESS_CHUNK (64*1024*1024)

static void md_progress_add(struct MDState *st, int64_t bytes, size_t parts) {
    possess(st->mutex);
    many_progress_add(&st->progress,bytes,parts);
    release(st->mutex);
}

struct MDWorker {
    struct MDState *state;
    struct MDOut drops;
};

static uint64_t MDSerial;
static int MDVerbose;
static lock *MDNameLock;
static volatile int MDRewriting;    /* pass 3 has started changing files */

/* Callers clear errno for logical (non-I/O) failures. */
static void md_fail(const char *what, const char *path) {
    int saved = errno;
    fprintf(stderr,"Disk-backed many-to-many failed: %s",what);
    if (path)
        fprintf(stderr," \"%s\"",path);
    if (saved)
        fprintf(stderr,": %s",strerror(saved));
    fprintf(stderr,MDRewriting ? "\nFiles already rewritten are complete; re-running finishes the set.\n"
                               : "\nNo files were changed.\n");
    fatal_exit();
}

static void *md_alloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p) {
        fprintf(stderr,"Disk-backed many-to-many: cannot allocate %zu bytes; try a smaller -M\n",size);
        fatal_exit();
    }
    return p;
}

#ifdef _WIN32
/* Create a file whose writes go straight to disk.  Ordinary cached writes are
 * held in RAM as dirty pages until the disk catches up; at the volumes this
 * mode writes (several times the input), that cache grows far beyond -M and
 * can exhaust physical memory.  Written-through pages are clean and can be
 * reclaimed immediately.  Returns a CRT descriptor, or -1 with errno set. */
static int md_open_win(const char *path, int temporary) {
    DWORD flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_SEQUENTIAL_SCAN;
    HANDLE handle;
    int fd;
    if (temporary)
        flags |= FILE_FLAG_DELETE_ON_CLOSE;
    handle = CreateFileA(path,GENERIC_READ | GENERIC_WRITE | (temporary ? DELETE : 0),
                         temporary ? FILE_SHARE_DELETE : 0,NULL,CREATE_NEW,flags,NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        errno = error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? EEXIST :
                error == ERROR_DISK_FULL ? ENOSPC :
                error == ERROR_PATH_NOT_FOUND || error == ERROR_FILE_NOT_FOUND ? ENOENT : EACCES;
        return -1;
    }
    fd = _open_osfhandle((intptr_t)handle,0);
    if (fd < 0) {
        CloseHandle(handle);
        errno = EMFILE;
    }
    return fd;
}
#endif

static uint64_t md_physical_memory(void) {
#ifdef _WIN32
    MEMORYSTATUSEX status;
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status))
        return status.ullTotalPhys;
#elif defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && size > 0)
        return (uint64_t)pages * (uint64_t)size;
#endif
    return UINT64_C(2) << 30;
}

/* Anonymous temporary file in TempPath, removed by the OS when closed. */
static FILE *md_temp(void) {
    char path[MDXMAXPATHLEN*2+96];
    FILE *f;
    uint64_t serial;
    possess(MDNameLock);
    serial = MDSerial++;
    release(MDNameLock);
    snprintf(path,sizeof(path),"%s/rling-many-%d-%"PRIu64".tmp",TempPath,getpid(),serial);
#ifdef _WIN32
    {
        int fd = md_open_win(path,1);
        f = fd >= 0 ? _fdopen(fd,"w+b") : NULL;
        if (!f && fd >= 0)
            _close(fd);
        if (f)
            setvbuf(f,NULL,_IONBF,0);
    }
#else
    {
        int fd = open(path,O_RDWR | O_CREAT | O_EXCL,0600);
        f = fd >= 0 ? fdopen(fd,"w+b") : NULL;
        if (fd >= 0)
            unlink(path);
        if (!f && fd >= 0)
            close(fd);
    }
#endif
    if (!f)
        md_fail("cannot create temporary file",path);
    return f;
}

/* Reserve space before the next temp file is created so DrivePool can place
   each partition using the pool's updated free-space balance. */
static void md_reserve_temp(FILE *f, uint64_t reserve) {
#ifdef _WIN32
    FILE_ALLOCATION_INFO allocation;
    HANDLE handle;
    if (!reserve)
        return;
    if (reserve > INT64_MAX) {
        errno = EFBIG;
        md_fail("temporary partition reservation is too large",NULL);
    }
    handle = (HANDLE)_get_osfhandle(_fileno(f));
    allocation.AllocationSize.QuadPart = (LONGLONG)reserve;
    if (!SetFileInformationByHandle(handle,FileAllocationInfo,&allocation,sizeof(allocation))) {
        errno = GetLastError() == ERROR_DISK_FULL ? ENOSPC : EIO;
        md_fail("cannot reserve space for temporary partition",TempPath);
    }
#else
    (void)f;
    (void)reserve;
#endif
}

/* Reserve 25% beyond the expected bytes, rounding up across partitions. */
static uint64_t md_partition_reservation(uint64_t bytes, uint64_t lines, uint64_t parts) {
    uint64_t expected;
    if (lines > (UINT64_MAX - bytes) / 12)
        expected = UINT64_MAX;
    else
        expected = bytes + lines * 12;
    if (expected != UINT64_MAX) {
        uint64_t extra = expected / 4 + (expected % 4 != 0);
        expected = extra > UINT64_MAX - expected ? UINT64_MAX : expected + extra;
    }
    return expected / parts + (expected % parts != 0);
}

static void md_out_init(struct MDOut *o, FILE *f, size_t cap) {
    o->f = f;
    o->cap = cap;
    o->len = 0;
    o->bytes = 0;
    o->buf = md_alloc(cap);
}

static void md_out_flush(struct MDOut *o) {
    if (o->len && fwrite(o->buf,1,o->len,o->f) != o->len)
        md_fail("cannot write temporary data (disk full?)",TempPath);
    o->len = 0;
}

static void md_out_put(struct MDOut *o, const void *data, size_t n) {
    if (n > o->cap - o->len) {
        md_out_flush(o);
        if (n > o->cap) {
            if (fwrite(data,1,n,o->f) != n)
                md_fail("cannot write temporary data (disk full?)",TempPath);
            o->bytes += n;
            return;
        }
    }
    memcpy(o->buf+o->len,data,n);
    o->len += n;
    o->bytes += n;
}

static void md_record_put(struct MDOut *o, const char *data, uint32_t len, uint64_t seq) {
    char header[12];
    memcpy(header,&len,4);
    memcpy(header+4,&seq,8);
    md_out_put(o,header,12);
    md_out_put(o,data,len);
}

static void md_in_init(struct MDIn *in, FILE *f) {
    in->f = f;
    in->cap = MD_IO_BUFFER;
    in->len = in->pos = 0;
    in->buf = md_alloc(in->cap);
}

/* Returns a pointer to n contiguous bytes, or NULL at a clean end of data. */
static char *md_in_need(struct MDIn *in, size_t n) {
    if (in->len - in->pos < n) {
        size_t have = in->len - in->pos;
        if (n > in->cap) {
            char *bigger = realloc(in->buf,n);
            if (!bigger)
                md_fail("cannot allocate a partition read buffer",NULL);
            in->buf = bigger;
            in->cap = n;
        }
        memmove(in->buf,in->buf+in->pos,have);
        in->len = have;
        in->pos = 0;
        while (in->len < n) {
            size_t got = fread(in->buf+in->len,1,in->cap-in->len,in->f);
            if (!got) {
                if (ferror(in->f))
                    md_fail("cannot read temporary data",TempPath);
                if (in->len)
                    md_fail("temporary data is truncated",TempPath);
                return NULL;
            }
            in->len += got;
        }
    }
    in->pos += n;
    return in->buf + in->pos - n;
}

/* Read the next record; returns 0 at end. */
static int md_record_get(struct MDIn *in, char **data, uint32_t *len, uint64_t *seq) {
    char *header = md_in_need(in,12);
    if (!header)
        return 0;
    memcpy(len,header,4);
    memcpy(seq,header+4,8);
    *data = md_in_need(in,*len);
    if (*len && !*data)
        md_fail("temporary data is truncated",TempPath);
    return 1;
}

/* Normalise a line exactly as hash_line_strip_cr/mystrcmp see it. */
static size_t md_normalise(const char *line, size_t len, char **out, char **scratch, size_t *scratchcap) {
    const unsigned char *src = (const unsigned char *)line, *end;
    size_t n = 0;
    if (!memchr(line,'\r',len)) {
        *out = (char *)line;
        return len;
    }
    if (len > *scratchcap) {
        free(*scratch);
        *scratch = md_alloc(len);
        *scratchcap = len;
    }
    end = src + len;
    while (src < end) {
        unsigned char c = *src++;
        if (c == '\r' && src < end)
            c = *src++;
        (*scratch)[n++] = (char)c;
    }
    *out = *scratch;
    return n;
}

struct MDReader {
    CRD *in;
    char *buf;
    size_t len, pos, cap;
    int eof;
    const char *why;
};

/* Returns 0 for compressed input when allow_skip is set, after marking it skipped. */
static int md_reader_open(struct MDReader *r, struct ManyFile *file, int allow_skip) {
    memset(r,0,sizeof(*r));
    if (!many_unchanged(file)) {
        errno = 0;
        r->why = "input changed during processing";
        return -1;
    }
    r->in = crd_open(file->path);
    if (!r->in) {
        r->why = "cannot read input";
        return -1;
    }
    r->in->recover_io = 1;
#ifdef _WIN32
    {
        BY_HANDLE_FILE_INFORMATION info;
        HANDLE handle = (HANDLE)_get_osfhandle(r->in->fd);
        if (!GetFileInformationByHandle(handle,&info) || info.nNumberOfLinks > 1) {
            errno = 0;
            r->why = "cannot identify input or input is hard-linked";
            return -1;
        }
        if ((((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow) != (uint64_t)file->original.st_size) {
            errno = 0;
            r->why = "input changed during processing";
            return -1;
        }
    }
#endif
    crd_detect(r->in);
    if (r->in->error) {
        errno = r->in->error;
        r->why = "cannot read input";
        return -1;
    }
    if (r->in->type != CRD_PLAIN) {
        if (allow_skip) {
            crd_close(r->in);
            r->in = NULL;
            return 0;
        }
        errno = 0;
        r->why = "input changed to compressed data";
        return -1;
    }
    r->cap = MD_READ_CHUNK;
    r->buf = md_alloc(r->cap);
    r->len = r->pos = 0;
    r->eof = 0;
    return 1;
}

static void md_reader_close(struct MDReader *r) {
    crd_close(r->in);
    free(r->buf);
    memset(r,0,sizeof(*r));
}

static int md_next_line(struct MDReader *r, char **line, size_t *len, int *newline) {
    size_t scanned = r->pos;
    for (;;) {
        char *nl = scanned < r->len ? memchr(r->buf+scanned,'\n',r->len-scanned) : NULL;
        size_t room;
        int got;
        if (nl) {
            *line = r->buf + r->pos;
            *len = (size_t)(nl - *line);
            *newline = 1;
            r->pos = (size_t)(nl - r->buf) + 1;
            return 1;
        }
        if (r->eof) {
            if (r->pos < r->len) {
                *line = r->buf + r->pos;
                *len = r->len - r->pos;
                *newline = 0;
                r->pos = r->len;
                return 1;
            }
            return 0;
        }
        if (r->pos) {
            memmove(r->buf,r->buf+r->pos,r->len-r->pos);
            r->len -= r->pos;
            r->pos = 0;
        }
        scanned = r->len;
        if (r->len == r->cap) {
            char *bigger;
            if (r->cap > (size_t)0xFFFFFFFF) {
                errno = 0;
                r->why = "a line is longer than 4GB";
                return -1;
            }
            bigger = realloc(r->buf,r->cap*2);
            if (!bigger)
                md_fail("cannot allocate a line buffer",NULL);
            r->buf = bigger;
            r->cap *= 2;
        }
        room = r->cap - r->len;
        if (room > (1u << 30))
            room = 1u << 30;
        got = crd_read(r->in,r->buf+r->len,room);
        if (got < 0) {
            r->why = "cannot read input";
            return -1;
        }
        if (got <= 0)
            r->eof = 1;
        else
            r->len += (size_t)got;
    }
}

/* ---- pass 2: deduplicate one partition ---------------------------------- */

/* Failed reads may already have emitted records. Never let those records
   become the keeper of a line removed from another file. */
static int md_excluded(struct MDState *st, uint64_t seq) {
    size_t lo = 0, hi = st->nexcluded;
    while (lo < hi) {
        size_t mid = lo + (hi-lo)/2;
        if (seq < st->excluded[mid].start)
            hi = mid;
        else if (seq >= st->excluded[mid].end)
            lo = mid+1;
        else
            return 1;
    }
    return 0;
}

static int md_u64_compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void md_add_segment(struct MDState *st, FILE *f, uint64_t offset, uint64_t count) {
    possess(st->mutex);
    if (st->nsegments == st->capsegments) {
        size_t cap = st->capsegments ? st->capsegments*2 : 256;
        struct MDSegment *bigger = realloc(st->segments,cap*sizeof(*bigger));
        if (!bigger)
            md_fail("cannot allocate the drop list index",NULL);
        st->segments = bigger;
        st->capsegments = cap;
    }
    st->segments[st->nsegments].f = f;
    st->segments[st->nsegments].offset = offset;
    st->segments[st->nsegments++].count = count;
    st->duplicates += count;
    release(st->mutex);
}

static int md_grow_table(uint64_t **slots, uint64_t *mask, const char *arena) {
    uint64_t newmask = (*mask << 1) | 1, i;
    uint64_t *bigger = calloc((size_t)(newmask+1),sizeof(uint64_t));
    if (!bigger)
        return 0;
    for (i=0; i<=*mask; i++) {
        uint64_t entry = (*slots)[i], offset, h, slot;
        uint32_t len;
        if (!entry)
            continue;
        offset = (entry & MD_OFFSET_MASK) - 1;
        memcpy(&len,arena+offset,4);
        h = XXH3_64bits(arena+offset+12,len);
        for (slot = h & newmask; bigger[slot]; slot = (slot+1) & newmask)
            ;
        bigger[slot] = entry;
    }
    free(*slots);
    *slots = bigger;
    *mask = newmask;
    return 1;
}

/* Returns 1 when done, 0 when the partition must be split.
 *
 * Records can arrive in any order (files are partitioned concurrently), so the
 * smallest sequence number - the oldest file, then the earliest line - is kept
 * and every other copy is dropped.  Drops are sorted in memory-bounded chunks,
 * each written as one sorted segment for the pass-3 merge. */
static int md_dedupe(struct MDWorker *w, FILE *part, int level) {
    struct MDState *st = w->state;
    struct MDIn in;
    uint64_t mask = 1023, used = 0, arenalen = 0, arenacap = 1 << 20;
    uint64_t *slots = calloc((size_t)(mask+1),sizeof(uint64_t));
    char *arena = malloc((size_t)arenacap), *data;
    uint64_t seq, start, count = 0, budget, seen = 0, reported = 0;
    uint64_t *drops;
    size_t ndrops = 0, dropcap, nlocal = 0, caplocal = 16, i;
    struct MDSegment *local;
    uint32_t len;
    int unlimited = level >= MD_MAX_LEVEL, fits = 1;

    dropcap = (size_t)(st->worker_budget / 8 / sizeof(uint64_t));
    if (dropcap < 65536)
        dropcap = 65536;
    budget = st->worker_budget > dropcap * 8 ? st->worker_budget - dropcap * 8 : 0;
    drops = malloc(dropcap * sizeof(uint64_t));
    local = malloc(caplocal * sizeof(*local));
    if (!slots || !arena || !drops || !local)
        md_fail("cannot allocate a partition table",NULL);
    md_out_flush(&w->drops);
    start = md_tell(w->drops.f);
    rewind(part);
    md_in_init(&in,part);
    for (;;) {
        int more = md_record_get(&in,&data,&len,&seq);
        uint64_t h, tag, slot, entry;
        int duplicate = 0;
        if (more) {
            seen += 12 + (uint64_t)len;
            if (seen - reported >= MD_PROGRESS_CHUNK) {
                md_progress_add(st,(int64_t)(seen - reported),0);
                reported = seen;
            }
        }
        if (!more || ndrops == dropcap) {
            if (ndrops) {
                uint64_t offset;
                qsort(drops,ndrops,sizeof(*drops),md_u64_compare);
                md_out_flush(&w->drops);
                offset = md_tell(w->drops.f);
                md_out_put(&w->drops,drops,ndrops*sizeof(*drops));
                if (nlocal == caplocal) {
                    struct MDSegment *bigger = realloc(local,caplocal*2*sizeof(*local));
                    if (!bigger)
                        md_fail("cannot allocate the drop list index",NULL);
                    local = bigger;
                    caplocal *= 2;
                }
                local[nlocal].f = w->drops.f;
                local[nlocal].offset = offset;
                local[nlocal++].count = ndrops;
                ndrops = 0;
            }
            if (!more)
                break;
        }
        if (st->nexcluded && md_excluded(st,seq))
            continue;
        h = XXH3_64bits(data,len);
        tag = h >> MD_OFFSET_BITS;
        for (slot = h & mask; (entry = slots[slot]); slot = (slot+1) & mask) {
            uint64_t offset;
            uint32_t have;
            if ((entry >> MD_OFFSET_BITS) != tag)
                continue;
            offset = (entry & MD_OFFSET_MASK) - 1;
            memcpy(&have,arena+offset,4);
            if (have == len && !memcmp(arena+offset+12,data,len)) {
                uint64_t kept;
                memcpy(&kept,arena+offset+4,8);
                if (seq < kept) {
                    memcpy(arena+offset+4,&seq,8);
                    seq = kept;
                }
                duplicate = 1;
                break;
            }
        }
        if (duplicate) {
            drops[ndrops++] = seq;
            count++;
            continue;
        }
        if (arenalen + 12 + len > arenacap) {
            uint64_t want = arenacap;
            char *bigger;
            while (arenalen + 12 + len > want)
                want *= 2;
            if (want > MD_OFFSET_MASK) {
                errno = 0;
                md_fail("a partition has more than 1TB of distinct lines",NULL);
            }
            if (!unlimited && want + (mask+1)*8 > budget) {
                fits = 0;
                break;
            }
            bigger = realloc(arena,(size_t)want);
            if (!bigger) {
                if (unlimited)
                    md_fail("out of memory deduplicating a partition",NULL);
                fits = 0;
                break;
            }
            arena = bigger;
            arenacap = want;
        }
        memcpy(arena+arenalen,&len,4);
        memcpy(arena+arenalen+4,&seq,8);
        memcpy(arena+arenalen+12,data,len);
        slots[slot] = (tag << MD_OFFSET_BITS) | (arenalen + 1);
        arenalen += 12 + (uint64_t)len;
        if (++used * 4 > (mask+1) * 3) {
            if ((!unlimited && arenacap + (mask+1)*24 > budget) ||
                !md_grow_table(&slots,&mask,arena)) {
                if (unlimited)
                    md_fail("out of memory deduplicating a partition",NULL);
                fits = 0;
                break;
            }
        }
    }
    free(slots);
    free(arena);
    free(drops);
    free(in.buf);
    if (!fits) {
        /* Discard this partition's partial drops; they will be redone. */
        md_progress_add(st,-(int64_t)reported,0);
        free(local);
        w->drops.len = 0;
        if (md_seek(w->drops.f,start))
            md_fail("cannot rewind a drop list",TempPath);
        return 0;
    }
    md_progress_add(st,(int64_t)(seen - reported),0);
    md_out_flush(&w->drops);
    for (i=0; i<nlocal; i++)
        md_add_segment(st,local[i].f,local[i].offset,local[i].count);
    free(local);
    (void)count;
    return 1;
}

static void md_process(struct MDWorker *w, FILE *part, uint64_t bytes, int level) {
    struct MDOut children[MD_SPLIT_FANOUT];
    struct MDIn in;
    char *data;
    uint32_t len;
    uint64_t seq;
    int i;

    if (md_dedupe(w,part,level)) {
        fclose(part);
        return;
    }
    possess(w->state->mutex);
    if (!w->state->warned || MDVerbose)
        fprintf(stderr,"%sA %"PRIu64"-byte partition exceeds the per-worker budget; splitting it\n",
                w->state->progress.shown && !ManyVerbose ? "\n" : "",bytes);
    w->state->warned = 1;
    release(w->state->mutex);
    for (i=0; i<MD_SPLIT_FANOUT; i++) {
        FILE *child = md_temp();
        md_reserve_temp(child,md_partition_reservation(bytes,0,MD_SPLIT_FANOUT));
        md_out_init(&children[i],child,MD_IO_BUFFER/4);
    }
    rewind(part);
    md_in_init(&in,part);
    while (md_record_get(&in,&data,&len,&seq)) {
        uint64_t h = XXH3_64bits_withSeed(data,len,(uint64_t)level+1);
        md_record_put(&children[(h >> 32) % MD_SPLIT_FANOUT],data,len,seq);
    }
    free(in.buf);
    fclose(part);
    for (i=0; i<MD_SPLIT_FANOUT; i++) {
        md_out_flush(&children[i]);
        free(children[i].buf);
        if (fflush(children[i].f))
            md_fail("cannot write temporary data (disk full?)",TempPath);
    }
    for (i=0; i<MD_SPLIT_FANOUT; i++)
        md_process(w,children[i].f,children[i].bytes,level+1);
}

static void md_worker(void *payload) {
    struct MDWorker *w = payload;
    struct MDState *st = w->state;
    for (;;) {
        struct MDPart part;
        possess(st->mutex);
        if (st->next_part >= st->nparts) {
            release(st->mutex);
            break;
        }
        part = st->parts[st->next_part++];
        release(st->mutex);
        md_process(w,part.f,part.bytes,0);
        md_progress_add(st,0,1);
    }
    md_out_flush(&w->drops);
    if (fflush(w->drops.f))
        md_fail("cannot write temporary data (disk full?)",TempPath);
}

/* ---- pass 3: merge sorted drop segments --------------------------------- */

struct MDCursor {
    FILE *f;
    uint64_t offset, left, current;
    uint64_t *buf;
    size_t n, pos, cap;
};

struct MDMerge {
    struct MDCursor *cursors;
    size_t *heap, size;
};

static int md_cursor_advance(struct MDCursor *c) {
    if (c->pos == c->n) {
        size_t want = c->left < c->cap ? (size_t)c->left : c->cap;
        if (!want)
            return 0;
        if (md_seek(c->f,c->offset) || fread(c->buf,8,want,c->f) != want)
            md_fail("cannot read a drop list",TempPath);
        c->offset += (uint64_t)want * 8;
        c->left -= want;
        c->n = want;
        c->pos = 0;
    }
    c->current = c->buf[c->pos++];
    return 1;
}

static void md_sift(struct MDMerge *m, size_t i) {
    for (;;) {
        size_t smallest = i, l = 2*i+1, r = l+1, t;
        if (l < m->size && m->cursors[m->heap[l]].current < m->cursors[m->heap[smallest]].current)
            smallest = l;
        if (r < m->size && m->cursors[m->heap[r]].current < m->cursors[m->heap[smallest]].current)
            smallest = r;
        if (smallest == i)
            return;
        t = m->heap[i];
        m->heap[i] = m->heap[smallest];
        m->heap[smallest] = t;
        i = smallest;
    }
}

static void md_merge_init(struct MDMerge *m, struct MDState *st, uint64_t budget) {
    size_t i, cap = 1 << 17;
    if (st->nsegments) {
        uint64_t each = budget / 4 / st->nsegments / 8;
        if (each < 512)
            each = 512;
        if (each < cap)
            cap = (size_t)each;
    }
    m->cursors = md_alloc(st->nsegments * sizeof(*m->cursors));
    m->heap = md_alloc(st->nsegments * sizeof(*m->heap));
    m->size = 0;
    for (i=0; i<st->nsegments; i++) {
        struct MDCursor *c = &m->cursors[i];
        c->f = st->segments[i].f;
        c->offset = st->segments[i].offset;
        c->left = st->segments[i].count;
        c->cap = cap;
        c->n = c->pos = 0;
        c->buf = md_alloc(cap * 8);
        if (md_cursor_advance(c))
            m->heap[m->size++] = i;
    }
    for (i=m->size; i-- > 0; )
        md_sift(m,i);
}

static uint64_t md_merge_peek(struct MDMerge *m) {
    return m->size ? m->cursors[m->heap[0]].current : UINT64_MAX;
}

static void md_merge_pop(struct MDMerge *m) {
    if (!md_cursor_advance(&m->cursors[m->heap[0]]))
        m->heap[0] = m->heap[--m->size];
    md_sift(m,0);
}

/* ---- pass 3: rewrite files ---------------------------------------------- */

static FILE *md_stage_open(struct ManyFile *file, int *fdout) {
    int fd;
    FILE *output;
    if ((fd = many_create_staging(file,1)) < 0)
        return NULL;
    output = fdopen(fd,"wb");
    if (!output) {
        int saved = errno;
        close(fd);
        unlink(file->temporary);
        errno = saved;
        return NULL;
    }
#ifdef _WIN32
    setvbuf(output,NULL,_IONBF,0);
#endif
    *fdout = fd;
    return output;
}

/* Rewrites one file without its dropped lines (drops: this file's sequence
   numbers to drop, ascending).  Run by the -j rewrite threads; returns 1 if
   the file was rewritten. */
static int md_rewrite(struct ManyFile *file, const uint64_t *drops, size_t ndrops) {
    struct MDReader reader;
    struct MDOut out;
    FILE *output = NULL;
    char *line;
    size_t len, d = 0;
    int newline, fd, more, saved;
    const char *why = "cannot read input";
    uint64_t seq = file->start, kept = 0;

    file->lines_in = file->end - file->start;
    file->lines_kept = file->lines_in;
    file->bytes_out = (uint64_t)file->original.st_size;
    if (file->failed || file->skipped)
        return 0;
    memset(&reader,0,sizeof(reader));
    memset(&out,0,sizeof(out));
    if (!file->rewrite && !ndrops) {
        if (!many_unchanged(file)) {
            errno = 0;
            why = "input changed during processing";
            goto failed;
        }
        if (MDVerbose)
            fprintf(stderr,"Unchanged \"%s\"\n",file->path);
        return 0;
    }
    if (md_reader_open(&reader,file,0) < 0) {
        why = reader.why;
        goto failed;
    }
    output = md_stage_open(file,&fd);
    if (!output) {
        why = "cannot create staged output";
        goto failed;
    }
    file->bytes_out = 0;
    out.f = output;
    out.cap = MD_READ_CHUNK;
    out.len = 0;
    out.buf = md_alloc(out.cap);
    while ((more = md_next_line(&reader,&line,&len,&newline)) > 0) {
        if (seq >= file->end) {
            errno = 0;
            why = "input changed during processing";
            goto failed;
        }
        if (d < ndrops && drops[d] == seq) {
            d++;
        } else {
            if (len && line[len-1] == '\r')
                len--;
            if (len + 1 > out.cap - out.len) {
                if (out.len && fwrite(out.buf,1,out.len,output) != out.len)
                    goto write_failed;
                out.len = 0;
            }
            if (len + 1 > out.cap) {
                if (fwrite(line,1,len,output) != len || fputc('\n',output) == EOF)
                    goto write_failed;
            } else {
                memcpy(out.buf+out.len,line,len);
                out.len += len;
                out.buf[out.len++] = '\n';
            }
            file->bytes_out += len+1;
            kept++;
        }
        seq++;
    }
    if (more < 0) {
        why = reader.why;
        goto failed;
    }
    md_reader_close(&reader);
    if (out.len && fwrite(out.buf,1,out.len,output) != out.len)
        goto write_failed;
    if (seq != file->end || d != ndrops) {
        errno = 0;
        why = "input changed during processing";
        goto failed;
    }
#ifndef _WIN32
    if (fchmod(fd,file->original.st_mode & 0777))
        goto write_failed;
#endif
    if (fflush(output) || many_restore_times_fd(file,fd,file->temporary))
        goto write_failed;
    if (fclose(output)) {
        output = NULL;
        goto write_failed;
    }
    output = NULL;
    if (!many_unchanged(file)) {
        errno = 0;
        why = "input changed during processing";
        goto failed;
    }
    if (many_commit_staging(file)) {
        why = "cannot replace original (original left unchanged)";
        goto failed;
    }
    md_reader_close(&reader);
    free(out.buf);
    file->lines_kept = kept;
    if (MDVerbose)
        fprintf(stderr,"Rewrote \"%s\": kept %"PRIu64" of %"PRIu64" lines\n",
            file->path,kept,file->end-file->start);
    return 1;
write_failed:
    why = "cannot finish staged output (original left unchanged)";
failed:
    saved = errno;
    if (output)
        fclose(output);
    md_reader_close(&reader);
    free(out.buf);
    if (file->temporary)
        unlink(file->temporary);
    file->lines_kept = file->lines_in;
    file->bytes_out = (uint64_t)file->original.st_size;
    many_file_error(file,file->path,why,saved);
    return 0;
}

/* Pass 3 runs the per-file work on -j threads: the main thread merges the
 * drop lists in file order and queues each file with its own drops.  "room"
 * bounds the queue (one unit per file plus one per 64KB of drops). */
#define MD_ROOM_UNIT 65536

struct MDJob {
    struct MDJob *next;
    struct ManyFile *file;   /* NULL: no more work */
    uint64_t *drops;
    size_t ndrops;
    long cost;
};

struct MDRewriteQueue {
    struct MDJob *head, *tail;
    lock *items;     /* value: jobs queued; also guards head/tail */
    lock *room;      /* value: free units */
    lock *mutex;     /* progress and counters */
    struct ManyProgress progress;
    uint64_t rewritten;
};

static void md_queue_push(struct MDRewriteQueue *q, struct MDJob *job) {
    possess(q->room);
    wait_for(q->room,TO_BE_MORE_THAN,job->cost-1);
    twist(q->room,BY,-job->cost);
    possess(q->items);
    job->next = NULL;
    if (q->tail)
        q->tail->next = job;
    else
        q->head = job;
    q->tail = job;
    twist(q->items,BY,1);
}

static void md_rewrite_worker(void *payload) {
    struct MDRewriteQueue *q = payload;
    for (;;) {
        struct MDJob *job;
        int done;
        possess(q->items);
        wait_for(q->items,NOT_TO_BE,0);
        job = q->head;
        q->head = job->next;
        if (!q->head)
            q->tail = NULL;
        twist(q->items,BY,-1);
        if (!job->file) {
            free(job);
            return;
        }
        done = md_rewrite(job->file,job->drops,job->ndrops);
        possess(q->mutex);
        q->rewritten += (uint64_t)done;
        many_progress_step(&q->progress,job->file);
        release(q->mutex);
        possess(q->room);
        twist(q->room,BY,job->cost);
        free(job->drops);
        free(job);
    }
}

static void md_rewrite_all(struct ManyFiles *set, struct MDMerge *merge, int jobs, uint64_t budget) {
    struct MDRewriteQueue q;
    thread **pool;
    long capacity;
    size_t i;
    int t;
    uint64_t units = budget / 4 / MD_ROOM_UNIT + (uint64_t)jobs * 16;
    if (units > 0x7FFFFFFF)
        units = 0x7FFFFFFF;
    capacity = (long)units;
    memset(&q,0,sizeof(q));
    q.items = new_lock(0);
    q.room = new_lock(capacity);
    q.mutex = new_lock(0);
    if (!q.items || !q.room || !q.mutex)
        md_fail("cannot create locks",NULL);
    pool = md_alloc((size_t)jobs * sizeof(*pool));
    many_progress_start(&q.progress,"Rewriting   ",set);
    for (t=0; t<jobs; t++)
        pool[t] = launch(md_rewrite_worker,&q);
    for (i=0; i<set->count; i++) {
        struct ManyFile *file = &set->files[i];
        struct MDJob *job = md_alloc(sizeof(*job));
        size_t cap = 0;
        uint64_t cost;
        if (md_merge_peek(merge) < file->start) {
            errno = 0;
            md_fail("drop lists did not match the inputs",NULL);
        }
        job->file = file;
        job->drops = NULL;
        job->ndrops = 0;
        while (md_merge_peek(merge) < file->end) {
            if (job->ndrops == cap) {
                uint64_t *bigger;
                cap = cap ? cap*2 : 16;
                bigger = realloc(job->drops,cap*sizeof(*bigger));
                if (!bigger)
                    md_fail("cannot allocate a drop list",NULL);
                job->drops = bigger;
            }
            job->drops[job->ndrops++] = md_merge_peek(merge);
            md_merge_pop(merge);
        }
        cost = 1 + (uint64_t)job->ndrops * 8 / MD_ROOM_UNIT;
        job->cost = cost > (uint64_t)capacity ? capacity : (long)cost;
        md_queue_push(&q,job);
    }
    for (t=0; t<jobs; t++) {
        struct MDJob *stop = md_alloc(sizeof(*stop));
        memset(stop,0,sizeof(*stop));
        md_queue_push(&q,stop);
    }
    for (t=0; t<jobs; t++)
        join(pool[t]);
    many_progress_end(&q.progress);
    free(pool);
    free_lock(q.items);
    free_lock(q.room);
    free_lock(q.mutex);
}

/* ---- pass 1: partition files concurrently -------------------------------- */

/* A line's sequence number is its file's start plus its line number within
 * the file.  Files are given consecutive ranges in age order, each as long as
 * the file's size (a file of N bytes has at most N lines), so numbers follow
 * file order however the files are read, for any number of files. */

struct MDPass1 {
    struct ManyFiles *set;
    size_t *order, next, done;
    lock *mutex;
    struct MDOut *outs;
    lock **locks;
    int nparts;
    size_t localcap;
    struct ManyProgress progress;
};

static void md_local_flush(struct MDPass1 *p, int part, char *buf, size_t *len) {
    if (!*len)
        return;
    possess(p->locks[part]);
    md_out_put(&p->outs[part],buf,*len);
    release(p->locks[part]);
    *len = 0;
}

static void md_partition_worker(void *payload) {
    struct MDPass1 *p = payload;
    char **local = md_alloc((size_t)p->nparts * sizeof(*local));
    size_t *used = calloc((size_t)p->nparts,sizeof(*used));
    char *scratch = NULL;
    size_t scratchcap = 0;
    int t;
    if (!used)
        md_fail("cannot allocate partition buffers",NULL);
    for (t=0; t<p->nparts; t++)
        local[t] = md_alloc(p->localcap);
    for (;;) {
        struct ManyFile *file;
        struct MDReader reader;
        char *line, *key;
        size_t len, keylen, done;
        int newline, opened, more = 0;
        const char *why = NULL;
        uint64_t seq;
        possess(p->mutex);
        if (p->next >= p->set->count) {
            release(p->mutex);
            break;
        }
        file = &p->set->files[p->order[p->next++]];
        if (MDVerbose)
            fprintf(stderr,"Partitioning \"%s\"\n",file->path);
        release(p->mutex);
        opened = md_reader_open(&reader,file,1);
        if (opened <= 0) {
            if (opened < 0)
                many_file_error(file,file->path,reader.why,errno);
            md_reader_close(&reader);
            possess(p->mutex);
            if (!opened)
                many_skip(file);
            ++p->done;
            many_progress_step(&p->progress,file);
            release(p->mutex);
            continue;
        }
        seq = file->start;
        while ((more = md_next_line(&reader,&line,&len,&newline)) > 0) {
            uint64_t h;
            int part;
            (void)newline;
            if (len && line[len-1] == '\r')
                len--;
            if (len > 0xFFFFFFF0u) {
                errno = 0;
                why = "a line is longer than 4GB";
                break;
            }
            if (seq - file->start >= (uint64_t)file->original.st_size) {
                errno = 0;
                why = "input changed during processing";
                break;
            }
            keylen = md_normalise(line,len,&key,&scratch,&scratchcap);
            h = XXH3_64bits(key,keylen);
            part = (int)((h >> 32) % (uint64_t)p->nparts);
            if (12 + keylen > p->localcap - used[part])
                md_local_flush(p,part,local[part],&used[part]);
            if (12 + keylen > p->localcap) {
                possess(p->locks[part]);
                md_record_put(&p->outs[part],key,(uint32_t)keylen,seq);
                release(p->locks[part]);
            } else {
                uint32_t len32 = (uint32_t)keylen;
                memcpy(local[part]+used[part],&len32,4);
                memcpy(local[part]+used[part]+4,&seq,8);
                memcpy(local[part]+used[part]+12,key,keylen);
                used[part] += 12 + keylen;
            }
            seq++;
        }
        if (more < 0)
            why = reader.why;
        if (!why && !many_unchanged(file)) {
            errno = 0;
            why = "input changed during processing";
        }
        if (why)
            many_file_error(file,file->path,why,errno);
        md_reader_close(&reader);
        file->end = seq;
        possess(p->mutex);
        done = ++p->done;
        if (MDVerbose)
            fprintf(stderr,"Finished partitioning %zu/%zu: \"%s\"\n",done,p->set->count,file->path);
        many_progress_step(&p->progress,file);
        release(p->mutex);
    }
    for (t=0; t<p->nparts; t++) {
        md_local_flush(p,t,local[t],&used[t]);
        free(local[t]);
    }
    free(local);
    free(used);
    free(scratch);
}

/* ---- driver ------------------------------------------------------------- */

static void many_disk(struct ManyFiles *set, uint64_t budget, uint64_t estimated_lines,
                      int threads, int jobs, int verbose) {
    struct MDState st;
    struct MDOut *outs;
    struct MDWorker *workers;
    struct MDMerge merge;
    struct MDPass1 pass1;
    thread **pool;
    size_t i;
    uint64_t total = 0, lines = 0, kept = 0, bufsize, partbytes = 0, partition_reserve;
    int nparts, t;

    memset(&st,0,sizeof(st));
    MDVerbose = verbose;
    MDNameLock = new_lock(0);
    st.mutex = new_lock(0);
    if (!MDNameLock || !st.mutex)
        md_fail("cannot create locks",NULL);
#ifdef _WIN32
    _setmaxstdio(2048);
#endif
    if (!budget) {
        budget = md_physical_memory() / 2;
        if (budget < (UINT64_C(256) << 20))
            budget = UINT64_C(256) << 20;
    }
    if (threads > MD_MAX_WORKERS)
        threads = MD_MAX_WORKERS;
    while (threads > 1 && budget / 2 / threads < (UINT64_C(64) << 20))
        threads--;
    if (threads < 1)
        threads = 1;
    st.worker_budget = budget / 2 / threads;
    for (i=0; i<set->count; i++)
        total += (uint64_t)set->files[i].original.st_size;
    nparts = (int)((total * 3 + st.worker_budget - 1) / st.worker_budget);
    if (nparts < threads)
        nparts = threads;
    if (nparts > MD_MAX_PARTS)
        nparts = MD_MAX_PARTS;
    if (nparts < 1)
        nparts = 1;
    if (jobs < 1)
        jobs = 1;
    if ((size_t)jobs > set->count)
        jobs = (int)set->count;

    /* Half the budget buffers partition output: a quarter shared, a quarter
       split between the readers' local staging buffers. */
    bufsize = budget / 4 / (uint64_t)nparts;
    if (bufsize > MD_READ_CHUNK)
        bufsize = MD_READ_CHUNK;
    if (bufsize < 64*1024)
        bufsize = 64*1024;
    pass1.localcap = (size_t)(budget / 4 / (uint64_t)jobs / (uint64_t)nparts);
    if (pass1.localcap > 1024*1024)
        pass1.localcap = 1024*1024;
    if (pass1.localcap < 16*1024)
        pass1.localcap = 16*1024;
    partition_reserve = md_partition_reservation(total,estimated_lines,(uint64_t)nparts);

    fprintf(stderr,"Disk-backed many-to-many: %zu files, %"PRIu64" bytes, memory budget %"PRIu64
                   " bytes, %d partitions, %d readers, %d workers\n",
            set->count,total,budget,nparts,jobs,threads);
    fprintf(stderr,"Temporary directory \"%s\" may need up to %"PRIu64" bytes free, plus room\n"
                   "beside the inputs for up to %d rewritten copies at a time\n",TempPath,total*3,jobs);
#ifdef _WIN32
    fprintf(stderr,"Reserving about %"PRIu64" bytes per partition file (including 25%% headroom)\n",
            partition_reserve);
#endif

    /* Pass 1 */
    outs = md_alloc((size_t)nparts * sizeof(*outs));
    pass1.locks = md_alloc((size_t)nparts * sizeof(*pass1.locks));
    for (t=0; t<nparts; t++) {
        FILE *part = md_temp();
        md_reserve_temp(part,partition_reserve);
        md_out_init(&outs[t],part,(size_t)bufsize);
        pass1.locks[t] = new_lock(0);
        if (!pass1.locks[t])
            md_fail("cannot create locks",NULL);
    }
    {
        uint64_t next = 0;
        for (i=0; i<set->count; i++) {
            set->files[i].start = set->files[i].end = next;
            next += (uint64_t)set->files[i].original.st_size + 1;
        }
    }
    pass1.set = set;
    pass1.outs = outs;
    pass1.nparts = nparts;
    pass1.next = pass1.done = 0;
    pass1.mutex = st.mutex;
    pass1.order = md_alloc(set->count * sizeof(*pass1.order));
    for (i=0; i<set->count; i++)
        pass1.order[i] = i;
    ManyIdentityFiles = set->files;
    many_sort(pass1.order,set->count,sizeof(*pass1.order),many_size_descending);
    pool = md_alloc((size_t)jobs * sizeof(*pool));
    many_progress_start(&pass1.progress,"Partitioning",set);
    for (t=0; t<jobs; t++)
        pool[t] = launch(md_partition_worker,&pass1);
    for (t=0; t<jobs; t++)
        join(pool[t]);
    many_progress_end(&pass1.progress);
    free(pool);
    free(pass1.order);
    for (t=0; t<nparts; t++)
        free_lock(pass1.locks[t]);
    free(pass1.locks);
    /* Skipped files produced no records; their sequence ranges stay unused. */
    /* Keep failed ranges until pass 2 has filtered any partial records. */
    for (i=0; i<set->count; i++)
        if (set->files[i].failed || set->files[i].skipped)
            st.nexcluded++;
    st.excluded = md_alloc(st.nexcluded*sizeof(*st.excluded));
    {
        size_t e = 0;
        for (i=0; i<set->count; i++)
            if (set->files[i].failed || set->files[i].skipped) {
                st.excluded[e].start = set->files[i].start;
                st.excluded[e++].end = set->files[i].start +
                                      (uint64_t)set->files[i].original.st_size + 1;
            }
    }
    for (i=0; i<set->count; i++)
        if (!set->files[i].failed && !set->files[i].skipped)
            lines += set->files[i].end - set->files[i].start;
    st.parts = md_alloc((size_t)nparts * sizeof(*st.parts));
    st.nparts = (size_t)nparts;
    for (t=0; t<nparts; t++) {
        md_out_flush(&outs[t]);
        free(outs[t].buf);
        if (fflush(outs[t].f))
            md_fail("cannot write temporary data (disk full?)",TempPath);
        st.parts[t].f = outs[t].f;
        st.parts[t].bytes = outs[t].bytes;
        partbytes += outs[t].bytes;
    }
    free(outs);
    fprintf(stderr,"Partitioned %"PRIu64" lines (%"PRIu64" temporary bytes)\n",lines,partbytes);

    /* Pass 2 */
    workers = md_alloc((size_t)threads * sizeof(*workers));
    pool = md_alloc((size_t)threads * sizeof(*pool));
    for (t=0; t<threads; t++) {
        workers[t].state = &st;
        md_out_init(&workers[t].drops,md_temp(),MD_IO_BUFFER);
    }
    many_progress_start_units(&st.progress,"Deduplicating","partitions",st.nparts,partbytes);
    for (t=0; t<threads; t++)
        pool[t] = launch(md_worker,&workers[t]);
    for (t=0; t<threads; t++)
        join(pool[t]);
    many_progress_end(&st.progress);
    free(pool);
    fprintf(stderr,"Found %"PRIu64" duplicate lines across all files\n",st.duplicates);

    /* Pass 3 */
    md_merge_init(&merge,&st,budget);
    many_cleanup_begin(set,jobs);
    MDRewriting = 1;
    md_rewrite_all(set,&merge,jobs,budget);
    for (i=0; i<set->count; i++)
        kept += set->files[i].lines_kept;
    if (merge.size) {
        errno = 0;
        md_fail("drop lists did not match the inputs",NULL);
    }
    for (i=0; i<st.nsegments; i++)
        free(merge.cursors[i].buf);
    free(merge.cursors);
    free(merge.heap);
    for (t=0; t<threads; t++) {
        fclose(workers[t].drops.f);
        free(workers[t].drops.buf);
    }
    free(workers);
    free(st.parts);
    free(st.excluded);
    free(st.segments);
    free_lock(st.mutex);
    Write_global = kept;
    many_cleanup_end();
    many_free_temporaries(set);
    many_drop_skipped(set);
    many_report(set);
    for (i=0; i<set->count; i++)
        free(set->files[i].path);
    free(set->files);
}

#endif
