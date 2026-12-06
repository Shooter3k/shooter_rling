#ifndef RLING_MANY_H
#define RLING_MANY_H

#ifndef _WIN32
#include <glob.h>
#include <dirent.h>
#include <signal.h>
#ifndef __linux__
#include <utime.h>
#endif
#endif

struct ManyFile {
    char *path;
    char *temporary;    /* staging file this run created; published only once it exists */
    int replaced;       /* temporary has been renamed over path */
    int failed_step;    /* overwrite failure: 1 write, 2 input changed, 3 open */
    int failed;         /* reported per-file error; leave this input alone */
    struct stat original;
    uint64_t start, end;
    int append_newline;
    int rewrite;
    int skipped;    /* compressed: left untouched and reported */
    uint64_t volume, identity, identity_high;
    uint64_t age;   /* creation time on Windows, modification time elsewhere */
    uint64_t lines_in, lines_kept, bytes_out;
    uint64_t sl_first, sl_end;  /* this file's range of Sortlist (in-memory mode) */
#ifdef _WIN32
    FILETIME created, accessed, modified;
#endif

};

struct ManyFiles {
    struct ManyFile *files;
    size_t count, capacity;
};

/* -v prints a line per file; otherwise phases show a single progress bar. */
static int ManyVerbose;
/* --write-through: wait until each replacement is on disk (slower, safer
   against power loss).  --stage-all: stage and verify every result before
   replacing any original; by default each file is replaced as soon as its
   own result is written. */
static int ManyWriteThrough, ManyStageAll;
static size_t ManyFailedCount;
static lock *ManyErrorLock;
static FILE *ManyErrorLog;
static char ManyErrorPath[80];

/* File errors are recoverable; resource/index failures still use fatal_exit. */
static void many_file_error(struct ManyFile *file, const char *path, const char *why, int error) {
    possess(ManyErrorLock);
    if (!file || !file->failed) {
        if (file)
            file->failed = 1;
        ManyFailedCount++;
        if (!ManyErrorLog && !ManyErrorPath[0]) {
            int fd;
            snprintf(ManyErrorPath,sizeof(ManyErrorPath),"rling-errors-%d.log",getpid());
            fd = open(ManyErrorPath,O_WRONLY | O_CREAT | O_EXCL,0600);
            if (fd >= 0) {
                ManyErrorLog = fdopen(fd,"w");
                if (!ManyErrorLog)
                    close(fd);
            }
        }
        fprintf(stderr,"\nSkipping \"%s\": %s%s%s; continuing\n",
                path,why,error ? ": " : "",error ? strerror(error) : "");
        if (ManyErrorLog) {
            fprintf(ManyErrorLog,"%s\t%s%s%s\n",path,why,error ? ": " : "",
                    error ? strerror(error) : "");
            fflush(ManyErrorLog);
        }
    }
    release(ManyErrorLock);
}

static void many_error_report(void) {
    if (!ManyFailedCount)
        return;
    fprintf(stderr,"  File/directory errors:    %s (run continued; exit status 3)\n",commify(ManyFailedCount));
    if (ManyErrorLog)
        fprintf(stderr,"  Error log:                %s\n",ManyErrorPath);
    else
        fprintf(stderr,"  Error log unavailable; see the errors printed above.\n");
}

/* ---- staging-file cleanup ------------------------------------------------
 * Results are staged as "<file>.rling-<pid>-<n>.tmp".  An interrupt (Ctrl+C,
 * Ctrl+Break, closing the console, logoff or shutdown; SIGINT, SIGTERM or
 * SIGHUP elsewhere) removes the staging files THIS run created and has not
 * yet renamed over their originals, and nothing else.  A file is published in
 * ManyFile.temporary only after this run has created it (exclusively), and
 * the handler waits for in-flight creations, so it never deletes a name it
 * did not create.  Interrupted originals are unchanged; replaced files are
 * complete. */
static struct ManyFiles *ManyActiveSet;
static int ManyInterrupted, ManyCreating, ManyOverwriting, ManyCleanupJobs = 8;

static void many_park(void) {
    for (;;)
#ifdef _WIN32
        Sleep(INFINITE);
#else
        pause();
#endif
}

static void many_park_if_interrupted(void) {
    if (__atomic_load_n(&ManyInterrupted,__ATOMIC_SEQ_CST))
        many_park();
}

static int many_unfinished(struct ManyFile *file) {
    return __atomic_load_n(&file->temporary,__ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&file->replaced,__ATOMIC_SEQ_CST);
}

#ifdef _WIN32
struct ManyCleanup {
    struct ManyFiles *set;
    size_t next, removed;
};

static DWORD WINAPI many_cleanup_worker(LPVOID payload) {
    struct ManyCleanup *c = payload;
    size_t i;
    while ((i = __atomic_fetch_add(&c->next,1,__ATOMIC_SEQ_CST)) < c->set->count) {
        struct ManyFile *file = &c->set->files[i];
        /* A rename racing with this delete makes one of them fail; either
           way the original is intact or fully replaced. */
        if (many_unfinished(file) && DeleteFileA(file->temporary))
            __atomic_add_fetch(&c->removed,1,__ATOMIC_SEQ_CST);
    }
    return 0;
}
#endif

static void many_interrupt_cleanup(void) {
    struct ManyFiles *set;
    size_t i, pending = 0;
    int waited;
    if (__atomic_exchange_n(&ManyInterrupted,1,__ATOMIC_SEQ_CST))
        many_park();    /* a second signal: the first handler finishes the job */
    set = __atomic_load_n(&ManyActiveSet,__ATOMIC_SEQ_CST);
    if (!set)
        return;
    /* Creations that started before the flag was set finish and publish
       their names; later ones see the flag and stop without creating. */
    for (waited=0; waited<1000 && __atomic_load_n(&ManyCreating,__ATOMIC_SEQ_CST); waited++) {
#ifdef _WIN32
        Sleep(10);
#else
        struct timespec ts = {0,10000000};
        nanosleep(&ts,NULL);
#endif
    }
    /* Files being overwritten in place are finished, so none is left half
       written; workers take no new file once the flag is set. */
    if (__atomic_load_n(&ManyOverwriting,__ATOMIC_SEQ_CST)) {
#ifdef _WIN32
        fprintf(stderr,"\nInterrupted: finishing the files being written...\n");
#else
        static const char msg[] = "\nInterrupted: finishing the files being written...\n";
        ssize_t ignored = write(2,msg,sizeof(msg)-1);
        (void)ignored;
#endif
        while (__atomic_load_n(&ManyOverwriting,__ATOMIC_SEQ_CST)) {
#ifdef _WIN32
            Sleep(10);
#else
            struct timespec ts = {0,10000000};
            nanosleep(&ts,NULL);
#endif
        }
    }
#ifdef _WIN32
    for (i=0; i<set->count; i++)
        pending += many_unfinished(&set->files[i]);
    if (!pending) {
        fprintf(stderr,"Interrupted. Files already written are complete; the others are unchanged. "
                       "Re-run to finish.\n");
        return;
    }
    fprintf(stderr,"\nInterrupted: removing %zu unfinished temporary files...\n",pending);
    {
        struct ManyCleanup c;
        HANDLE threads[64];
        int n = ManyCleanupJobs < 1 ? 1 : ManyCleanupJobs > 64 ? 64 : ManyCleanupJobs, t, started = 0;
        c.set = set;
        c.next = 0;
        c.removed = 0;
        for (t=0; t<n; t++)
            if ((threads[started] = CreateThread(NULL,0,many_cleanup_worker,&c,0,NULL)) != NULL)
                started++;
        if (!started)
            many_cleanup_worker(&c);
        WaitForMultipleObjects((DWORD)started,threads,TRUE,INFINITE);
        fprintf(stderr,"Removed %zu temporary files. Files already replaced are complete; "
                       "the others are unchanged. Re-run to finish.\n",c.removed);
    }
#else
    /* Signal handler: only async-signal-safe calls. */
    (void)pending;
    for (i=0; i<set->count; i++)
        if (many_unfinished(&set->files[i]))
            unlink(set->files[i].temporary);
    {
        static const char msg[] = "\nInterrupted: removed unfinished temporary files. "
                                  "Files already replaced are complete; the others are unchanged.\n";
        ssize_t ignored = write(2,msg,sizeof(msg)-1);
        (void)ignored;
    }
#endif
}

#ifdef _WIN32
static BOOL WINAPI many_console_handler(DWORD type) {
    (void)type;
    many_interrupt_cleanup();
    ExitProcess(130);
    return TRUE;
}
#else
static void many_signal_handler(int sig) {
    many_interrupt_cleanup();
    _exit(128 + sig);
}
#endif

/* Brackets the phases that create staging files. */
static void many_cleanup_begin(struct ManyFiles *set, int jobs) {
    static int installed;
    ManyCleanupJobs = jobs;
    if (!installed) {
        installed = 1;
        FatalExitHook = many_park_if_interrupted;
#ifdef _WIN32
        SetConsoleCtrlHandler(many_console_handler,TRUE);
#else
        {
            struct sigaction sa;
            memset(&sa,0,sizeof(sa));
            sa.sa_handler = many_signal_handler;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGINT,&sa,NULL);
            sigaction(SIGTERM,&sa,NULL);
            sigaction(SIGHUP,&sa,NULL);
        }
#endif
    }
    __atomic_store_n(&ManyActiveSet,set,__ATOMIC_SEQ_CST);
}

/* After this the handler no longer touches the set, so it may be freed. */
static void many_cleanup_end(void) {
    __atomic_store_n(&ManyActiveSet,NULL,__ATOMIC_SEQ_CST);
    many_park_if_interrupted();
}

/* Creates "<path>.rling-<pid>-<n>.tmp" exclusively (never opening an existing
   file) and records it in file->temporary.  On Windows the file is shared for
   delete, so the interrupt handler can remove it while it is being written.
   Returns a descriptor, or -1 with errno set. */
static int many_create_staging(struct ManyFile *file, int write_through) {
    char *name = malloc(strlen(file->path)+80);
    const char *base = file->path, *p;
    static uint64_t serial;
    uint64_t ticket = __atomic_fetch_add(&serial,1,__ATOMIC_SEQ_CST);
    int fd = -1, attempt, saved, compact;
    if (!name) {
        errno = ENOMEM;
        return -1;
    }
    __atomic_add_fetch(&ManyCreating,1,__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&ManyInterrupted,__ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&ManyCreating,1,__ATOMIC_SEQ_CST);
        many_park();
    }
    for (p=file->path; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p+1;
    compact = strlen(base) + 48 > 255;
    for (attempt=0; attempt<100; attempt++) {
        if (compact)
            sprintf(name,"%.*s.rling-stage-%d-%"PRIu64"-%d.tmp",
                    (int)(base-file->path),file->path,getpid(),ticket,attempt);
        else
            sprintf(name,"%s.rling-%d-%d.tmp",file->path,getpid(),attempt);
#ifdef _WIN32
        {
            HANDLE handle = CreateFileA(name,GENERIC_WRITE,FILE_SHARE_READ | FILE_SHARE_DELETE,NULL,CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN |
                                        (write_through ? FILE_FLAG_WRITE_THROUGH : 0),NULL);
            if (handle == INVALID_HANDLE_VALUE) {
                DWORD error = GetLastError();
                errno = error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? EEXIST :
                        error == ERROR_DISK_FULL ? ENOSPC :
                        error == ERROR_PATH_NOT_FOUND || error == ERROR_FILE_NOT_FOUND ? ENOENT : EACCES;
            } else if ((fd = _open_osfhandle((intptr_t)handle,_O_BINARY)) < 0) {
                CloseHandle(handle);
                DeleteFileA(name);
                errno = EMFILE;
                break;
            }
        }
#else
        (void)write_through;
        fd = open(name,O_WRONLY | O_CREAT | O_EXCL,0600);
#endif
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    saved = errno;
    if (fd >= 0)
        __atomic_store_n(&file->temporary,name,__ATOMIC_SEQ_CST);
    __atomic_sub_fetch(&ManyCreating,1,__ATOMIC_SEQ_CST);
    if (fd < 0)
        free(name);
    errno = saved;
    return fd;
}

/* Renames the staged result over the original. */
static int many_commit_staging(struct ManyFile *file) {
    int ok;
    many_park_if_interrupted();
#ifdef _WIN32
    ok = MoveFileExA(file->temporary,file->path,MOVEFILE_REPLACE_EXISTING |
                     (ManyWriteThrough ? MOVEFILE_WRITE_THROUGH : 0)) != 0;
#else
    if (ManyWriteThrough) {
        int fd = open(file->temporary,O_RDONLY);
        if (fd < 0 || fsync(fd)) {
            int saved = errno;
            if (fd >= 0)
                close(fd);
            errno = saved;
            many_park_if_interrupted();
            return -1;
        }
        close(fd);
    }
    ok = rename(file->temporary,file->path) == 0;
    if (ok && ManyWriteThrough) {
        char *dir = strdup(file->path), *slash = dir ? strrchr(dir,'/') : NULL;
        int fd;
        if (dir) {
            if (slash)
                *(slash == dir ? slash+1 : slash) = 0;
            fd = open(slash ? dir : ".",O_RDONLY);
            if (fd >= 0) {
                fsync(fd);
                close(fd);
            }
            free(dir);
        }
    }
#endif
    if (!ok) {
#ifdef _WIN32
        DWORD error = GetLastError();
        errno = error == ERROR_DISK_FULL ? ENOSPC :
                error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
#endif
        many_park_if_interrupted();
        return -1;
    }
    __atomic_store_n(&file->replaced,1,__ATOMIC_SEQ_CST);
    return 0;
}

/* Removes staging files that were never renamed (error paths). */
static void many_discard_outputs(struct ManyFiles *set) {
    size_t i;
    for (i=0; i<set->count; i++)
        if (set->files[i].temporary && !set->files[i].replaced)
            unlink(set->files[i].temporary);
}

static void many_free_temporaries(struct ManyFiles *set) {
    size_t i;
    for (i=0; i<set->count; i++) {
        free(set->files[i].temporary);
        set->files[i].temporary = NULL;
    }
}

/* ---- leftover staging files from earlier runs ------------------------------
 * Removed only when the name is exactly "<existing file>.rling-<pid>-<n>.tmp"
 * and process <pid> is not a running rling. */
static size_t ManyStaleRemoved, ManyStaleInUse, ManyStaleFailed;

/* Nonzero unless process `pid` is known not to be a running rling.  Doubtful
   cases (no permission to inspect it) count as running, keeping the file. */
static int many_pid_is_rling(unsigned long pid) {
    if (pid == (unsigned long)getpid())
        return 1;
#ifdef _WIN32
    {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,(DWORD)pid);
        DWORD code = 0, size;
        WCHAR image[2048], *base, *p;
        int running;
        if (!process)
            return GetLastError() != ERROR_INVALID_PARAMETER;   /* that error: no such process */
        running = !GetExitCodeProcess(process,&code) || code == STILL_ACTIVE;
        size = sizeof(image)/sizeof(image[0]);
        if (running && QueryFullProcessImageNameW(process,0,image,&size)) {
            for (base = p = image; *p; p++)
                if (*p == L'\\' || *p == L'/')
                    base = p + 1;
            running = _wcsnicmp(base,L"rling",5) == 0;
        }
        CloseHandle(process);
        return running;
    }
#else
    if (kill((pid_t)pid,0) && errno == ESRCH)
        return 0;
#ifdef __linux__
    {
        char path[64], comm[32] = "";
        FILE *f;
        snprintf(path,sizeof(path),"/proc/%lu/comm",pid);
        if ((f = fopen(path,"r")) != NULL) {
            int known = fgets(comm,sizeof(comm),f) != NULL;
            fclose(f);
            if (known)
                return strncmp(comm,"rling",5) == 0;
        }
    }
#endif
    return 1;
#endif
}

/* Compressed inputs cannot be rewritten in place. They are skipped, the rest
   of the set is processed, and the run exits with status 2. */
static char **ManySkipped;
static size_t ManySkippedCount, ManySkippedCap;

static void many_skip(struct ManyFile *file) {
    fprintf(stderr,"\nError: skipping compressed file (in-place mode requires uncompressed text): \"%s\"\n",
            file->path);
    file->skipped = 1;
}

/* Moves skipped files out of the set, keeping the rest in order. */
static void many_drop_skipped(struct ManyFiles *set) {
    size_t i, kept = 0;
    for (i=0; i<set->count; i++) {
        if (set->files[i].failed) {
            free(set->files[i].path);
            continue;
        }
        if (!set->files[i].skipped) {
            set->files[kept++] = set->files[i];
            continue;
        }
        if (ManySkippedCount == ManySkippedCap) {
            size_t cap = ManySkippedCap ? ManySkippedCap*2 : 16;
            char **larger = realloc(ManySkipped,cap*sizeof(*larger));
            if (!larger) {
                fprintf(stderr,"Not enough memory to track skipped files\n");
                fatal_exit();
            }
            ManySkipped = larger;
            ManySkippedCap = cap;
        }
        ManySkipped[ManySkippedCount++] = set->files[i].path;
    }
    set->count = kept;
}

static void many_skip_report(void) {
    size_t i;
    if (!ManySkippedCount)
        return;
    fprintf(stderr,"  Files skipped (compressed, left unchanged): %s\n",commify(ManySkippedCount));
    for (i=0; i<ManySkippedCount; i++)
        fprintf(stderr,"    \"%s\"\n",ManySkipped[i]);
}

#define MANY_ETA_SAMPLES 61
#define MANY_ETA_STEP 10.0

struct ManyProgress {
    const char *label;
    const char *unit;     /* set: count these instead of files; bar follows bytes */
    size_t files, done;
    uint64_t bytes, bytes_done;
    double start, last;
    int shown;
    /* Recent samples for the ETA, one every MANY_ETA_STEP seconds. */
    double sample_time[MANY_ETA_SAMPLES];
    size_t sample_done[MANY_ETA_SAMPLES];
    uint64_t sample_bytes[MANY_ETA_SAMPLES];
    int samples, sample_next;
};

static double many_now(void) {
    struct timespec ts;
    current_utc_time(&ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* commify() shares one static buffer, so the bar formats its own numbers. */
static char *many_num(char *out, uint64_t value) {
    char digits[32];
    int len = sprintf(digits,"%"PRIu64,value), i, o = 0;
    for (i=0; i<len; i++) {
        if (i && (len-i) % 3 == 0)
            out[o++] = ',';
        out[o++] = digits[i];
    }
    out[o] = 0;
    return out;
}

static char *many_size(char *out, uint64_t bytes) {
    const char *units[] = {"B","KB","MB","GB","TB","PB"};
    double value = (double)bytes;
    int unit = 0;
    while (value >= 1024 && unit < 5) {
        value /= 1024;
        unit++;
    }
    sprintf(out,unit ? "%.1f %s" : "%.0f %s",value,units[unit]);
    return out;
}

/* Remaining time from the last ten minutes of progress.  Large files go
   first, so bytes finish well before the small files, which each cost a fixed
   open/close; files and bytes are each projected at their recent rate and the
   later one wins.  Unit bars (partitions) follow bytes only. */
static void many_progress_eta(struct ManyProgress *p, double now, char *eta) {
    double from_time, span, left = -1;
    size_t from_done;
    uint64_t from_bytes;
    int oldest;
    if (p->samples == 0 || now - p->sample_time[(p->sample_next+MANY_ETA_SAMPLES-1) % MANY_ETA_SAMPLES] >= MANY_ETA_STEP) {
        p->sample_time[p->sample_next] = now;
        p->sample_done[p->sample_next] = p->done;
        p->sample_bytes[p->sample_next] = p->bytes_done;
        p->sample_next = (p->sample_next + 1) % MANY_ETA_SAMPLES;
        if (p->samples < MANY_ETA_SAMPLES)
            p->samples++;
    }
    if (p->done >= p->files && (p->unit || p->bytes_done >= p->bytes)) {
        strcpy(eta,"0:00:00");
        return;
    }
    strcpy(eta,"--:--:--");
    if (p->samples < MANY_ETA_SAMPLES) {
        from_time = p->start;
        from_done = 0;
        from_bytes = 0;
    } else {
        oldest = p->sample_next;
        from_time = p->sample_time[oldest];
        from_done = p->sample_done[oldest];
        from_bytes = p->sample_bytes[oldest];
    }
    span = now - from_time;
    if (span < 1)
        return;
    if (p->bytes_done < p->bytes && p->bytes_done > from_bytes)
        left = (double)(p->bytes - p->bytes_done) * span / (double)(p->bytes_done - from_bytes);
    if (!p->unit && p->done < p->files) {
        if (p->done > from_done) {
            double files_left = (double)(p->files - p->done) * span / (double)(p->done - from_done);
            if (files_left > left)
                left = files_left;
        } else
            return;     /* no file finished lately: unknown, not nearly done */
    }
    if (left >= 0 && left < 3600.0*24*999) {
        uint64_t s = (uint64_t)left;
        sprintf(eta,"%"PRIu64":%02u:%02u",s/3600,(unsigned)(s/60%60),(unsigned)(s%60));
    }
}

static void many_progress_draw(struct ManyProgress *p, double now) {
    char done[32], files[32], rate[32], bdone[32], btotal[32], eta[32];
    double elapsed = now - p->start, ffrac, bfrac, frac;
    int bar = 24, fill, i;
    char barbuf[32];
    ffrac = p->files ? (double)p->done / (double)p->files : 1.0;
    bfrac = p->bytes ? (double)p->bytes_done / (double)p->bytes : ffrac;
    many_progress_eta(p,now,eta);
    if (p->unit) {
        frac = bfrac > 1 ? 1 : bfrac;
        fill = (int)(frac * bar);
        for (i=0; i<bar; i++)
            barbuf[i] = i < fill ? '#' : '-';
        barbuf[bar] = 0;
        many_size(rate,elapsed > 0 ? (uint64_t)((double)p->bytes_done/elapsed) : 0);
        fprintf(stderr,"\r%s [%s] %s/%s %s %5.1f%%  %s/%s  %s/s  ETA %s   ",
                p->label,barbuf,many_num(done,p->done),many_num(files,p->files),p->unit,frac*100,
                many_size(bdone,p->bytes_done),many_size(btotal,p->bytes),rate,eta);
        fflush(stderr);
        p->last = now;
        p->shown = 1;
        return;
    }
    fill = (int)(ffrac * bar);
    for (i=0; i<bar; i++)
        barbuf[i] = i < fill ? '#' : '-';
    barbuf[bar] = 0;
    fprintf(stderr,"\r%s [%s] %s/%s files %5.1f%%  %s/%s  %s files/s  ETA %s   ",
            p->label,barbuf,many_num(done,p->done),many_num(files,p->files),ffrac*100,
            many_size(bdone,p->bytes_done),many_size(btotal,p->bytes),
            many_num(rate,elapsed > 0 ? (uint64_t)(p->done/elapsed) : 0),eta);
    fflush(stderr);
    p->last = now;
    p->shown = 1;
}

static void many_progress_start(struct ManyProgress *p, const char *label, struct ManyFiles *set) {
    size_t i;
    memset(p,0,sizeof(*p));
    p->label = label;
    p->files = set->count;
    for (i=0; i<set->count; i++)
        p->bytes += (uint64_t)set->files[i].original.st_size;
    p->start = p->last = many_now();
    if (!ManyVerbose)
        many_progress_draw(p,p->start);
}

/* A bar over arbitrary work items (unit names them) whose bytes drive it. */
static void many_progress_start_units(struct ManyProgress *p, const char *label, const char *unit,
                                      size_t items, uint64_t bytes) {
    memset(p,0,sizeof(*p));
    p->label = label;
    p->unit = unit;
    p->files = items;
    p->bytes = bytes;
    p->start = p->last = many_now();
    if (!ManyVerbose)
        many_progress_draw(p,p->start);
}

/* Callers serialise calls.  bytes may be negative when work is redone. */
static void many_progress_add(struct ManyProgress *p, int64_t bytes, size_t items) {
    double now;
    p->bytes_done = bytes < 0 && (uint64_t)-bytes > p->bytes_done ? 0 : p->bytes_done + (uint64_t)bytes;
    p->done += items;
    if (ManyVerbose)
        return;
    now = many_now();
    if (now - p->last >= 0.5)
        many_progress_draw(p,now);
}

/* Callers serialise calls (they already hold their queue lock). */
static void many_progress_step(struct ManyProgress *p, const struct ManyFile *file) {
    double now;
    p->done++;
    p->bytes_done += (uint64_t)file->original.st_size;
    if (ManyVerbose)
        return;
    now = many_now();
    if (now - p->last >= 0.5)
        many_progress_draw(p,now);
}

static void many_progress_end(struct ManyProgress *p) {
    if (ManyVerbose)
        return;
    many_progress_draw(p,many_now());
    fprintf(stderr,"\n");
}

/* Per-file step run by many_pool; returns nonzero (with errno set) on failure. */
typedef int (*ManyFileFn)(struct ManyFile *file, char *scratch);

struct ManyPool {
    struct ManyFiles *set;
    ManyFileFn fn;
    size_t scratch, next, failed;
    int failed_errno;
    lock *mutex;
    struct ManyProgress progress;
};

static void many_pool_worker(void *payload) {
    struct ManyPool *pool = payload;
    char *scratch = pool->scratch ? malloc(pool->scratch) : NULL;
    if (pool->scratch && !scratch) {
        fprintf(stderr,"\nNot enough memory for many-to-many worker buffers\n");
        fatal_exit();
    }
    for (;;) {
        size_t i;
        int failed, saved;
        many_park_if_interrupted();
        possess(pool->mutex);
        if (pool->next >= pool->set->count) {
            release(pool->mutex);
            break;
        }
        i = pool->next++;
        release(pool->mutex);
        errno = 0;
        failed = pool->set->files[i].failed ? 0 : pool->fn(&pool->set->files[i],scratch);
        saved = errno;
        if (failed)
            many_park_if_interrupted();
        possess(pool->mutex);
        if (failed && pool->failed == SIZE_MAX) {
            pool->failed = i;
            pool->failed_errno = saved;
        }
        if (failed)
            many_file_error(&pool->set->files[i],pool->set->files[i].path,pool->progress.label,saved);
        many_progress_step(&pool->progress,&pool->set->files[i]);
        release(pool->mutex);
    }
    free(scratch);
}

/* Runs every file, reporting failures without stopping the remaining jobs.
   Returns the first failing index (errno restored), or SIZE_MAX. */
static size_t many_pool(struct ManyFiles *set, int jobs, const char *label, ManyFileFn fn, size_t scratch) {
    struct ManyPool pool;
    thread **workers;
    int i;
    memset(&pool,0,sizeof(pool));
    pool.set = set;
    pool.fn = fn;
    pool.scratch = scratch;
    pool.failed = SIZE_MAX;
    if (jobs < 1)
        jobs = 1;
    if ((size_t)jobs > set->count)
        jobs = set->count ? (int)set->count : 1;
    pool.mutex = new_lock(0);
    workers = calloc((size_t)jobs,sizeof(*workers));
    if (!pool.mutex || !workers) {
        fprintf(stderr,"Cannot start many-to-many workers\n");
        fatal_exit();
    }
    many_progress_start(&pool.progress,label,set);
    for (i=0; i<jobs; i++)
        workers[i] = launch(many_pool_worker,&pool);
    for (i=0; i<jobs; i++)
        join(workers[i]);
    many_progress_end(&pool.progress);
    free(workers);
    free_lock(pool.mutex);
    if (pool.failed != SIZE_MAX)
        errno = pool.failed_errno;
    return pool.failed;
}

#ifdef _WIN32
static void many_fill_stat(struct stat *sb, DWORD attributes, DWORD size_high, DWORD size_low, FILETIME written) {
    uint64_t ticks = ((uint64_t)written.dwHighDateTime << 32) | written.dwLowDateTime;
    memset(sb,0,sizeof(*sb));
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
        sb->st_mode = S_IFDIR | 0755;
    else
        sb->st_mode = S_IFREG | ((attributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0644);
    sb->st_nlink = 1;
    sb->st_size = (off_t)(((uint64_t)size_high << 32) | size_low);
    sb->st_mtime = (time_t)((ticks - UINT64_C(116444736000000000)) / 10000000);
}
#endif

/* The C runtime's stat() reports success with a wrong size and mode for paths
 * longer than MAX_PATH, so Windows asks the file system directly. */
static int many_stat(const char *path, struct stat *sb) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExA(path,GetFileExInfoStandard,&data)) {
        DWORD error = GetLastError();
        errno = (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) ? ENOENT : EACCES;
        return -1;
    }
    many_fill_stat(sb,data.dwFileAttributes,data.nFileSizeHigh,data.nFileSizeLow,data.ftLastWriteTime);
    return 0;
#else
    return stat(path,sb);
#endif
}

/* -e filter: when set, only files whose names end in one of these extensions are processed. */
static char **ManyExts;
static size_t ManyExtCount;

static void many_add_extensions(const char *list) {
    const char *start = list;
    while (*start) {
        const char *end = strchr(start,',');
        size_t len = end ? (size_t)(end-start) : strlen(start);
        while (len && *start == '.') {
            start++;
            len--;
        }
        if (len) {
            char **grown = realloc(ManyExts,(ManyExtCount+1)*sizeof(*ManyExts));
            char *ext = malloc(len+2);
            if (!grown || !ext) {
                fprintf(stderr,"Cannot allocate extension list\n");
                fatal_exit();
            }
            ext[0] = '.';
            memcpy(ext+1,start,len);
            ext[len+1] = 0;
            ManyExts = grown;
            ManyExts[ManyExtCount++] = ext;
        }
        if (!end)
            break;
        start = end+1;
    }
}

static int many_extension_wanted(const char *path) {
    size_t x, plen = strlen(path);
    if (!ManyExtCount)
        return 1;
    for (x=0; x<ManyExtCount; x++) {
        size_t elen = strlen(ManyExts[x]), i;
        if (elen >= plen)
            continue;
        for (i=0; i<elen; i++)
            if (tolower((unsigned char)path[plen-elen+i]) != tolower((unsigned char)ManyExts[x][i]))
                break;
        if (i == elen)
            return 1;
    }
    return 0;
}

/* Same order as _stricmp in the C locale (rling never calls setlocale), but
   without msvcrt's per-call locale lookup, which dominated sorting 100M paths. */
static int many_path_order(const char *a, const char *b) {
#ifdef _WIN32
    for (;;) {
        unsigned char x = (unsigned char)*a++, y = (unsigned char)*b++;
        if (x != y) {
            if (x >= 'A' && x <= 'Z')
                x += 'a' - 'A';
            if (y >= 'A' && y <= 'Z')
                y += 'a' - 'A';
            if (x != y)
                return x < y ? -1 : 1;
        }
        if (!x)
            return 0;
    }
#else
    return strcmp(a,b);
#endif
}

static int many_path_compare(const void *a, const void *b) {
    const struct ManyFile *left = a, *right = b;
    return many_path_order(left->path,right->path);
}

/* -j threads for sorting file lists (set by many_collect). */
static int ManySortJobs = 1;

static void many_sort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    int forkelem = 65536;
    if ((size_t)forkelem > n)
        forkelem = (int)(n/2);
    if (forkelem < 1024)
        forkelem = 1024;
    if (n < 2)
        return;
    qsort_mt(base,n,size,cmp,ManySortJobs,forkelem);
}

static int many_ptr_path_compare(const void *a, const void *b) {
    return many_path_compare(*(const struct ManyFile * const *)a,*(const struct ManyFile * const *)b);
}

/* Oldest file first, so it keeps each shared line; path order breaks ties. */
static int many_age_compare(const void *a, const void *b) {
    const struct ManyFile *left = a, *right = b;
    if (left->age != right->age)
        return left->age < right->age ? -1 : 1;
    return many_path_compare(a,b);
}

static int many_ptr_age_compare(const void *a, const void *b) {
    return many_age_compare(*(const struct ManyFile * const *)a,*(const struct ManyFile * const *)b);
}

/* Sorts the (large) file records in parallel by sorting pointers to them,
   then moves each record once. */
static void many_sort_files(struct ManyFiles *set, int (*cmp)(const void *, const void *), const char *what) {
    struct ManyFile **order, *sorted;
    size_t i, n = set->count;
    char count[32];
    double start = many_now();
    if (n < 2)
        return;
    order = malloc(n*sizeof(*order));
    sorted = malloc(n*sizeof(*sorted));
    if (!order || !sorted) {
        fprintf(stderr,"Cannot allocate many-to-many file list\n");
        fatal_exit();
    }
    if (n >= 100000)
        fprintf(stderr,"Sorting %s files by %s ...",many_num(count,(uint64_t)n),what);
    for (i=0; i<n; i++)
        order[i] = &set->files[i];
    many_sort(order,n,sizeof(*order),cmp);
    for (i=0; i<n; i++)
        sorted[i] = *order[i];
    free(order);
    free(set->files);
    set->files = sorted;
    set->capacity = n;
    if (n >= 100000)
        fprintf(stderr," %.1f seconds\n",many_now()-start);
}

/* Returns 1 while the file still has the size and modification time recorded
   when it was first opened.  On Windows the file is asked three ways: by path,
   through its directory entry and through an open handle.  Pooled drives such
   as StableBit DrivePool keep duplicated files on several disks and can answer
   each way from a different copy whose times differ by a few seconds, so the
   file counts as changed only when no copy still matches. */
static int many_unchanged(const struct ManyFile *file) {
#ifdef _WIN32
    uint64_t size = (uint64_t)file->original.st_size;
    WIN32_FILE_ATTRIBUTE_DATA data;
    WIN32_FIND_DATAA found;
    BY_HANDLE_FILE_INFORMATION info;
    HANDLE handle;
    int same = 0;
    if (GetFileAttributesExA(file->path,GetFileExInfoStandard,&data) &&
        (((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow) == size &&
        !CompareFileTime(&data.ftLastWriteTime,&file->modified))
        return 1;
    handle = FindFirstFileA(file->path,&found);
    if (handle != INVALID_HANDLE_VALUE) {
        same = (((uint64_t)found.nFileSizeHigh << 32) | found.nFileSizeLow) == size &&
               !CompareFileTime(&found.ftLastWriteTime,&file->modified);
        FindClose(handle);
        if (same)
            return 1;
    }
    handle = CreateFileA(file->path,FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL,OPEN_EXISTING,0,NULL);
    if (handle != INVALID_HANDLE_VALUE) {
        same = GetFileInformationByHandle(handle,&info) &&
               (((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow) == size &&
               !CompareFileTime(&info.ftLastWriteTime,&file->modified);
        CloseHandle(handle);
    }
    return same;
#else
    struct stat now;
    return !stat(file->path,&now) && now.st_size == file->original.st_size &&
           now.st_mtime == file->original.st_mtime &&
           now.st_dev == file->original.st_dev && now.st_ino == file->original.st_ino;
#endif
}

/* Give a staged result the original file's times, so a rewritten file keeps
   its age (and its priority) in later or resumed runs. */
#if !defined(_WIN32) && !defined(__linux__)
static int many_restore_times(const struct ManyFile *file, const char *staged) {
    struct utimbuf times;
    times.actime = file->original.st_atime;
    times.modtime = file->original.st_mtime;
    return utime(staged,&times);
}
#endif

/* Same as many_restore_times, through an open descriptor (no reopen). */
static int many_restore_times_fd(const struct ManyFile *file, int fd, const char *path) {
#ifdef _WIN32
    (void)path;
    if (SetFileTime((HANDLE)_get_osfhandle(fd),&file->created,&file->accessed,&file->modified))
        return 0;
    errno = EIO;
    return -1;
#elif defined(__linux__)
    struct timespec times[2];
    (void)path;
    times[0] = file->original.st_atim;
    times[1] = file->original.st_mtim;
    return futimens(fd,times);
#else
    (void)fd;
    return many_restore_times(file,path);
#endif
}

static struct ManyFile *ManyIdentityFiles;

/* Fields that must all match for two paths to be treated as one file.  Size
   and times are included because some drivers (e.g. StableBit DrivePool)
   report the same file index for every file. */
static int many_file_key_compare(const struct ManyFile *left, const struct ManyFile *right) {
    if (left->volume != right->volume)
        return left->volume < right->volume ? -1 : 1;
    if (left->identity_high != right->identity_high)
        return left->identity_high < right->identity_high ? -1 : 1;
    if (left->identity != right->identity)
        return left->identity < right->identity ? -1 : 1;
    if (left->original.st_size != right->original.st_size)
        return left->original.st_size < right->original.st_size ? -1 : 1;
    if (left->original.st_mtime != right->original.st_mtime)
        return left->original.st_mtime < right->original.st_mtime ? -1 : 1;
    if (left->age != right->age)
        return left->age < right->age ? -1 : 1;
    return 0;
}

/* Orders by file identity, then by path order so the first path is kept. */
static int many_identity_compare(const void *a, const void *b) {
    const struct ManyFile *left = &ManyIdentityFiles[*(const size_t *)a];
    const struct ManyFile *right = &ManyIdentityFiles[*(const size_t *)b];
    int result = many_file_key_compare(left,right);
    if (result)
        return result;
    return *(const size_t *)a < *(const size_t *)b ? -1 : *(const size_t *)a > *(const size_t *)b;
}

/* Staging files are named "<original>.rling-<pid>-<attempt>.tmp"; only treat a
   name as one when it has exactly that shape and <original> exists beside it. */
static int many_is_staging(const char *path, unsigned long *pid) {
    const char *marker = NULL, *p, *s;
    struct stat sb;
    char *original;
    size_t prefix;
    int found;

    for (p = strstr(path,".rling-"); p; p = strstr(p + 1,".rling-"))
        marker = p;
    if (!marker || marker == path || marker[-1] == '/' || marker[-1] == '\\')
        return 0;
    s = marker + 7;
    if (!isdigit((unsigned char)*s))
        return 0;
    *pid = strtoul(s,NULL,10);
    while (isdigit((unsigned char)*s))
        s++;
    if (*s++ != '-' || !isdigit((unsigned char)*s))
        return 0;
    while (isdigit((unsigned char)*s))
        s++;
    if (strcmp(s,".tmp"))
        return 0;
    prefix = (size_t)(marker - path);
    original = malloc(prefix + 1);
    if (!original)
        return 0;
    memcpy(original,path,prefix);
    original[prefix] = '\0';
    found = !many_stat(original,&sb) && S_ISREG(sb.st_mode);
    free(original);
    return found;
}

/* Handles a leftover staging file met while collecting inputs: removes it if
   its run is over, otherwise leaves it.  Returns nonzero if path was one. */
static int many_handle_staging(const char *path) {
    unsigned long pid;
    const char *base = path, *p;
    char *end;
    /* Compact names have no recoverable original name. Never treat them as
       inputs or delete them automatically after a crash. */
    for (p=path; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p+1;
    if (ManyErrorPath[0] && !strcmp(base,ManyErrorPath))
        return 1;
    if (!strncmp(base,".rling-stage-",13)) {
        p = base+13;
        pid = strtoul(p,&end,10);
        if (end > p && *end == '-') {
            p = end+1;
            strtoull(p,&end,10);
            if (end > p && *end == '-') {
                p = end+1;
                strtoul(p,&end,10);
                if (end > p && !strcmp(end,".tmp")) {
                    if (many_pid_is_rling(pid))
                        __atomic_add_fetch(&ManyStaleInUse,1,__ATOMIC_SEQ_CST);
                    else {
                        __atomic_add_fetch(&ManyStaleFailed,1,__ATOMIC_SEQ_CST);
                        fprintf(stderr,"\nLeaving compact staging file for manual recovery: \"%s\"\n",path);
                    }
                    return 1;
                }
            }
        }
    }
    if (!many_is_staging(path,&pid))
        return 0;
    if (many_pid_is_rling(pid)) {
        __atomic_add_fetch(&ManyStaleInUse,1,__ATOMIC_SEQ_CST);
        if (ManyVerbose)
            fprintf(stderr,"\nLeaving staging file of running rling (pid %lu): \"%s\"\n",pid,path);
        return 1;
    }
#ifdef _WIN32
    if (DeleteFileA(path)) {
#else
    if (!unlink(path)) {
#endif
        __atomic_add_fetch(&ManyStaleRemoved,1,__ATOMIC_SEQ_CST);
        if (ManyVerbose)
            fprintf(stderr,"\nRemoved leftover staging file \"%s\"\n",path);
    } else {
        __atomic_add_fetch(&ManyStaleFailed,1,__ATOMIC_SEQ_CST);
        fprintf(stderr,"\nCannot remove leftover staging file \"%s\"\n",path);
    }
    return 1;
}

static void many_stale_report(void) {
    if (ManyStaleRemoved)
        fprintf(stderr,"  Leftover temp files removed: %s (from interrupted runs)\n",commify(ManyStaleRemoved));
    if (ManyStaleInUse)
        fprintf(stderr,"  Temp files left in place:    %s (belong to a running rling)\n",commify(ManyStaleInUse));
    if (ManyStaleFailed)
        fprintf(stderr,"  Temp files not removable:    %s\n",commify(ManyStaleFailed));
}

#ifdef _WIN32
/* GetFullPathNameA is capped at MAX_PATH even when long paths are enabled. */
static char *many_full_path(const char *path) {
    char *absolute = NULL;
    int wlen = MultiByteToWideChar(CP_ACP,0,path,-1,NULL,0);
    wchar_t *wide = wlen > 0 ? malloc((size_t)wlen*sizeof(wchar_t)) : NULL;
    if (wide && MultiByteToWideChar(CP_ACP,0,path,-1,wide,wlen) > 0) {
        DWORD need = GetFullPathNameW(wide,0,NULL,NULL);
        wchar_t *full = need ? malloc((size_t)need*sizeof(wchar_t)) : NULL;
        if (full && GetFullPathNameW(wide,need,full,NULL) - 1 < need - 1) {
            int alen = WideCharToMultiByte(CP_ACP,0,full,-1,NULL,0,NULL,NULL);
            if (alen > 0 && (absolute = malloc((size_t)alen)) != NULL &&
                WideCharToMultiByte(CP_ACP,0,full,-1,absolute,alen,NULL,NULL) <= 0) {
                free(absolute);
                absolute = NULL;
            }
        }
        free(full);
    }
    free(wide);
    return absolute;
}
#else
static void many_add_dir(struct ManyFiles *set, const char *path);
#endif

static struct ManyFile *many_new_entry(struct ManyFiles *set) {
    if (set->count == set->capacity) {
        struct ManyFile *larger;
        size_t grown = set->capacity ? set->capacity * 2 : 256;
        if (grown > SIZE_MAX / sizeof(*larger) ||
            !(larger = realloc(set->files,grown*sizeof(*larger)))) {
            fprintf(stderr,"Cannot allocate many-to-many file list\n");
            fatal_exit();
        }
        set->files = larger;
        set->capacity = grown;
    }
    memset(&set->files[set->count],0,sizeof(set->files[0]));
    return &set->files[set->count++];
}

/* Adds one named file. Identity, times and the content checks are filled in
   later by many_inspect, which runs on all files in parallel. */
static void many_add(struct ManyFiles *set, const char *path) {
    struct stat sb;
    struct ManyFile *entry;
    char *absolute;

    if (many_stat(path,&sb)) {
        many_file_error(NULL,path,"cannot access input",errno);
        return;
    }
#ifndef _WIN32
    if (S_ISDIR(sb.st_mode)) {
        many_add_dir(set,path);
        return;
    }
#endif
    if (S_ISREG(sb.st_mode) && many_handle_staging(path))
        return;
    if (S_ISREG(sb.st_mode) && !many_extension_wanted(path))
        return;
    if (!S_ISREG(sb.st_mode)) {
        many_file_error(NULL,path,"not a regular file",0);
        return;
    }
#ifdef _WIN32
    {
        DWORD attributes = GetFileAttributesA(path);
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY))) {
            many_file_error(NULL,path,"requires a writable, non-linked file",0);
            return;
        }
    }
    absolute = many_full_path(path);
#else
    {
        struct stat linkstat;
        if (lstat(path,&linkstat) || S_ISLNK(linkstat.st_mode) || sb.st_nlink > 1) {
            many_file_error(NULL,path,"does not rewrite linked files",0);
            return;
        }
    }
    absolute = realpath(path,NULL);
#endif
    if (!absolute) {
        many_file_error(NULL,path,"cannot resolve full path",errno);
        return;
    }
    entry = many_new_entry(set);
#ifndef _WIN32
    entry->volume = (uint64_t)sb.st_dev;
    entry->identity = (uint64_t)sb.st_ino;
#ifdef __linux__
    entry->age = (uint64_t)sb.st_mtim.tv_sec * 1000000000u + (uint64_t)sb.st_mtim.tv_nsec;
#else
    entry->age = (uint64_t)sb.st_mtime;
#endif
#endif
    entry->path = absolute;
    entry->original = sb;
}

static char *many_join(const char *dir, const char *name) {
    size_t dlen = strlen(dir), nlen = strlen(name);
    int sep = dlen && dir[dlen-1] != '/'
#ifdef _WIN32
              && dir[dlen-1] != '\\' && dir[dlen-1] != ':'
#endif
              ;
    char *path = malloc(dlen + nlen + 2);
    if (!path) {
        fprintf(stderr,"Cannot allocate many-to-many file list\n");
        fatal_exit();
    }
    memcpy(path,dir,dlen);
#ifdef _WIN32
    if (sep)
        path[dlen++] = '\\';
#else
    if (sep)
        path[dlen++] = '/';
#endif
    memcpy(path+dlen,name,nlen+1);
    return path;
}

/* Adds every file below a directory.  Linked directories (junctions, symlinks)
   are not followed, so a link back up the tree cannot loop. */
#ifdef _WIN32
/* Directory listing uses the wide API: WIN32_FIND_DATAA holds only 260 bytes,
   which a UTF-8 name of 260 non-Latin characters overflows. */
static HANDLE many_find_first(const char *pattern, WIN32_FIND_DATAW *fd) {
    HANDLE find = INVALID_HANDLE_VALUE;
    int wlen = MultiByteToWideChar(CP_ACP,0,pattern,-1,NULL,0);
    wchar_t *wide = wlen > 0 ? malloc((size_t)wlen*sizeof(wchar_t)) : NULL;
    if (wide && MultiByteToWideChar(CP_ACP,0,pattern,-1,wide,wlen) > 0)
        find = FindFirstFileExW(wide,FindExInfoBasic,fd,FindExSearchNameMatch,NULL,
                                FIND_FIRST_EX_LARGE_FETCH);
    else
        SetLastError(ERROR_INVALID_NAME);
    free(wide);
    return find;
}

/* Returns the name in the process code page, or NULL if it cannot be represented. */
static char *many_find_name(const WIN32_FIND_DATAW *fd) {
    UINT cp = GetACP();
    DWORD flags = cp == CP_UTF8 ? WC_ERR_INVALID_CHARS : 0;
    BOOL lossy = FALSE;
    char *name;
    int len = WideCharToMultiByte(cp,flags,fd->cFileName,-1,NULL,0,NULL,cp == CP_UTF8 ? NULL : &lossy);
    if (len <= 0 || lossy || !(name = malloc((size_t)len)))
        return NULL;
    if (WideCharToMultiByte(cp,flags,fd->cFileName,-1,name,len,NULL,NULL) <= 0) {
        free(name);
        return NULL;
    }
    return name;
}

static int many_find_dots(const WIN32_FIND_DATAW *fd) {
    return !wcscmp(fd->cFileName,L".") || !wcscmp(fd->cFileName,L"..");
}

/* Directories waiting to be listed, shared by the scanning threads. */
struct ManyWalk {
    lock *mutex;
    char **dirs;
    size_t ndirs, capdirs, dirs_done;
    uint64_t files_found;
    int busy;
    struct ManyFiles *set;
    double start, last;
};

static void many_dir_push(char ***dirs, size_t *count, size_t *cap, char *dir) {
    if (*count == *cap) {
        size_t grown = *cap ? *cap * 2 : 64;
        char **larger = realloc(*dirs,grown*sizeof(*larger));
        if (!larger) {
            fprintf(stderr,"\nCannot allocate many-to-many directory list\n");
            fatal_exit();
        }
        *dirs = larger;
        *cap = grown;
    }
    (*dirs)[(*count)++] = dir;
}

static void many_walk_draw(struct ManyWalk *walk, double now) {
    char dirs[32], files[32], rate[32];
    double elapsed = now - walk->start;
    fprintf(stderr,"\rScanning   %s folders, %s files found  %s files/s   ",
            many_num(dirs,walk->dirs_done),many_num(files,walk->files_found),
            many_num(rate,elapsed > 0 ? (uint64_t)(walk->files_found/elapsed) : 0));
    fflush(stderr);
    walk->last = now;
}

/* Handles one entry of the absolute directory dir.  Subdirectories go to
   subdirs; wanted files are added using the listing's size, attributes and
   times, so nothing is opened here. */
static void many_take_found(struct ManyFiles *set, const char *dir, const WIN32_FIND_DATAW *fd,
                            char ***subdirs, size_t *nsub, size_t *capsub) {
    struct ManyFile *entry;
    char *name, *child;
    if (many_find_dots(fd))
        return;
    name = many_find_name(fd);
    if (!name) {
        fprintf(stderr,"\nSkipping a file in \"%s\" whose name cannot be represented\n",dir);
        return;
    }
    child = many_join(dir,name);
    free(name);
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if (fd->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            fprintf(stderr,"\nNot following linked directory \"%s\"\n",child);
            free(child);
            return;
        }
        many_dir_push(subdirs,nsub,capsub,child);
        return;
    }
    if (many_handle_staging(child) || !many_extension_wanted(child)) {
        free(child);
        return;
    }
    if (fd->dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)) {
        many_file_error(NULL,child,"requires a writable, non-linked file",0);
        free(child);
        return;
    }
    entry = many_new_entry(set);
    entry->path = child;
    many_fill_stat(&entry->original,fd->dwFileAttributes,fd->nFileSizeHigh,fd->nFileSizeLow,
                   fd->ftLastWriteTime);
}

static void many_list_dir(struct ManyFiles *set, const char *dir, char ***subdirs, size_t *nsub, size_t *capsub) {
    WIN32_FIND_DATAW fd;
    HANDLE find;
    DWORD error;
    char *pattern = many_join(dir,"*");
    find = many_find_first(pattern,&fd);
    free(pattern);
    if (find == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND)
            return;
        many_file_error(NULL,dir,"cannot list directory",EACCES);
        return;
    }
    do {
        many_take_found(set,dir,&fd,subdirs,nsub,capsub);
    } while (FindNextFileW(find,&fd));
    error = GetLastError();
    FindClose(find);
    if (error != ERROR_NO_MORE_FILES) {
        many_file_error(NULL,dir,"cannot finish listing directory",EIO);
    }
}

/* Each scanner lists one directory at a time, queueing its subdirectories
   for any idle scanner, and keeps its files locally until the walk ends. */
static void many_walk_worker(void *payload) {
    struct ManyWalk *walk = payload;
    struct ManyFiles local;
    char **subdirs = NULL;
    size_t nsub, capsub = 0, i;
    memset(&local,0,sizeof(local));
    for (;;) {
        char *dir;
        size_t before = local.count;
        double now;
        possess(walk->mutex);
        while (!walk->ndirs && walk->busy) {
            release(walk->mutex);
            Sleep(1);
            possess(walk->mutex);
        }
        if (!walk->ndirs) {
            release(walk->mutex);
            break;
        }
        dir = walk->dirs[--walk->ndirs];
        walk->busy++;
        release(walk->mutex);
        nsub = 0;
        many_list_dir(&local,dir,&subdirs,&nsub,&capsub);
        free(dir);
        possess(walk->mutex);
        for (i=0; i<nsub; i++)
            many_dir_push(&walk->dirs,&walk->ndirs,&walk->capdirs,subdirs[i]);
        walk->busy--;
        walk->dirs_done++;
        walk->files_found += local.count - before;
        now = many_now();
        if (!ManyVerbose && now - walk->last >= 0.5)
            many_walk_draw(walk,now);
        release(walk->mutex);
    }
    possess(walk->mutex);
    for (i=0; i<local.count; i++)
        *many_new_entry(walk->set) = local.files[i];
    release(walk->mutex);
    free(local.files);
    free(subdirs);
}

/* Like expand_wildcards, but keeps matching directories so they are walked. */
static void many_expand(struct ManyFiles *set, struct ManyWalk *walk, const char *pattern) {
    WIN32_FIND_DATAW fd;
    HANDLE find;
    DWORD error;
    char *dir, *absolute;
    const char *slash = strrchr(pattern,'\\'), *fwd = strrchr(pattern,'/'), *colon = strrchr(pattern,':');
    size_t dlen;
    if (!strpbrk(pattern,"*?")) {
        struct stat sb;
        DWORD attributes;
        if (many_stat(pattern,&sb)) {
            many_file_error(NULL,pattern,"cannot access input",errno);
            return;
        }
        if (!S_ISDIR(sb.st_mode)) {
            many_add(set,pattern);
            return;
        }
        attributes = GetFileAttributesA(pattern);
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            fprintf(stderr,"Not following linked directory \"%s\"\n",pattern);
            return;
        }
        absolute = many_full_path(pattern);
        if (!absolute) {
            many_file_error(NULL,pattern,"cannot resolve full path",errno);
            return;
        }
        many_dir_push(&walk->dirs,&walk->ndirs,&walk->capdirs,absolute);
        return;
    }
    if (fwd > slash)
        slash = fwd;
    if (colon > slash)
        slash = colon;
    dlen = slash ? (size_t)(slash - pattern) + 1 : 0;
    find = many_find_first(pattern,&fd);
    if (find == INVALID_HANDLE_VALUE) {
        many_file_error(NULL,pattern,"cannot expand pattern",ENOENT);
        return;
    }
    dir = malloc(dlen + 2);
    if (!dir) {
        fprintf(stderr,"Cannot allocate many-to-many file list\n");
        fatal_exit();
    }
    memcpy(dir,pattern,dlen);
    strcpy(dir+dlen,dlen ? "" : ".");
    absolute = many_full_path(dir);
    if (!absolute) {
        many_file_error(NULL,pattern,"cannot resolve full path of pattern",errno);
        FindClose(find);
        free(dir);
        return;
    }
    do {
        many_take_found(set,absolute,&fd,&walk->dirs,&walk->ndirs,&walk->capdirs);
    } while (FindNextFileW(find,&fd));
    error = GetLastError();
    FindClose(find);
    if (error != ERROR_NO_MORE_FILES) {
        many_file_error(NULL,pattern,"cannot finish listing pattern",EIO);
    }
    free(absolute);
    free(dir);
}

/* Lists every queued directory with up to `jobs` scanning threads. */
static void many_walk(struct ManyWalk *walk, int jobs) {
    thread **workers;
    int i;
    if (!walk->ndirs)
        return;
    if (jobs < 1)
        jobs = 1;
    walk->mutex = new_lock(0);
    workers = calloc((size_t)jobs,sizeof(*workers));
    if (!walk->mutex || !workers) {
        fprintf(stderr,"Cannot start many-to-many directory scanners\n");
        fatal_exit();
    }
    walk->files_found = walk->set->count;
    walk->start = walk->last = many_now();
    if (!ManyVerbose)
        many_walk_draw(walk,walk->start);
    for (i=0; i<jobs; i++)
        workers[i] = launch(many_walk_worker,walk);
    for (i=0; i<jobs; i++)
        join(workers[i]);
    if (!ManyVerbose) {
        many_walk_draw(walk,many_now());
        fprintf(stderr,"\n");
    }
    free(workers);
    free_lock(walk->mutex);
}

typedef BOOL (WINAPI *ManyIdQuery)(HANDLE,int,LPVOID,DWORD);
static ManyIdQuery ManyQueryId;
#else
static void many_add_dir(struct ManyFiles *set, const char *path) {
    struct stat linkstat;
    struct dirent *entry;
    DIR *dir;
    if (!lstat(path,&linkstat) && S_ISLNK(linkstat.st_mode)) {
        fprintf(stderr,"Not following linked directory \"%s\"\n",path);
        return;
    }
    dir = opendir(path);
    if (!dir) {
        many_file_error(NULL,path,"cannot list directory",errno);
        return;
    }
    while ((entry = readdir(dir))) {
        char *child;
        if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,".."))
            continue;
        child = many_join(path,entry->d_name);
        many_add(set,child);
        free(child);
    }
    closedir(dir);
}
#endif

/* Opens each file once: records its identity and times, skips compressed
   files, and notes whether the last line lacks a newline. */
static int many_inspect_file(struct ManyFile *file, char *scratch) {
    unsigned char head[16];
    size_t got = 0;
    int last = EOF;
    (void)scratch;
#ifdef _WIN32
    {
        BY_HANDLE_FILE_INFORMATION info;
        /* FILE_ID_INFO: the 128-bit id is unique on ReFS and pooled drives
           where nFileIndex is not. */
        struct { uint64_t volume; unsigned char id[16]; } id_info;
        LARGE_INTEGER offset;
        DWORD n = 0;
        unsigned char tail;
        HANDLE handle = CreateFileA(file->path,GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    NULL,OPEN_EXISTING,0,NULL);
        if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle,&info)) {
            DWORD error = GetLastError();
            if (handle != INVALID_HANDLE_VALUE)
                CloseHandle(handle);
            errno = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
            return -1;
        }
        if (info.nNumberOfLinks > 1) {
            CloseHandle(handle);
            errno = EMLINK;
            return -1;
        }
        /* The open file is authoritative; directory listings can hold a stale size. */
        many_fill_stat(&file->original,info.dwFileAttributes,info.nFileSizeHigh,info.nFileSizeLow,
                       info.ftLastWriteTime);
        file->volume = info.dwVolumeSerialNumber;
        file->identity = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
        if (ManyQueryId && ManyQueryId(handle,18 /* FileIdInfo */,&id_info,sizeof(id_info))) {
            file->volume = id_info.volume;
            memcpy(&file->identity,id_info.id,8);
            memcpy(&file->identity_high,id_info.id+8,8);
        }
        file->created = info.ftCreationTime;
        file->accessed = info.ftLastAccessTime;
        file->modified = info.ftLastWriteTime;
        file->age = ((uint64_t)info.ftCreationTime.dwHighDateTime << 32) | info.ftCreationTime.dwLowDateTime;
        if (file->original.st_size) {
            if (ReadFile(handle,head,sizeof(head),&n,NULL))
                got = n;
            offset.QuadPart = -1;
            if (!crd_is_compressed(head,got) && SetFilePointerEx(handle,offset,NULL,FILE_END) &&
                ReadFile(handle,&tail,1,&n,NULL) && n == 1)
                last = tail;
        }
        CloseHandle(handle);
    }
#else
    if (file->original.st_size) {
        FILE *probe = fopen(file->path,"rb");
        if (probe) {
            got = fread(head,1,sizeof(head),probe);
            if (!crd_is_compressed(head,got) && !fseeko(probe,-1,SEEK_END))
                last = fgetc(probe);
            fclose(probe);
        }
    }
#endif
    if (!file->original.st_size)
        return 0;
    if (crd_is_compressed(head,got)) {
        many_skip(file);
        return 0;
    }
    if (last == EOF) {
        errno = EIO;
        return -1;
    }
    file->append_newline = last != '\n';
    return 0;
}

static void many_report(struct ManyFiles *set);

static void many_collect(struct ManyFiles *set, int argc, char **argv, int jobs) {
    int x;
    size_t source, target;
    ManyErrorLock = new_lock(0);
    if (!ManyErrorLock)
        fatal_exit();
#ifdef _WIN32
    struct ManyWalk walk;
    memset(&walk,0,sizeof(walk));
    walk.set = set;
    for (x=0; x<argc; x++)
        many_expand(set,&walk,argv[x]);
    many_walk(&walk,jobs);
    free(walk.dirs);
    ManyQueryId = (ManyIdQuery)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                      "GetFileInformationByHandleEx");
#else
    for (x=0; x<argc; x++) {
        glob_t matches = {0};
        size_t i;
        int result = glob(argv[x],0,NULL,&matches);
        if (result) {
            many_file_error(NULL,argv[x],"cannot expand pattern",result == GLOB_NOMATCH ? ENOENT : EIO);
            globfree(&matches);
            continue;
        }
        for (i=0; i<matches.gl_pathc; i++)
            many_add(set,matches.gl_pathv[i]);
        globfree(&matches);
    }
#endif
    if (!set->count) {
        fprintf(stderr,ManyExtCount ? "No regular files with the requested extensions (-e) matched the many-to-many inputs\n"
                                    : "No regular files matched the many-to-many inputs\n");
        many_error_report();
        exit(ManyFailedCount ? 3 : 1);
    }
    ManySortJobs = jobs < 1 ? 1 : jobs;
    many_sort_files(set,many_ptr_path_compare,"path");
    for (source=0,target=0; source<set->count; source++) {
        if (target && !many_path_compare(&set->files[target-1],&set->files[source])) {
            free(set->files[source].path);
            continue;
        }
        set->files[target++] = set->files[source];
    }
    set->count = target;
    many_pool(set,jobs,"Checking  ",many_inspect_file,0);
    many_drop_skipped(set);
    /* The same file reached through junctions, subst drives or short names
     * must be processed once, or its later copy would drop every line. */
    if (set->count > 1) {
        size_t *order = malloc(set->count*sizeof(*order));
        char *drop = calloc(set->count,1);
        if (!order || !drop) {
            fprintf(stderr,"Cannot allocate many-to-many file list\n");
            fatal_exit();
        }
        for (source=0; source<set->count; source++)
            order[source] = source;
        ManyIdentityFiles = set->files;
        many_sort(order,set->count,sizeof(*order),many_identity_compare);
        for (source=1; source<set->count; source++) {
            struct ManyFile *first = &set->files[order[source-1]], *next = &set->files[order[source]];
            if (!many_file_key_compare(first,next)) {
                fprintf(stderr,"\"%s\" is the same file as \"%s\"; processing it once\n",
                        next->path,first->path);
                drop[order[source]] = 1;
                order[source] = order[source-1];
            }
        }
        for (source=0,target=0; source<set->count; source++) {
            if (drop[source]) {
                free(set->files[source].path);
                continue;
            }
            set->files[target++] = set->files[source];
        }
        set->count = target;
        free(order);
        free(drop);
    }
    many_drop_skipped(set);
    if (!set->count) {
        fprintf(stderr,"No uncompressed files left to process; nothing rewritten\n");
        many_report(set);
        exit(ManyFailedCount ? 3 : 2);
    }
    many_sort_files(set,many_ptr_age_compare,"age");
}

struct ManyReadQueue {
    struct ManyFiles *set;
    size_t *order, next, done;
    lock *mutex;
    struct ManyProgress progress;
};

static int many_size_descending(const void *a, const void *b) {
    const struct ManyFile *left = &ManyIdentityFiles[*(const size_t *)a];
    const struct ManyFile *right = &ManyIdentityFiles[*(const size_t *)b];
    if (left->original.st_size != right->original.st_size)
        return left->original.st_size > right->original.st_size ? -1 : 1;
    return *(const size_t *)a < *(const size_t *)b ? -1 : *(const size_t *)a > *(const size_t *)b;
}

static void many_read_file(struct ManyFile *file) {
    uint64_t remaining = (uint64_t)file->original.st_size;
    uint64_t used = file->start;
    char extra;
    CRD *input;
    const char *why = "cannot read input";
    input = crd_open(file->path);
    if (!input)
        goto failed;
    input->recover_io = 1;
#ifdef _WIN32
    {
        BY_HANDLE_FILE_INFORMATION info;
        HANDLE handle = (HANDLE)_get_osfhandle(input->fd);
        if (!GetFileInformationByHandle(handle,&info) || info.nNumberOfLinks > 1) {
            errno = EMLINK;
            goto failed;
        }
        if ((((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow) != (uint64_t)file->original.st_size) {
            why = "input changed while reading";
            errno = 0;
            goto failed;
        }
    }
#endif
    crd_detect(input);
    if (input->error) {
        errno = input->error;
        goto failed;
    }
    if (input->type != CRD_PLAIN) {
        crd_close(input);
        many_skip(file);
        return;
    }
    while (remaining) {
        size_t chunk = remaining > REMOVE_READ_CHUNK ? REMOVE_READ_CHUNK : (size_t)remaining;
        int got = crd_read(input,Fileinmem+used,chunk);
        if (got <= 0) {
            why = input->error ? "cannot read input" : "input changed while reading";
            errno = input->error;
            goto failed;
        }
        used += (uint64_t)got;
        remaining -= (uint64_t)got;
    }
    if (crd_read(input,&extra,1) ||
        (used > file->start && (Fileinmem[used-1] != '\n') != file->append_newline)) {
        why = "input changed while reading";
        errno = input->error;
        goto failed;
    }
    crd_close(input);
    if (file->append_newline)
        Fileinmem[used] = '\n';
    return;
failed:
    {
        int saved = errno;
        crd_close(input);
        many_file_error(file,file->path,why,saved);
    }
}

/* Each reader takes the next file as soon as it finishes one, so a large file
   never leaves the other reader slots idle. */
static void many_read_worker(void *payload) {
    struct ManyReadQueue *queue = payload;
    for (;;) {
        struct ManyFile *file;
        size_t done;
        possess(queue->mutex);
        if (queue->next >= queue->set->count) {
            release(queue->mutex);
            return;
        }
        file = &queue->set->files[queue->order[queue->next++]];
        if (ManyVerbose)
            fprintf(stderr,"Reading many-to-many input \"%s\"\n",file->path);
        release(queue->mutex);
        many_read_file(file);
        possess(queue->mutex);
        done = ++queue->done;
        if (ManyVerbose)
            fprintf(stderr,"Finished reading %zu/%zu: \"%s\"\n",done,queue->set->count,file->path);
        many_progress_step(&queue->progress,file);
        release(queue->mutex);
    }
}

static uint64_t many_read(struct ManyFiles *set, int concurrency) {
    size_t i;
    uint64_t capacity = 16, used = 0;
    thread **readers;
    struct ManyReadQueue queue;

    memset(&queue,0,sizeof(queue));
    queue.set = set;
    queue.mutex = new_lock(0);
    queue.order = malloc(set->count*sizeof(*queue.order));
    for (i=0; i<set->count; i++) {
        struct ManyFile *file = &set->files[i];
        if (file->original.st_size < 0 ||
            (uint64_t)file->original.st_size >= SIZE_MAX - capacity) {
            fprintf(stderr,"Many-to-many inputs are too large for this system\n");
            fatal_exit();
        }
        /* many_inspect_file already dropped compressed files and found each
           missing final newline, so slices can be assigned without opening files. */
        capacity += (uint64_t)file->original.st_size + file->append_newline;
    }
    capacity = 16;
    for (i=0; i<set->count; i++) {
        struct ManyFile *file = &set->files[i];
        file->start = used;
        used += (uint64_t)file->original.st_size + file->append_newline;
        file->end = used;
        capacity = used + 16;
    }
    if ((size_t)concurrency > set->count)
        concurrency = (int)set->count;
    Fileinmem = malloc((size_t)capacity);
    readers = calloc(concurrency,sizeof(*readers));
    if (!Fileinmem || !readers || !queue.mutex || !queue.order) {
        fprintf(stderr,"Not enough memory for the many-to-many input set and reader pool\n");
        fatal_exit();
    }
    /* Largest files first keeps the slowest reads from starting last. */
    for (i=0; i<set->count; i++)
        queue.order[i] = i;
    ManyIdentityFiles = set->files;
    many_sort(queue.order,set->count,sizeof(*queue.order),many_size_descending);
    fprintf(stderr,"Reading %zu many-to-many files with %d concurrent readers\n",set->count,concurrency);
    many_progress_start(&queue.progress,"Reading  ",set);
    for (i=0; i<(size_t)concurrency; i++)
        readers[i] = launch(many_read_worker,&queue);
    for (i=0; i<(size_t)concurrency; i++)
        join(readers[i]);
    many_progress_end(&queue.progress);
    free(readers);
    free(queue.order);
    free_lock(queue.mutex);
    used = 0;
    for (i=0; i<set->count; i++) {
        struct ManyFile *file = &set->files[i];
        uint64_t size = file->end-file->start;
        if (file->failed || file->skipped)
            continue;
        if (used != file->start)
            memmove(Fileinmem+used,Fileinmem+file->start,(size_t)size);
        file->start = used;
        file->end = used += size;
    }
    many_drop_skipped(set);
    if (!set->count) {
        many_report(set);
        exit(ManyFailedCount ? 3 : 2);
    }
    Fileinmem[used] = '\n';
    Fileend = Fileinmem+used;
    Filesize = used;
    fprintf(stderr,"Read %zu files as one input (%"PRIu64" bytes)\n",set->count,used);
    return used;
}

#define MANY_SAMPLE (256*1024)
#define MANY_SAMPLE_FILES 4096
#define MANY_SAMPLE_ALWAYS (UINT64_C(16)*1024*1024)

/* Estimates the total line count without reading everything: small files are
   counted exactly, larger ones from samples at the start, middle and end. */
static uint64_t many_estimate_lines(struct ManyFiles *set) {
    char *buf = malloc(MANY_SAMPLE);
    uint64_t total = 0, small_bytes = 0, small_files = 0, small_lines = 0, small_sampled = 0;
    size_t i, stride = set->count > MANY_SAMPLE_FILES ? set->count / MANY_SAMPLE_FILES : 1;
    struct ManyProgress progress;
    if (!buf) {
        fprintf(stderr,"Cannot allocate many-to-many sample buffer\n");
        fatal_exit();
    }
    many_progress_start(&progress,"Estimating",set);
    for (i=0; i<set->count; i++) {
        uint64_t size = (uint64_t)set->files[i].original.st_size, sampled = 0, lines = 0, estimate;
        uint64_t offsets[3];
        int part, parts = 3, sample_failed = 0;
        FILE *f;
        progress.bytes_done += size;
        if (!size)
            continue;
        /* With many files, open only big ones and an even spread of the rest. */
        if (stride > 1 && size < MANY_SAMPLE_ALWAYS) {
            small_bytes += size;
            small_files++;
            if (i % stride)
                continue;
        }
        f = fopen(set->files[i].path,"rb");
        if (!f) {
            many_file_error(&set->files[i],set->files[i].path,"cannot sample input",errno);
            continue;
        }
        if (size <= 3 * (uint64_t)MANY_SAMPLE) {
            offsets[0] = 0;
            parts = 1;
        } else {
            offsets[0] = 0;
            offsets[1] = size / 2;
            offsets[2] = size - MANY_SAMPLE;
        }
        for (part=0; part<parts; part++) {
            size_t got, k;
#ifdef _WIN32
            if (_fseeki64(f,(__int64)offsets[part],SEEK_SET))
#else
            if (fseeko(f,(off_t)offsets[part],SEEK_SET))
#endif
            {
                sample_failed = 1;
                break;
            }
            do {
                got = fread(buf,1,MANY_SAMPLE,f);
                for (k=0; k<got; k++)
                    lines += buf[k] == '\n';
                sampled += got;
            } while (parts == 1 && got == MANY_SAMPLE);
        }
        if (sample_failed || ferror(f)) {
            int saved = errno ? errno : EIO;
            fclose(f);
            many_file_error(&set->files[i],set->files[i].path,"cannot sample input",saved);
            continue;
        }
        fclose(f);
        if (sampled >= size)
            estimate = lines + 1;
        else
            estimate = (uint64_t)((double)size * (double)lines / (double)(sampled ? sampled : 1)) + 1;
        if (stride == 1 || size >= MANY_SAMPLE_ALWAYS)
            total += estimate;
        else {
            small_lines += estimate;
            small_sampled += size;
        }
        if (!ManyVerbose && many_now() - progress.last >= 0.5) {
            progress.done = i;
            many_progress_draw(&progress,many_now());
        }
    }
    /* Scale the sampled small files up to all of them, plus one line each for a missing final newline. */
    if (stride > 1 && small_sampled)
        total += (uint64_t)((double)small_bytes * (double)small_lines / (double)small_sampled) + small_files;
    else if (stride > 1)
        total += small_bytes / 8 + small_files;
    progress.done = set->count;
    many_progress_end(&progress);
    free(buf);
    many_drop_skipped(set);
    if (!set->count) {
        many_report(set);
        exit(ManyFailedCount ? 3 : 2);
    }
    return total;
}


static int many_removed_descending(const void *a, const void *b) {
    const struct ManyFile *left = *(const struct ManyFile * const *)a;
    const struct ManyFile *right = *(const struct ManyFile * const *)b;
    uint64_t lr = left->lines_in - left->lines_kept, rr = right->lines_in - right->lines_kept;
    if (lr != rr)
        return lr < rr ? 1 : -1;
    return left < right ? -1 : left > right;
}

static double many_percent(uint64_t part, uint64_t whole) {
    return whole ? 100.0 * (double)part / (double)whole : 0.0;
}

/* Final statistics; needs lines_in, lines_kept and bytes_out filled for every file. */
static void many_report(struct ManyFiles *set) {
    uint64_t lines_in = 0, lines_kept = 0, bytes_in = 0, bytes_out = 0, changed = 0, emptied = 0, touched = 0;
    struct ManyFile **order;
    size_t i, shown, processed = 0;

    for (i=0; i<set->count; i++) {
        struct ManyFile *file = &set->files[i];
        if (file->failed)
            continue;
        processed++;
        lines_in += file->lines_in;
        lines_kept += file->lines_kept;
        bytes_in += (uint64_t)file->original.st_size;
        bytes_out += file->bytes_out;
        if (file->lines_kept < file->lines_in)
            touched++;
        if (file->lines_kept < file->lines_in || file->bytes_out != (uint64_t)file->original.st_size)
            changed++;
        if (!file->lines_kept && file->original.st_size)
            emptied++;
    }
    fprintf(stderr,"\nMany-to-many summary\n");
    fprintf(stderr,"  Files processed:          %s\n",commify(processed));
    fprintf(stderr,"  Files with lines removed: %s\n",commify(touched));
    fprintf(stderr,"  Files changed:            %s\n",commify(changed));
    fprintf(stderr,"  Files now empty:          %s\n",commify(emptied));
    fprintf(stderr,"  Lines read:               %s\n",commify(lines_in));
    fprintf(stderr,"  Unique lines kept:        %s\n",commify(lines_kept));
    fprintf(stderr,"  Duplicate lines removed:  %s",commify(lines_in-lines_kept));
    fprintf(stderr," (%.2f%%)\n",many_percent(lines_in-lines_kept,lines_in));
    fprintf(stderr,"  Bytes before:             %s\n",commify(bytes_in));
    fprintf(stderr,"  Bytes after:              %s",commify(bytes_out));
    if (bytes_out <= bytes_in) {
        fprintf(stderr," (saved %s",commify(bytes_in-bytes_out));
        fprintf(stderr,", %.2f%%)",many_percent(bytes_in-bytes_out,bytes_in));
    }
    fprintf(stderr,"\n");
    many_stale_report();
    many_error_report();

    if (!touched) {
        many_skip_report();
        return;
    }
    order = malloc(set->count*sizeof(*order));
    if (!order) {
        many_skip_report();
        return;
    }
    for (i=0; i<set->count; i++)
        order[i] = &set->files[i];
    many_sort(order,set->count,sizeof(*order),many_removed_descending);
    fprintf(stderr,"  Most lines removed:\n");
    for (shown=0; shown<10 && shown<set->count && order[shown]->lines_kept < order[shown]->lines_in; shown++) {
        fprintf(stderr,"    %15s",commify(order[shown]->lines_in-order[shown]->lines_kept));
        fprintf(stderr," of %-15s \"%s\"\n",commify(order[shown]->lines_in),order[shown]->path);
    }
    free(order);
    many_skip_report();
}

#define MANY_WRITE_BUFFER (4*1024*1024)
#define MANY_DELETED UINT64_C(0x8000000000000000)

static uint64_t many_count_lines(const struct ManyFile *file) {
    const char *p = Fileinmem + file->start, *end = Fileinmem + file->end;
    uint64_t count = 0;
    while (p < end && (p = memchr(p,'\n',(size_t)(end-p))) != NULL) {
        count++;
        p++;
    }
    return count;
}

/* Only files that lose lines are rewritten; the others, including files with
   CRLF endings or no final newline, are left exactly as they are.
   -b drops duplicates from Sortlist instead of flagging them, so the input's
   own line count is the reference. */
static int many_needs_rewrite(struct ManyFile *file) {
    file->lines_in = many_count_lines(file);
    file->rewrite = file->lines_kept < file->lines_in;
    if (!file->rewrite)
        file->bytes_out = (uint64_t)file->original.st_size;
    return file->rewrite;
}

/* Writes the file's kept lines (LF-terminated) to output, from memory. */
static int many_write_kept(struct ManyFile *file, FILE *output, char *buf) {
    size_t buffered = 0;
    uint64_t index, kept = 0;
    file->bytes_out = 0;
    for (index=file->sl_first; index<file->sl_end; index++) {
        uint64_t raw = (uint64_t)Sortlist[index];
        char *key = (char *)(raw & ~MANY_DELETED), *end;
        size_t length;
        if (raw & MANY_DELETED)
            continue;
        end = memchr(key,'\n',(size_t)(file->end-(uint64_t)(key-Fileinmem)));
        if (!end) {
            errno = EINVAL;
            return -1;
        }
        length = (size_t)(end-key);
        if (length && key[length-1] == '\r')
            length--;
        if (length+1 > MANY_WRITE_BUFFER-buffered) {
            if (buffered && fwrite(buf,1,buffered,output) != buffered)
                return -1;
            buffered = 0;
        }
        if (length+1 > MANY_WRITE_BUFFER) {
            if (fwrite(key,1,length,output) != length || fputc('\n',output) == EOF)
                return -1;
        } else {
            memcpy(buf+buffered,key,length);
            buffered += length;
            buf[buffered++] = '\n';
        }
        file->bytes_out += length+1;
        kept++;
    }
    if (buffered && fwrite(buf,1,buffered,output) != buffered)
        return -1;
    file->lines_kept = kept;
    return 0;
}

/* --stage-all: writes one file's kept lines to "<path>.rling-<pid>-<n>.tmp". */
static int many_stage_file(struct ManyFile *file, char *buf) {
    FILE *output = NULL;
    int fd = -1, saved;

    if (!many_needs_rewrite(file))
        return 0;
    if ((fd = many_create_staging(file,0)) < 0)
        return -1;
    output = fdopen(fd,"wb");
    if (!output) {
        saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    if (many_write_kept(file,output,buf))
        goto failed;
#ifndef _WIN32
    if (fchmod(fd,file->original.st_mode & 0777))
        goto failed;
#endif
    if (fflush(output) || many_restore_times_fd(file,fd,file->temporary)) {
        saved = errno;
        fclose(output);
        errno = saved;
        return -1;
    }
    if (fclose(output))
        return -1;
    if (ManyVerbose)
        fprintf(stderr,"Staged %"PRIu64" unique lines for \"%s\"\n",file->lines_kept,file->path);
    return 0;

failed:
    saved = errno;
    fclose(output);
    errno = saved;
    return -1;
}

static int many_verify_file(struct ManyFile *file, char *scratch) {
    (void)scratch;
    if (!file->rewrite)
        return 0;
    if (!many_unchanged(file)) {
        errno = 0;
        return -1;
    }
    return 0;
}

static int many_replace_file(struct ManyFile *file, char *scratch) {
    (void)scratch;
    if (!file->rewrite)
        return 0;
    return many_commit_staging(file);
}

/* Default: like upstream rling's output, each file that loses lines is
   opened and its kept lines are written straight from memory.  The lines are
   written over the start of the file and the rest is cut off, so the file
   keeps its identity, creation time and permissions; its access and
   modification times are restored through the same handle. */
static int many_overwrite_file(struct ManyFile *file, char *buf) {
    FILE *output;
    int fd, saved;
#ifdef _WIN32
    int changed;
    HANDLE handle;
    BY_HANDLE_FILE_INFORMATION info;
#else
    struct stat now;
#endif
    if (!many_needs_rewrite(file))
        return 0;
#ifdef _WIN32
    handle = CreateFileA(file->path,GENERIC_WRITE,FILE_SHARE_READ,NULL,OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        errno = error == ERROR_DISK_FULL ? ENOSPC :
                error == ERROR_PATH_NOT_FOUND || error == ERROR_FILE_NOT_FOUND ? ENOENT : EACCES;
        goto failed_open;
    }
    changed = !GetFileInformationByHandle(handle,&info) ||
              (((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow) != (uint64_t)file->original.st_size ||
              (CompareFileTime(&info.ftLastWriteTime,&file->modified) != 0 && !many_unchanged(file));
    if (changed || (fd = _open_osfhandle((intptr_t)handle,_O_BINARY)) < 0) {
        CloseHandle(handle);
        if (changed) {
            file->failed_step = 2;
            errno = 0;
        } else
            errno = EMFILE;
        goto failed_open;
    }
#else
    if ((fd = open(file->path,O_WRONLY)) < 0)
        goto failed_open;
    if (fstat(fd,&now) || now.st_size != file->original.st_size ||
        now.st_mtime != file->original.st_mtime || now.st_ino != file->original.st_ino) {
        close(fd);
        file->failed_step = 2;
        errno = 0;
        goto failed_open;
    }
#endif
    if (!(output = fdopen(fd,"wb"))) {
        saved = errno;
        close(fd);
        errno = saved;
        goto failed_open;
    }
    setvbuf(output,NULL,_IONBF,0);
    if (many_write_kept(file,output,buf) || fflush(output))
        goto failed;
#ifdef _WIN32
    {
        LARGE_INTEGER end;
        end.QuadPart = (LONGLONG)file->bytes_out;
        if (!SetFilePointerEx(handle,end,NULL,FILE_BEGIN) || !SetEndOfFile(handle) ||
            !SetFileTime(handle,NULL,&file->accessed,&file->modified) ||
            (ManyWriteThrough && !FlushFileBuffers(handle))) {
            errno = GetLastError() == ERROR_DISK_FULL ? ENOSPC : EIO;
            goto failed;
        }
    }
#else
    if (ftruncate(fd,(off_t)file->bytes_out) || (ManyWriteThrough && fsync(fd)))
        goto failed;
#if defined(__linux__)
    {
        struct timespec times[2];
        times[0] = file->original.st_atim;
        times[1] = file->original.st_mtim;
        if (futimens(fd,times))
            goto failed;
    }
#endif
#endif
    if (fclose(output)) {
        output = NULL;
        goto failed;
    }
#if !defined(_WIN32) && !defined(__linux__)
    if (many_restore_times(file,file->path))
        goto failed_open;
#endif
    file->replaced = 1;
    if (ManyVerbose)
        fprintf(stderr,"Wrote %"PRIu64" unique lines to \"%s\"\n",file->lines_kept,file->path);
    return 0;

failed:
    saved = errno;
    if (output)
        fclose(output);
    errno = saved;
    file->failed_step = 1;
failed_open:
    if (!file->failed_step)
        file->failed_step = 3;
    return -1;
}

/* Direct overwrite has already changed the file when a write fails. Preserve
   its complete kept result elsewhere before allowing the batch to continue. */
static int many_overwrite_recover(struct ManyFile *file, char *buf) {
    static uint64_t serial;
    char recovery[MDXMAXPATHLEN*2+96], why[MDXMAXPATHLEN*2+192];
    int saved, fd, location;
    FILE *output;
    __atomic_add_fetch(&ManyOverwriting,1,__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&ManyInterrupted,__ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&ManyOverwriting,1,__ATOMIC_SEQ_CST);
        many_park();
    }
    if (!many_overwrite_file(file,buf)) {
        __atomic_sub_fetch(&ManyOverwriting,1,__ATOMIC_SEQ_CST);
        return 0;
    }
    saved = errno;
    if (file->failed_step != 1) {
        __atomic_sub_fetch(&ManyOverwriting,1,__ATOMIC_SEQ_CST);
        return -1;
    }
    for (location=0; location<2; location++) {
        uint64_t ticket = __atomic_fetch_add(&serial,1,__ATOMIC_SEQ_CST);
        snprintf(recovery,sizeof(recovery),"%s/rling-recovery-%d-%"PRIu64".txt",
                location ? "." : TempPath,getpid(),ticket);
        fd = open(recovery,O_WRONLY | O_CREAT | O_EXCL
#ifdef O_BINARY
                  | O_BINARY
#endif
                  ,0600);
        if (fd < 0)
            continue;
        output = fdopen(fd,"wb");
        if (!output) {
            close(fd);
            unlink(recovery);
            continue;
        }
        {
            int failed = many_write_kept(file,output,buf);
            if (fflush(output))
                failed = 1;
#ifdef _WIN32
            if (!FlushFileBuffers((HANDLE)_get_osfhandle(fd)))
                failed = 1;
#else
            if (fsync(fd))
                failed = 1;
#endif
            if (fclose(output))
                failed = 1;
            if (failed) {
                unlink(recovery);
                continue;
            }
        }
        snprintf(why,sizeof(why),"in-place write failed; original may be partial; complete result saved to \"%s\"",
                recovery);
        many_file_error(file,file->path,why,saved);
        __atomic_sub_fetch(&ManyOverwriting,1,__ATOMIC_SEQ_CST);
        return -1;
    }
    fprintf(stderr,"\nCannot preserve the complete result of failed in-place write \"%s\"; stopping for data safety.\n",
            file->path);
    __atomic_sub_fetch(&ManyOverwriting,1,__ATOMIC_SEQ_CST);
    fatal_exit();
    return -1;
}
static void many_write(struct ManyFiles *set, uint64_t lines, int jobs) {
    size_t i;
    uint64_t index = 0;

    /* Sortlist is in input order, so each file owns one contiguous range. */
    for (i=0; i<set->count; i++) {
        struct ManyFile *file = &set->files[i];
        uint64_t removed = 0;
        file->sl_first = index;
        while (index < lines) {
            uint64_t raw = (uint64_t)Sortlist[index];
            if ((uint64_t)((char *)(raw & ~MANY_DELETED) - Fileinmem) >= file->end)
                break;
            removed += raw >> 63;
            index++;
        }
        file->sl_end = index;
        file->lines_kept = index - file->sl_first - removed;
    }
    many_cleanup_begin(set,jobs);
    if (!ManyStageAll) {
        many_pool(set,jobs,"Writing  ",many_overwrite_recover,MANY_WRITE_BUFFER);
        goto finished;
    }
    many_pool(set,jobs,"Writing  ",many_stage_file,MANY_WRITE_BUFFER);
    /* Stage every result before replacing any input. */
    many_pool(set,jobs,"Verifying",many_verify_file,0);
    many_pool(set,jobs,"Replacing",many_replace_file,0);
finished:
    Write_global = 0;
    for (i=0; i<set->count; i++) {
        if (set->files[i].failed) {
            set->files[i].lines_kept = set->files[i].lines_in;
            set->files[i].bytes_out = (uint64_t)set->files[i].original.st_size;
        }
        Write_global += set->files[i].lines_kept;
    }
    many_discard_outputs(set);
    many_cleanup_end();
    many_free_temporaries(set);
    many_report(set);
    for (i=0; i<set->count; i++)
        free(set->files[i].path);
    free(set->files);
}

#endif
