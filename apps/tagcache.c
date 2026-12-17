/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2005 by Miika Pekkarinen
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/

/*
 *                    TagCache API
 *
 *       ----------x---------x------------------x-----
 *                 |         |                  |              External
 * +---------------x-------+ |       TagCache   |              Libraries
 * | Modification routines | |         Core     |
 * +-x---------x-----------+ |                  |
 *   | (R/W)   |             |                  |           |
 *   |  +------x-------------x-+  +-------------x-----+     |
 *   |  |                      x==x Filters & clauses |     |
 *   |  | Search routines      |  +-------------------+     |
 *   |  |                      x============================x DirCache
 *   |  +-x--------------------+                            | (optional)
 *   |    | (R)                                             |
 *   |    | +-------------------------------+  +---------+  |
 *   |    | | DB Commit (sort,unique,index) |  |         |  |
 *   |    | +-x--------------------------x--+  | Control |  |
 *   |    |   | (R/W)                    | (R) | Thread  |  |
 *   |    |   | +----------------------+ |     |         |  |
 *   |    |   | | TagCache DB Builder  | |     +---------+  |
 *   |    |   | +-x-------------x------+ |                  |
 *   |    |   |   | (R)         | (W)    |                  |
 *   |    |   |   |          +--x--------x---------+        |
 *   |    |   |   |          | Temporary Commit DB |        |
 *   |    |   |   |          +---------------------+        |
 * +-x----x-------x--+                                      |
 * | TagCache RAM DB x==\(W) +-----------------+            |
 * +-----------------+   \===x                 |            |
 *   |    |   |   |      (R) |  Ram DB Loader  x============x DirCache
 * +-x----x---x---x---+   /==x                 |            | (optional)
 * | Tagcache Disk DB x==/   +-----------------+            |
 * +------------------+                                     |
 *
 */

#if !defined(PLUGIN)

/*#define LOGF_ENABLE*/
/*#define LOGF_CLAUSES define to enable logf clause matching (LOGF_ENABLE req'd) */

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#ifdef APPLICATION
#include <unistd.h> /* readlink() */
#include <limits.h> /* PATH_MAX */
#if !defined(__PCTOOL__) && !defined(PLUGIN)
#include "mv.h"   /* volume_size() */
#endif
#endif
#include "config.h"
#include "ata_idle_notify.h"
#include "thread.h"
#include "kernel.h"
#include "system.h"
#include "logf.h"
#include "string-extra.h"
#include "usb.h"
#include "metadata.h"
#include "tagcache.h"
#include "yesno.h"
#ifdef TAGCACHE_LOWMEM
#include "splash.h"
#include "action.h"
#include "audio.h"
#endif
#include "core_alloc.h"
#include "crc32.h"
#include "misc.h"
#include "settings.h"
#include "dir.h"
#include "pathfuncs.h"
#include "debug.h"
#include "dircache.h"
#include "errno.h"
#if !defined(__PCTOOL__) && defined(TAGCACHE_LOWMEM)
#include "backlight.h"
#endif

#ifndef __PCTOOL__
#include "lang.h"
#include "eeprom_settings.h"
#endif
#define USR_CANCEL false
#else/*!defined(PLUGIN)*/
#define USR_CANCEL (tc_stat.commit_delayed == true)
#endif /*!defined(PLUGIN)*/
/*
 * Define this to support non-native endian tagcache files.
 * Databases are always written in native endian so this is
 * basically only necessary to support databases generated
 * by the PC database tool.
 *
 * Adds around 0.5-1.0k of code.
 */
#define TAGCACHE_SUPPORT_FOREIGN_ENDIAN

/* Allow a little drift to the filename ordering (should not be too high/low). */
#define POS_HISTORY_COUNT 4

/* How much to pre-load entries while committing to prevent seeking. */
#ifdef TAGCACHE_LOWMEM
#define IDX_BUF_DEPTH 16
#else
#define IDX_BUF_DEPTH 64
#endif

/* Tag Cache Header version 'TCHxx'. Increment when changing internal structures. */
#define TAGCACHE_MAGIC  0x54434810

/* Dump store/restore header version 'TCSxx'. */
#define TAGCACHE_STATEFILE_MAGIC 0x54435301

/* How much to allocate extra space for ramcache. */
#define TAGCACHE_RESERVE 32768

/*
 * Define how long one entry must be at least (longer -> less memory at commit).
 * Must be at least 4 bytes in length for correct alignment.
 */
#define TAGFILE_ENTRY_CHUNK_LENGTH   8

/* Used to guess the necessary buffer size at commit. */
#define TAGFILE_ENTRY_AVG_LENGTH   16

/* Max events in the internal tagcache command queue. */
#define TAGCACHE_COMMAND_QUEUE_LENGTH 32

/* Idle time before committing events in the command queue. */
#define TAGCACHE_COMMAND_QUEUE_COMMIT_DELAY  HZ*2

/* Dont commit database_tmp data. */
#define TAGCACHE_FILE_NOCOMMIT  "database_commit.ignore"

/* Temporary database containing new tags to be committed to the main db. */
#define TAGCACHE_FILE_TEMP       "database_tmp.tcd"

/* The main database master index and numeric data. */
#define TAGCACHE_FILE_MASTER     "database_idx.tcd"

/* The main database string data. */
#define TAGCACHE_FILE_INDEX      "database_%d.tcd"

/* ASCII dumpfile of the DB contents. */
#define TAGCACHE_FILE_CHANGELOG  "database_changelog.txt"

/* Serialized DB. */
#define TAGCACHE_STATEFILE       "database_state.tcd"

/* Flags */
#define FLAG_DELETED     0x0001  /* Entry has been removed from db */
#define FLAG_DIRCACHE    0x0002  /* Filename is a dircache pointer */
#define FLAG_DIRTYNUM    0x0004  /* Numeric data has been modified */
#define FLAG_TRKNUMGEN   0x0008  /* Track number has been generated  */
#define FLAG_RESURRECTED 0x0010  /* Statistics data has been resurrected */

#ifdef __PCTOOL__
#define yield() do { } while(0)
#define sim_sleep(timeout) do { } while(0)
#define do_timed_yield() do { } while(0)
static void db_log(const char *prefix, const char *msg);
#endif

#ifdef __PCTOOL__
#define DB_LOG(__prefix, __file) db_log(__prefix, __file)
#else
#define DB_LOG(...)
#endif

#ifndef __PCTOOL__
/* Tag Cache thread. */
static struct event_queue tagcache_queue SHAREDBSS_ATTR;
#ifdef TAGCACHE_LOWMEM
static volatile unsigned int builds_done; /* tagcache_build_now() */
static volatile bool scan_cancelled;      /* Back in tagcache_build_now() */
/* What the tagcache thread is doing, for the progress screens. Without it
 * the Database menu took the last scan's count for a build in progress,
 * with no build running, and the screen timed out (user, 2026-12-16). */
enum build_phase { BUILD_IDLE = 0, BUILD_SCAN, BUILD_COMMIT, BUILD_CHECK_DELETED };
static volatile enum build_phase build_phase;
static int scan_total_hint;     /* entries the last complete scan walked */
static volatile int check_total_count;  /* entries the removed-files check reads */
/* One bit per master index entry, set when the update scan finds its file.
 * The entries still clear after a complete scan are the removed files:
 * this replaces a file_exists() per entry, a FAT directory search each. */
static int seen_handle;
static unsigned int seen_count;
static bool seen_incomplete;    /* a folder could not be opened */
static bool commit_failed;      /* the last commit gave up */
static bool commit_no_memory;   /* ...because tempbuf was too small */
static bool no_memory_notice;   /* not saved for lack of memory, not told yet */
static bool tempbuf_overflow;   /* tempbuf_insert() ran out of room */
#define TAGCACHE_FILE_COMMITMEM "database_mem.txt"
static bool seen_scan_complete; /* every search root was walked to the end */
#define TC_SEEN_BITMAP
/* walked-entry count of the last complete scan: the progress denominator */
#define TAGCACHE_FILE_SCANCOUNT "database_scan.txt"
#ifndef PLUGIN
/* How long each step of a build took, appended to database_time.txt, to
 * compare firmware versions on the same card. */
#define TC_BUILD_TIMES
#define TAGCACHE_FILE_TIMES "database_time.txt"
/* A filter of the filenames in the database, made at the first file the
 * update scan does not find: a file new to the database read the whole
 * filename index to say so, then the next lookup started over from its
 * beginning. Two bits of 64 K per name (10,000 files: ~7 % false hits,
 * which only search as before). */
#define TC_FNAME_FILTER
#define FNAME_FILTER_BYTES 8192
static int fname_filter_handle;
static bool fname_filter_tried;
#define TC_TIMES_MAX_SIZE 16384
static struct build_times {
    long start, scan_end, commit_end, check_end;
    long tag_ticks[TAG_COUNT];
    unsigned long tag_card;     /* bit per tag sorted on the card */
    unsigned long tag_kept;     /* bit per tag whose file was left as it was */
    unsigned long tag_merge;    /* bit per tag merged into its old file */
    int idx_depth;      /* fewest master entries a pass held (idx_bigbuf) */
    /* where the scan's time goes; summed ticks (10 ms) over many calls */
    long t_dir;         /* opening folders, reading their entries */
    long t_ignore;      /*   of which looking for database.ignore */
    long t_add;         /* add_tagcache() in all */
    long t_probe;       /*   is it a music file (extension) */
    long t_find;        /*   is it in the database (filename index) */
    long t_index;       /*   its modification time (master index) */
    int n_known;        /* files found in the database */
    int n_missed;       /* files searched for and not found */
    int n_filtered;     /* files the filter said were new, unsearched */
    int files;          /* entries the scan walked */
    int new_entries;    /* entries the commit added */
    int deleted;        /* entries the removed-files step deleted */
    bool rebuild;
    bool committed;
    bool check_bitmap;  /* removed files found by the scan's bitmap, not by
                           looking up every file */
} bt;
#endif
#endif
#ifdef TAGCACHE_LOWMEM
static long tagcache_stack[(DEFAULT_STACK_SIZE + 0x1400)/sizeof(long)];
#else
static long tagcache_stack[(DEFAULT_STACK_SIZE + 0x4000)/sizeof(long)];
#endif
static const char tagcache_thread_name[] = "tagcache";
#endif

/* Previous path when scanning directory tree recursively. */
static char curpath[TAGCACHE_BUFSZ];
/* Shared buffer for several build_index fns to reduce stack usage */
static char build_idx_buf[TAGCACHE_BUFSZ];
static const long build_idx_bufsz = sizeof(build_idx_buf);
/* Used when removing duplicates. */
static char *tempbuf;     /* Allocated when needed. */
static long tempbufidx;   /* Current location in buffer. */
static size_t tempbuf_size; /* Buffer size (TEMPBUF_SIZE). */
static long tempbuf_left; /* Buffer space left. */
static long tempbuf_pos;
#ifndef __PCTOOL__
static int tempbuf_handle;
#endif

#define SORTED_TAGS_COUNT 9
#define TAGCACHE_IS_UNIQUE(tag) (BIT_N(tag) & TAGCACHE_UNIQUE_TAGS)
#define TAGCACHE_IS_SORTED(tag) (BIT_N(tag) & TAGCACHE_SORTED_TAGS)
#define TAGCACHE_IS_NUMERIC_OR_NONUNIQUE(tag) \
    (BIT_N(tag) & (TAGCACHE_NUMERIC_TAGS | ~TAGCACHE_UNIQUE_TAGS))
/* Tags we want to get sorted (loaded to the tempbuf). */
#define TAGCACHE_SORTED_TAGS ((1LU << tag_artist) | (1LU << tag_album) | \
    (1LU << tag_genre) | (1LU << tag_composer) | (1LU << tag_comment) | \
    (1LU << tag_albumartist) | (1LU << tag_grouping) | (1LU << tag_title) | \
    (1LU << tag_virt_canonicalartist))

/* Uniqued tags (we can use these tags with filters and conditional clauses). */
#define TAGCACHE_UNIQUE_TAGS ((1LU << tag_artist) | (1LU << tag_album) | \
    (1LU << tag_genre) | (1LU << tag_composer) | (1LU << tag_comment) | \
    (1LU << tag_albumartist) | (1LU << tag_grouping) | \
    (1LU << tag_virt_canonicalartist))

/* String presentation of the tags defined in tagcache.h. Must be in correct order! */
static const char * const tags_str[] = { "artist", "album", "genre", "title",
    "filename", "composer", "comment", "albumartist", "grouping", "year",
    "discnumber", "tracknumber", "canonicalartist", "bitrate", "length",
    "playcount", "rating", "playtime", "lastplayed", "commitid", "mtime",
    "lastelapsed", "lastoffset"
#if !defined(LOGF_ENABLE) || !defined(LOGF_CLAUSES)
};
#define logf_clauses(...) do { } while(0)
#else /* strings for logf debugging */
    "tag_virt_basename", "tag_virt_length_min", "tag_virt_length_sec",
    "tag_virt_playtime_min", "tag_virt_playtime_sec",
    "tag_virt_entryage", "tag_virt_autoscore"
};
/* more debug strings */
static const char * const tag_type_str[] = {
    [clause_none] = "clause_none", [clause_is] = "clause_is",
    [clause_is_not] = "clause_is_not", [clause_gt] = "clause_gt",
    [clause_gteq] = "clause_gteq", [clause_lt] = "clause_lt",
    [clause_lteq] = "clause_lteq", [clause_contains] = "clause_contains",
    [clause_not_contains] = "clause_not_contains",
    [clause_begins_with] = "clause_begins_with",
    [clause_not_begins_with] = "clause_not_begins_with",
    [clause_ends_with] = "clause_ends_with",
    [clause_not_ends_with] = "clause_not_ends_with",
    [clause_oneof] = "clause_oneof",
    [clause_contains_oneof] = "clause_contains_oneof",
    [clause_begins_oneof] = "clause_begins_oneof",
    [clause_ends_oneof] = "clause_ends_oneof",
    [clause_not_oneof] = "clause_not_oneof",
    [clause_not_contains_oneof] = "clause_not_contains_oneof",
    [clause_not_begins_oneof] = "clause_not_begins_oneof",
    [clause_not_ends_oneof] = "clause_not_ends_oneof",
    [clause_logical_or] = "clause_logical_or"
 };
#define logf_clauses logf
#endif /* !defined(LOGF_ENABLE) || !defined(LOGF_CLAUSES) */

#if defined(PLUGIN)
char *itoa_buf(char *buf, size_t bufsz, long int i)
{
    snprintf(buf, bufsz, "%ld", i);
    return buf;
}
#endif

/* Status information of the tagcache. */
static struct tagcache_stat tc_stat;

/* Queue commands. */
enum tagcache_queue {
    Q_STOP_SCAN = 0,
    Q_START_SCAN,
    Q_IMPORT_CHANGELOG,
    Q_UPDATE,
    Q_REBUILD,
#ifdef TAGCACHE_LOWMEM
    Q_RUNTIME_STATS,
#endif

    /* Internal tagcache command queue. */
    CMD_UPDATE_MASTER_HEADER,
    CMD_UPDATE_NUMERIC,
};

struct tagcache_command_entry {
    int32_t command;
    int32_t idx_id;
    int32_t tag;
    int32_t data;
};

#ifndef __PCTOOL__
static struct tagcache_command_entry command_queue[TAGCACHE_COMMAND_QUEUE_LENGTH];
static volatile int command_queue_widx = 0;
static volatile int command_queue_ridx = 0;
static struct mutex command_queue_mutex SHAREDBSS_ATTR;
#endif

/* Tag database structures. */

/* Variable-length tag entry in tag files. */
struct tagfile_entry {
    int32_t tag_length;  /* Length of the data in bytes including '\0' */
    int32_t idx_id;      /* Corresponding entry location in index file of not unique tags */
    char tag_data[0];  /* Begin of the tag data */
};

/* Fixed-size tag entry in master db index. */
struct index_entry {
    int32_t tag_seek[TAG_COUNT]; /* Location of tag data or numeric tag data */
    int32_t flag;                /* Status flags */
};

/* Header is the same in every file. */
struct tagcache_header {
    int32_t magic;       /* Header version number */
    int32_t datasize;    /* Data size in bytes */
    int32_t entry_count; /* Number of entries in this file */
};

struct master_header {
    struct tagcache_header tch;
    int32_t serial; /* Increasing counting number */
    int32_t commitid; /* Number of commits so far */
    int32_t dirty;
};

static struct master_header current_tcmh;

#ifdef HAVE_TC_RAMCACHE

#define TC_ALIGN_PTR(p, type, gap_out_p) \
    ({ typeof (p) __p = (p);                                  \
       typeof (p) __palgn = ALIGN_UP(__p, __alignof__(type)); \
       *(gap_out_p) = (char *)__palgn - (char *)__p;          \
       __palgn; })

#define IF_TCRCDC(...) IF_DIRCACHE(__VA_ARGS__)

#ifdef HAVE_DIRCACHE
#define tcrc_dcfrefs \
    ((struct dircache_fileref *)(tcramcache.hdr->tags[tag_filename] + \
                                  sizeof (struct tagcache_header)))
#endif /* HAVE_DIRCACHE */

/* Header is created when loading database to ram. */
struct ramcache_header {
    char *tags[TAG_COUNT];       /* Tag file content (dcfrefs if tag_filename) */
    int entry_count[TAG_COUNT];  /* Number of entries in the indices. */
    struct index_entry indices[0]; /* Master index file content */
};

#ifdef HAVE_EEPROM_SETTINGS
struct statefile_header {
    int32_t magic;                /* Statefile version number */
    struct master_header mh;      /* Header from the master index */
    struct ramcache_header *hdr;  /* Old load address of hdr for relocation */
    struct tagcache_stat tc_stat;
};
#endif /* HAVE_EEPROM_SETTINGS */

/* In-RAM ramcache structure (not persisted) */
static struct tcramcache
{
    struct ramcache_header *hdr;      /* allocated ramcache_header */
    int handle;                       /* buffer handle */
} tcramcache;

static inline void tcrc_buffer_lock(void)
{
    core_pin(tcramcache.handle);
}

static inline void tcrc_buffer_unlock(void)
{
    core_unpin(tcramcache.handle);
}

#else /* ndef HAVE_TC_RAMCACHE */

#define IF_TCRCDC(...)

#endif /* HAVE_TC_RAMCACHE */

/**
 * Full tag entries stored in a temporary file waiting
 * for commit to the cache. */
struct temp_file_entry {
    int32_t tag_offset[TAG_COUNT];
    int16_t tag_length[TAG_COUNT];
    int32_t flag;
    int32_t data_length;
};

struct tempbuf_id_list {
    long id;
    struct tempbuf_id_list *next;
};

struct tempbuf_searchidx {
    long idx_id;
    char *str;
    int seek;
    struct tempbuf_id_list idlist;
};

/* Lookup buffer for fixing messed up index while after sorting. */
static long commit_entry_count;
static long lookup_buffer_depth;
static struct tempbuf_searchidx **lookup;

/* Used when building the temporary file. */
static int cachefd = -1, filenametag_fd;
#ifdef TC_BUILD_TIMES
/* The master index, open for the whole update scan like filenametag_fd.
 * get_index() opened, read and closed it for every file: a search of
 * /.rockbox on the card each time. */
static int scan_masterfd = -1;
#endif
static int total_entry_count = 0;
static int data_size = 0;
static int processed_dir_count;

/* Thread safe locking */
static volatile int write_lock;
static volatile int read_lock;

static bool delete_entry(long idx_id);

static inline void str_setlen(char *buf, size_t len)
{
    buf[len] = '\0';
}

const char* tagcache_tag_to_str(int tag)
{
    return tags_str[tag];
}

#ifdef TAGCACHE_SUPPORT_FOREIGN_ENDIAN
static void swap_tagfile_entry(struct tagfile_entry *buf)
{
    if (tc_stat.econ)
    {
        buf->tag_length = swap32(buf->tag_length);
        buf->idx_id = swap32(buf->idx_id);
    }
}

static void swap_index_entry(struct index_entry *buf)
{
    if (tc_stat.econ)
    {
        for (int i = 0; i < TAG_COUNT; ++i)
            buf->tag_seek[i] = swap32(buf->tag_seek[i]);
        buf->flag = swap32(buf->flag);
    }
}

static void swap_tagcache_header(struct tagcache_header *buf)
{
    if (tc_stat.econ)
    {
        buf->magic = swap32(buf->magic);
        buf->datasize = swap32(buf->datasize);
        buf->entry_count = swap32(buf->entry_count);
    }
}

static void swap_master_header(struct master_header *buf)
{
    if (tc_stat.econ)
    {
        swap_tagcache_header(&buf->tch);
        buf->serial = swap32(buf->serial);
        buf->commitid = swap32(buf->commitid);
        buf->dirty = swap32(buf->dirty);
    }
}
#else
static void swap_tagfile_entry(struct tagfile_entry *buf) { (void)buf; }
static void swap_index_entry(struct index_entry *buf) { (void)buf; }
static void swap_tagcache_header(struct tagcache_header *buf) { (void)buf; }
static void swap_master_header(struct master_header *buf) { (void)buf; }
#endif

static ssize_t read_tagfile_entry(int fd, struct tagfile_entry *buf)
{
    ssize_t ret = read(fd, buf, sizeof(*buf));
    if (ret == sizeof(*buf) && tc_stat.econ)
        swap_tagfile_entry(buf);

    return ret;
}

static ssize_t write_tagfile_entry(int fd, struct tagfile_entry *buf)
{
    struct tagfile_entry e = *buf;

    swap_tagfile_entry(&e);

    return write(fd, &e, sizeof(e));
}

enum e_read_errors {
    e_SUCCESS = 0,
    e_SUCCESS_LEN_ZERO = 1,
    e_ENTRY_SIZEMISMATCH,
    e_TAG_TOOLONG,
    e_TAG_SIZEMISMATCH
};

static enum e_read_errors
read_tagfile_entry_and_tag(int fd, struct tagfile_entry *tfe,
                           char* buf, int bufsz)
{
    if (read_tagfile_entry(fd, tfe) != sizeof(struct tagfile_entry))
        return e_ENTRY_SIZEMISMATCH;

    long tag_length = tfe->tag_length;
    if (tag_length >= bufsz)
        return e_TAG_TOOLONG;

    if (tag_length > 0 && read(fd, buf, tag_length) != tag_length)
        return e_TAG_SIZEMISMATCH;

    str_setlen(buf, tag_length);
    return (tag_length > 0 && *buf) ? e_SUCCESS : e_SUCCESS_LEN_ZERO;
}

static ssize_t read_index_entries(int fd, struct index_entry *buf, size_t count)
{
    ssize_t ret = read(fd, buf, sizeof(*buf) * count);
    for (ssize_t i = 0; i < ret; i += sizeof(*buf))
        swap_index_entry(buf++);

    return ret;
}

static ssize_t write_index_entries(int fd, struct index_entry *buf, size_t count)
{
#ifdef TAGCACHE_SUPPORT_FOREIGN_ENDIAN
    ssize_t ret = 0;
    for (; count > 0; count--)
    {
        struct index_entry e = *buf++;
        swap_index_entry(&e);

        ssize_t rc = write(fd, &e, sizeof(e));
        if (rc < 0)
            return rc;
        ret += rc;
    }

    return ret;
#else
    return write(fd, buf, sizeof(*buf) * count);
#endif
}

static ssize_t read_tagcache_header(int fd, struct tagcache_header *buf)
{
    ssize_t ret = read(fd, buf, sizeof(*buf));
    if (ret == sizeof(*buf))
        swap_tagcache_header(buf);

    return ret;
}

static ssize_t write_tagcache_header(int fd, struct tagcache_header *buf)
{
    struct tagcache_header e = *buf;
    swap_tagcache_header(&e);
    return write(fd, &e, sizeof(e));
}

static ssize_t read_master_header(int fd, struct master_header *buf)
{
    ssize_t ret = read(fd, buf, sizeof(*buf));
    if (ret == sizeof(*buf))
        swap_master_header(buf);

    return ret;
}

static ssize_t write_master_header(int fd, struct master_header *buf)
{
    struct master_header e = *buf;
    swap_master_header(&e);
    return write(fd, &e, sizeof(e));
}

/*
 * open_db_fd and remove_db_file are noinline to minimize stack usage
 */
static int NO_INLINE open_db_fd(const char* filename, int mode)
{
    char buf[MAX_PATH];

    if(mode & O_CREAT)
    {
        if (mkdir(tc_stat.db_path) < 0 && errno != EEXIST)
            return -1;
    }

    return open_pathfmt(buf, sizeof(buf), mode, "%s/%s",
                        tc_stat.db_path, filename);
}

static int NO_INLINE remove_db_file(const char* filename)
{
    char buf[MAX_PATH];

    snprintf(buf, sizeof(buf), "%s/%s",
             tc_stat.db_path, filename);

    return remove(buf);
}

static int open_tag_fd(struct tagcache_header *hdr, int tag, bool write)
{
    int fd;
    char fname[MAX_PATH];

    if (TAGCACHE_IS_NUMERIC(tag) || tag < 0 || tag >= TAG_COUNT)
        return -1;

    fd = open_pathfmt(fname, sizeof(fname),
                      write ? O_RDWR : O_RDONLY, "%s/" TAGCACHE_FILE_INDEX,
                      tc_stat.db_path, tag);
    if (fd < 0)
    {
        logf("%s failed: tag=%d write=%d file= " TAGCACHE_FILE_INDEX,
             __func__, tag, write, tag);
        tc_stat.ready = false;
        return fd;
    }

    /* Check the header. */
    if (read_tagcache_header(fd, hdr) != sizeof(struct tagcache_header) ||
        hdr->magic != TAGCACHE_MAGIC)
    {
        logf("header error");
        tc_stat.ready = false;
        close(fd);
        return -2;
    }

    return fd;
}

static int open_master_fd(struct master_header *hdr, bool write)
{
    int fd;
    int rc;

    fd = open_db_fd(TAGCACHE_FILE_MASTER, write ? O_RDWR : O_RDONLY);
    if (fd < 0)
    {
        logf("master file open failed for R/W");
        tc_stat.ready = false;
        return fd;
    }

    rc = read(fd, hdr, sizeof(struct master_header));
    if (rc != sizeof(struct master_header))
    {
        logf("master file read failed");
        close(fd);
        return -1;
    }

    /* Tagcache files can have either endianness. A device will always
     * create files in its native endianness, but we accept non-native
     * endian files for compatibility reasons. */
    if (hdr->tch.magic == TAGCACHE_MAGIC)
        tc_stat.econ = false;
#ifdef TAGCACHE_SUPPORT_FOREIGN_ENDIAN
    else if (hdr->tch.magic == swap32(TAGCACHE_MAGIC))
    {
        tc_stat.econ = true;
        swap_master_header(hdr);
    }
#endif
    else
    {
        logf("master file bad magic: %08lx\n", (unsigned long)hdr->tch.magic);
        close(fd);
        return -2;
    }

    return fd;
}

static void remove_files(void)
{
    int i;
    char buf[MAX_PATH];
    const int bufsz = sizeof(buf);
    logf("%s", __func__);

    tc_stat.ready = false;
    tc_stat.ramcache = false;
    tc_stat.econ = false;
    remove_db_file(TAGCACHE_FILE_MASTER);
    for (i = 0; i < TAG_COUNT; i++)
    {
        if (TAGCACHE_IS_NUMERIC(i))
            continue;

        snprintf(buf, bufsz, "%s/" TAGCACHE_FILE_INDEX,
                 tc_stat.db_path, i);
        remove(buf);
    }
}

static bool check_all_headers(void)
{
    struct master_header myhdr;
    struct tagcache_header tch;
    int tag;
    int fd;

    if ( (fd = open_master_fd(&myhdr, false)) < 0)
        return false;

    close(fd);
    if (myhdr.dirty)
    {
        logf("tagcache is dirty!");
        return false;
    }

    memcpy(&current_tcmh, &myhdr, sizeof(struct master_header));

    for (tag = 0; tag < TAG_COUNT; tag++)
    {
        if (TAGCACHE_IS_NUMERIC(tag))
            continue;

        if ( (fd = open_tag_fd(&tch, tag, false)) < 0)
            return false;

        close(fd);
    }

    return true;
}

static bool update_master_header(void)
{
    struct master_header myhdr;
    int fd;

    if (!tc_stat.ready)
        return false;

    if ( (fd = open_master_fd(&myhdr, true)) < 0)
        return false;

    myhdr.serial = current_tcmh.serial;
    myhdr.commitid = current_tcmh.commitid;
    myhdr.dirty = current_tcmh.dirty;

    /* Write it back */
    lseek(fd, 0, SEEK_SET);
    write_master_header(fd, &myhdr);
    close(fd);

    return true;
}

#if !defined(PLUGIN)
#ifndef __PCTOOL__
static bool do_timed_yield(void)
{
    /* Sorting can lock up for quite a while, so yield occasionally */
    static long wakeup_tick = 0;
    if (TIME_AFTER(current_tick, wakeup_tick))
    {
        yield();
        wakeup_tick = current_tick + (HZ/25);
        return true;
    }
    return false;
}
#endif /* __PCTOOL__ */

static void allocate_tempbuf(void)
{
    /* Yeah, malloc would be really nice now :) */
    size_t size;
    tempbuf_size = 0;

#ifdef __PCTOOL__
    size = 32*1024*1024;
    tempbuf = malloc(size);
    if (tempbuf)
        tempbuf_size = size;
#else /* !__PCTOOL__ */
    /* Need to pass dummy ops to prevent the buffer being moved
     * out from under us, since we yield during the tagcache commit. */
    tempbuf_handle = core_alloc_maximum(&size, &buflib_ops_locked);
    if (tempbuf_handle > 0)
    {
        tempbuf = core_get_data(tempbuf_handle);
        tempbuf_size = size;
    }
#endif /* __PCTOOL__ */

}

static void free_tempbuf(void)
{
    if (tempbuf_size == 0)
        return ;

#ifdef __PCTOOL__
    free(tempbuf);
#else
    tempbuf_handle = core_free(tempbuf_handle);
#endif
    tempbuf = NULL;
    tempbuf_size = 0;
}

#ifdef TC_SEEN_BITMAP
static void seen_free(void)
{
    if (seen_handle > 0)
        seen_handle = core_free(seen_handle);
    seen_count = 0;
}

static void seen_alloc(unsigned int count)
{
    seen_free();
    if (count == 0)
        return;
    size_t size = (count + 7) / 8;  /* 10,000 files: 1.25 KiB */
    seen_handle = core_alloc_ex(size, &buflib_ops_locked);
    if (seen_handle > 0)
    {
        memset(core_get_data(seen_handle), 0, size);
        seen_count = count;
    }
}

static void seen_mark(long idx_id)
{
    if (seen_handle > 0 && idx_id >= 0 && (unsigned long)idx_id < seen_count)
    {
        unsigned char *bits = core_get_data(seen_handle);
        bits[idx_id >> 3] |= 1 << (idx_id & 7);
    }
}

static void scan_hint_load(void)
{
    char buf[12];
    scan_total_hint = 0;
    int fd = open_db_fd(TAGCACHE_FILE_SCANCOUNT, O_RDONLY);
    if (fd < 0)
        return;
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0)
    {
        buf[n] = '\0';
        scan_total_hint = MAX(0, atoi(buf));
    }
}

static void scan_hint_save(int count)
{
    char buf[12];
    int fd = open_db_fd(TAGCACHE_FILE_SCANCOUNT, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return;
    int n = snprintf(buf, sizeof(buf), "%d\n", count);
    write(fd, buf, n);
    close(fd);
    scan_total_hint = count;
}

static void build_begin(void)
{
    scan_hint_load();
    seen_incomplete = false;
    commit_failed = false;
    commit_no_memory = false;
    seen_scan_complete = false;
    check_total_count = 0;
    build_phase = BUILD_SCAN;
#ifdef TC_BUILD_TIMES
    memset(&bt, 0, sizeof(bt));
    bt.start = current_tick;
#endif
}

#ifdef TC_BUILD_TIMES
/* ticks as seconds with one decimal */
static int times_put(char *buf, int size, const char *what, long ticks)
{
    if (ticks < 0)
        ticks = 0;
    long tenths = ticks * 10 / HZ;
    return snprintf(buf, size, "%s %ld.%lds", what, tenths / 10, tenths % 10);
}

static void NO_INLINE build_times_write(void)
{
    char line[128];
    long end = current_tick;
    long scan_end = bt.scan_end ? bt.scan_end : end;
    int fd = open_db_fd(TAGCACHE_FILE_TIMES, O_WRONLY | O_CREAT | O_APPEND);
    if (fd < 0)
        return;
    if (lseek(fd, 0, SEEK_END) > TC_TIMES_MAX_SIZE)
    {
        close(fd);
        fd = open_db_fd(TAGCACHE_FILE_TIMES, O_WRONLY | O_CREAT | O_TRUNC);
        if (fd < 0)
            return;
    }

    int n = snprintf(line, sizeof(line), "%s #%u: ",
                     bt.rebuild ? "rebuild" : "update", builds_done + 1);
    n += times_put(line + n, sizeof(line) - n, "total", end - bt.start);
    write(fd, line, n);
    write(fd, "\n", 1);

    n = times_put(line, sizeof(line), " scan", scan_end - bt.start);
    n += snprintf(line + n, sizeof(line) - n, " (files %d%s)\n", bt.files,
                  scan_cancelled ? ", stopped" : "");
    write(fd, line, n);
    n = times_put(line, sizeof(line), "  folders", bt.t_dir);
    n += times_put(line + n, sizeof(line) - n, " (ignore", bt.t_ignore);
    line[n++] = ')';
    n += times_put(line + n, sizeof(line) - n, ", type", bt.t_probe);
    n += times_put(line + n, sizeof(line) - n, ", lookup", bt.t_find);
    n += times_put(line + n, sizeof(line) - n, ", mtime", bt.t_index);
    n += snprintf(line + n, sizeof(line) - n, " (known %d, new %d+%d)\n",
                  bt.n_known, bt.n_missed, bt.n_filtered);
    write(fd, line, n);
    n = times_put(line, sizeof(line), "  new/changed",
                  bt.t_add - bt.t_probe - bt.t_find - bt.t_index);
    n += times_put(line + n, sizeof(line) - n, ", other",
                   (scan_end - bt.start) - bt.t_dir - bt.t_add);
    write(fd, line, n);
    write(fd, "\n", 1);

    if (bt.commit_end)
    {
        n = times_put(line, sizeof(line), " commit", bt.commit_end - scan_end);
        n += snprintf(line + n, sizeof(line) - n, " (new %d, idx %d, %s)\n",
                      bt.new_entries, bt.idx_depth,
                      bt.committed ? "saved"
                      : commit_no_memory ? "no memory"
                      : bt.new_entries == 0 ? "nothing new" : "not saved");
        write(fd, line, n);
        for (int i = 0; i < TAG_COUNT; i++)
        {
            if (!bt.tag_ticks[i])
                continue;
            n = snprintf(line, sizeof(line), "  %s", tags_str[i]);
            n += times_put(line + n, sizeof(line) - n, "", bt.tag_ticks[i]);
            n += snprintf(line + n, sizeof(line) - n, "%s%s%s\n",
                          (bt.tag_card & (1UL << i)) ? " card" : "",
                          (bt.tag_merge & (1UL << i)) ? " merge" : "",
                          (bt.tag_kept & (1UL << i)) ? " kept" : "");
            write(fd, line, n);
        }
    }

    if (bt.check_end)
    {
        long from = bt.commit_end ? bt.commit_end : scan_end;
        n = times_put(line, sizeof(line), " delete", bt.check_end - from);
        if (bt.check_bitmap)
            n += snprintf(line + n, sizeof(line) - n, " (bitmap, removed %d)\n",
                          bt.deleted);
        else
            n += snprintf(line + n, sizeof(line) - n, " (file check)\n");
        write(fd, line, n);
    }
    write(fd, "\n", 1);
    close(fd);
}
#endif

static void build_end(void)
{
    seen_free();
#ifdef TC_BUILD_TIMES
    build_times_write();
#endif
    build_phase = BUILD_IDLE;
}
#endif /* TC_SEEN_BITMAP */

#if defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE)
/* find the ramcache entry corresponding to the file indicated by
 * filename and dc (it's corresponding dircache id). */
static long find_entry_ram(const char *filename)
{
    static long last_pos = 0;
    struct dircache_fileref dcfref;

    /* Check if tagcache is loaded into ram. */
    if (!tc_stat.ramcache
        || global_settings.tagcache_ram != TAGCACHE_RAM_ON)
        return -1;

    if (dircache_search(DCS_CACHED_PATH | DCS_UPDATE_FILEREF, &dcfref,
                        filename) <= 0)
    {
        logf("tagcache: file not found.");
        return -1;
    }

    /* Search references */
    int end_pos = current_tcmh.tch.entry_count;
    while (1)
    {
        for (int i = last_pos; i < end_pos; i++)
        {
            do_timed_yield();

            if (!(tcramcache.hdr->indices[i].flag & FLAG_DIRCACHE))
                continue;

            int cmp = dircache_fileref_cmp(&tcrc_dcfrefs[i], &dcfref);
            if (cmp < 3)
                continue;

            last_pos = MAX(0, i - 3);
            return i;
        }

        if (last_pos == 0)
        {
            last_pos = MAX(0, end_pos - 3);
            break;
        }

        end_pos = last_pos;
        last_pos = 0;
    }

    return -1;
}
#endif /* defined (HAVE_TC_RAMCACHE) && defined (HAVE_DIRCACHE) */

#ifdef TC_FNAME_FILTER
static unsigned long fname_hash(const char *str)
{
    unsigned long h = 2166136261UL;     /* FNV-1a */
    while (*str)
    {
        h ^= (unsigned char)*str++;
        h *= 16777619UL;
    }
    return h;
}

static bool fname_filter_has(const char *str)
{
    const unsigned char *bits = core_get_data(fname_filter_handle);
    unsigned long h = fname_hash(str);
    unsigned int a = h & 0xffff, b = (h >> 16) & 0xffff;
    return (bits[a >> 3] & (1 << (a & 7))) && (bits[b >> 3] & (1 << (b & 7)));
}

static void fname_filter_free(void)
{
    if (fname_filter_handle > 0)
        fname_filter_handle = core_free(fname_filter_handle);
    fname_filter_handle = 0;
    fname_filter_tried = false;
}

/* One pass over the filename index: buf is the caller's string buffer. */
static void fname_filter_build(int fd, char *buf, long bufsz)
{
    struct tagfile_entry tfe;

    fname_filter_tried = true;
    fname_filter_handle = core_alloc_ex(FNAME_FILTER_BYTES, &buflib_ops_locked);
    if (fname_filter_handle <= 0)
    {
        fname_filter_handle = 0;
        return;
    }
    unsigned char *bits = core_get_data(fname_filter_handle);
    memset(bits, 0, FNAME_FILTER_BYTES);
    lseek(fd, sizeof(struct tagcache_header), SEEK_SET);
    while (read_tagfile_entry(fd, &tfe) == sizeof(struct tagfile_entry))
    {
        if (tfe.tag_length <= 0 || tfe.tag_length >= bufsz
            || read(fd, buf, tfe.tag_length) != tfe.tag_length)
        {
            /* unreadable: no filter, search every file as before */
            fname_filter_handle = core_free(fname_filter_handle);
            fname_filter_handle = 0;
            return;
        }
        buf[tfe.tag_length - 1] = '\0';
        if (buf[0] == '\0')
            continue;   /* a removed file's name */
        unsigned long h = fname_hash(buf);
        unsigned int a = h & 0xffff, b = (h >> 16) & 0xffff;
        bits[a >> 3] |= 1 << (a & 7);
        bits[b >> 3] |= 1 << (b & 7);
        do_timed_yield();
    }
}
#endif

/* where the last lookup on filenametag_fd stopped; -1 = from the top.
 * Reset whenever filenametag_fd is opened: a place in an older file can
 * be in the middle of an entry of the new one. */
static long find_last_pos = -1;

static long find_entry_disk(const char *filename_raw, bool localfd)
{
    struct tagfile_entry tfe;
    struct tagcache_header tch;
    long last_pos = (localfd || filenametag_fd < 0) ? -1 : find_last_pos;
    long pos_history[POS_HISTORY_COUNT];
    unsigned int pos_history_idx = 0;
    unsigned int i;

    char buf[TAGCACHE_BUFSZ];
    const long bufsz = sizeof(buf);

    int fd;
    int pos = -1;
    long idx = -1;

    bool found = false;

    const char *filename = filename_raw;

#ifdef APPLICATION
    char pathbuf[PATH_MAX]; /* Note: Don't use MAX_PATH here, it's too small */
    if (realpath(filename, pathbuf) == pathbuf)
        filename = pathbuf;
#endif /* APPLICATION */

    if (!tc_stat.ready)
        return -2;

    fd = filenametag_fd;
    if (fd < 0 || localfd)
    {
        if ( (fd = open_tag_fd(&tch, tag_filename, false)) < 0)
            return -1;
    }

#ifdef TC_FNAME_FILTER
    /* the update scan's descriptor: the filter of its names applies */
    bool scan_fd = !localfd && fd == filenametag_fd;
    if (scan_fd && fname_filter_handle > 0 && !fname_filter_has(filename))
    {
#ifdef TC_BUILD_TIMES
        bt.n_filtered++;
#endif
        return -4;      /* surely not in it */
    }
    /* where this search began: a file that is not found leaves it there
     * for the next one, and the search from the top stops at it */
    long start_pos = last_pos;
    bool wrapped = false;
#endif

    check_again:

    if (last_pos > 0) /* pos gets cached to prevent reading from beginning */
        pos = lseek(fd, last_pos, SEEK_SET);
    else /* start back at beginning */
        pos = lseek(fd, sizeof(struct tagcache_header), SEEK_SET);

    long tag_length = strlen(filename) + 1; /* include NULL */

    if (tag_length < bufsz)
    {
        while (true)
        {
#ifdef TC_FNAME_FILTER
            if (wrapped && pos >= start_pos)
                break;  /* the rest was searched first */
#endif
            for (i = pos_history_idx-1; i < pos_history_idx; i--)
                pos_history[i+1] = pos_history[i];
            pos_history[0] = pos;

            if (read_tagfile_entry(fd, &tfe) != sizeof(struct tagfile_entry))
            {
                logf("size mismatch find entry");
                break;
            }
            else
            {
                pos += sizeof(struct tagfile_entry) + tfe.tag_length;
                /* don't read the entry unless the length matches */
                if (tfe.tag_length == tag_length)
                {
                    if(read(fd, buf, tfe.tag_length) != tag_length)
                    {
                        logf("read error #2");
                        close(fd);
                        if (!localfd)
                            filenametag_fd = -1;
                        if (!localfd)
                            find_last_pos = -1;
                        return -3;
                    }
                    if (!strncmp(filename, buf, tag_length))
                    {
                        last_pos = pos_history[pos_history_idx];
                        found = true;
                        idx = tfe.idx_id;
                        break ;
                    }
                }
                else
                    lseek(fd, pos, SEEK_SET);

            }
        }
        if (pos_history_idx < POS_HISTORY_COUNT - 1)
            pos_history_idx++;
    }

    /* Not found? */
    if (!found)
    {
        if (last_pos > 0) /* start back at the beginning */
        {
            last_pos = -1;
            logf("seek again");
#ifdef TC_FNAME_FILTER
            wrapped = scan_fd;
#endif
            goto check_again;
        }

        idx = -4;
#ifdef TC_FNAME_FILTER
        if (scan_fd)
        {
#ifdef TC_BUILD_TIMES
            bt.n_missed++;
#endif
            last_pos = start_pos;
            if (!fname_filter_tried)
                fname_filter_build(fd, buf, bufsz);
        }
#endif
    }

    if (fd != filenametag_fd || localfd)
        close(fd);
    else
        find_last_pos = last_pos;

    return idx;
}

static int find_index(const char *filename)
{
    long idx_id = -1;

#if defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE)
    idx_id = find_entry_ram(filename);
#endif

    if (idx_id < 0)
        idx_id = find_entry_disk(filename, true);

    return idx_id;
}

bool tagcache_find_index(struct tagcache_search *tcs, const char *filename)
{
    /* NOTE: on ret==true you need to call tagcache_search_finish(tcs) yourself */
    int idx_id;

    if (!tc_stat.ready)
        return false;

    idx_id = find_index(filename);
    if (idx_id < 0)
        return false;

    if (!tagcache_search(tcs, tag_filename))
        return false;

    tcs->entry_count = 0;
    tcs->idx_id = idx_id;

    return true;
}

static bool get_index(int masterfd, int idxid,
                      struct index_entry *idx, bool use_ram)
{
    bool localfd = false;

    if (idxid < 0)
    {
        logf("Incorrect idxid: %d", idxid);
        return false;
    }

#ifdef HAVE_TC_RAMCACHE
    if (tc_stat.ramcache && use_ram)
    {
        if (tcramcache.hdr->indices[idxid].flag & FLAG_DELETED)
            return false;

        *idx = tcramcache.hdr->indices[idxid];
        return true;
    }
#endif /* HAVE_TC_RAMCACHE */

    if (masterfd < 0)
    {
        struct master_header tcmh;

        localfd = true;
        masterfd = open_master_fd(&tcmh, false);
        if (masterfd < 0)
            return false;
    }

    lseek(masterfd, idxid * sizeof(struct index_entry)
          + sizeof(struct master_header), SEEK_SET);
    if (read_index_entries(masterfd, idx, 1) != sizeof(struct index_entry))
    {
        logf("read error #3");
        if (localfd)
            close(masterfd);

        return false;
    }

    if (localfd)
        close(masterfd);

    if (idx->flag & FLAG_DELETED)
        return false;

    return true;

    (void)use_ram;
}

#ifndef __PCTOOL__

static bool write_index(int masterfd, int idxid, struct index_entry *idx)
{
    /* We need to exclude all memory only flags & tags when writing to disk. */
    if (idx->flag & FLAG_DIRCACHE)
    {
        logf("memory only flags!");
        return false;
    }

#ifdef HAVE_TC_RAMCACHE
    /* Only update numeric data. Writing the whole index to RAM by memcpy
     * destroys dircache pointers!
     */
    if (tc_stat.ramcache)
    {
        struct index_entry *idx_ram = &tcramcache.hdr->indices[idxid];

        for (int tag = 0; tag < TAG_COUNT; tag++)
        {
            if (TAGCACHE_IS_NUMERIC(tag))
            {
                idx_ram->tag_seek[tag] = idx->tag_seek[tag];
            }
        }

        /* Don't touch the dircache flag or attributes. */
        idx_ram->flag = (idx->flag & 0x0000ffff)
            | (idx_ram->flag & (0xffff0000 | FLAG_DIRCACHE));
    }
#endif /* HAVE_TC_RAMCACHE */

    lseek(masterfd, idxid * sizeof(struct index_entry)
          + sizeof(struct master_header), SEEK_SET);
    if (write_index_entries(masterfd, idx, 1) != sizeof(struct index_entry))
    {
        logf("write error #3");
        logf("idxid: %d", idxid);
        return false;
    }

    return true;
}

#endif /* !__PCTOOL__ */

static bool open_files(struct tagcache_search *tcs, int tag)
{
    if (tcs->idxfd[tag] < 0)
    {
        char fname[MAX_PATH];
        tcs->idxfd[tag] = open_pathfmt(fname, sizeof(fname),
                                       O_RDONLY, "%s/" TAGCACHE_FILE_INDEX,
                                       tc_stat.db_path, tag);
        if (tcs->idxfd[tag] < 0)
        {
            logf("File not open!");
            return false;
        }
    }

    return true;
}

static bool retrieve(struct tagcache_search *tcs, IF_DIRCACHE(int idx_id,)
                     struct index_entry *idx, int tag, char *buf, long bufsz)
{
    bool success = false;
    bool is_basename = false;
    struct tagfile_entry tfe;
    long seek;

    if (tag == tag_virt_basename)
    {
        tag = tag_filename;
        is_basename = true;
    }

    if (TAGCACHE_IS_NUMERIC(tag))
        goto failure;

    seek = idx->tag_seek[tag];
    if (seek < 0)
    {
        logf("Retrieve failed");
        goto failure;
    }

#ifdef HAVE_TC_RAMCACHE
    if (tcs->ramsearch)
    {
#ifdef HAVE_DIRCACHE
        if (tag == tag_filename && (idx->flag & FLAG_DIRCACHE))
        {
            if (dircache_get_fileref_path(&tcrc_dcfrefs[idx_id], buf, bufsz) >= 0)
                success = true;
        }
        else
#endif /* HAVE_DIRCACHE */
        if (tag != tag_filename)
        {
            struct tagfile_entry *ep =
                (struct tagfile_entry *)&tcramcache.hdr->tags[tag][seek];
            strmemccpy(buf, ep->tag_data, bufsz);
            success = true;
        }
    }
#endif /* HAVE_TC_RAMCACHE */

    if (!success && open_files(tcs, tag))
    {
        lseek(tcs->idxfd[tag], seek, SEEK_SET);
        switch (read_tagfile_entry_and_tag(tcs->idxfd[tag], &tfe, buf, bufsz))
        {
            case e_ENTRY_SIZEMISMATCH:
                logf("read error #5");
                break;
            case e_TAG_TOOLONG:
                logf("too long tag #5");
                break;
            case e_TAG_SIZEMISMATCH:
                logf("read error #6");
                break;
            default:
                logf("unknown_error");
                break;
            case e_SUCCESS_LEN_ZERO:
            case e_SUCCESS:
                success = true;
                break;
        }
    }

    if (success)
    {
        if (is_basename)
        {
            char* basename = strrchr(buf, '/');
            if (basename != NULL)
                memmove(buf, basename + 1, strlen(basename)); /* includes NULL */
        }
        return true;
    }

failure:
    str_setlen(buf, 0);
    return false;
}

#define COMMAND_QUEUE_IS_EMPTY (command_queue_ridx == command_queue_widx)

static long tc_find_tag(int tag, int idx_id, const struct index_entry *idx)
{
#ifndef __PCTOOL__
    if (! COMMAND_QUEUE_IS_EMPTY && TAGCACHE_IS_NUMERIC(tag))
    {
        /* Attempt to find tag data through store-to-load forwarding in
           command queue */
        long result = -1;

        mutex_lock(&command_queue_mutex);

        int ridx = command_queue_widx;

        while (ridx != command_queue_ridx)
        {
            if (--ridx < 0)
                ridx = TAGCACHE_COMMAND_QUEUE_LENGTH - 1;

            if (command_queue[ridx].command == CMD_UPDATE_NUMERIC
                && command_queue[ridx].idx_id == idx_id
                && command_queue[ridx].tag == tag)
            {
                result = command_queue[ridx].data;
                break;
            }
        }

        mutex_unlock(&command_queue_mutex);

        if (result >= 0)
        {
            logf("tc_find_tag: Recovered tag %d value %lX from write queue",
                 tag, (unsigned long) result);
            return result;
        }
    }
#else
    (void)idx_id;
#endif

    return idx->tag_seek[tag];
}

static inline long sec_in_ms(long ms)
{
    return (ms/1000) % 60;
}

static inline long min_in_ms(long ms)
{
    return (ms/1000) / 60;
}

static long check_virtual_tags(int tag, int idx_id,
                               const struct index_entry *idx)
{
    long data = 0;

    switch (tag)
    {
        case tag_virt_length_sec:
            data = sec_in_ms(tc_find_tag(tag_length, idx_id, idx));
            break;

        case tag_virt_length_min:
            data = min_in_ms(tc_find_tag(tag_length, idx_id, idx));
            break;

        case tag_virt_playtime_sec:
            data = sec_in_ms(tc_find_tag(tag_playtime, idx_id, idx));
            break;

        case tag_virt_playtime_min:
            data = min_in_ms(tc_find_tag(tag_playtime, idx_id, idx));
            break;

        case tag_virt_autoscore:
            if (tc_find_tag(tag_length, idx_id, idx) == 0
                || tc_find_tag(tag_playcount, idx_id, idx) == 0)
            {
                data = 0;
            }
            else
            {
                /* A straight calculus gives:
                     autoscore = 100 * playtime / length / playcout (1)
                   Now, consider the euclidian division of playtime by length:
                     playtime = alpha * length + beta
                   With:
                     0 <= beta < length
                   Now, (1) becomes:
                     autoscore = 100 * (alpha / playcout + beta / length / playcount)
                   Both terms should be small enough to avoid any overflow
                */
                long playtime = tc_find_tag(tag_playtime, idx_id, idx);
                long length = tc_find_tag(tag_length, idx_id, idx);
                long playcount = tc_find_tag(tag_playcount, idx_id, idx);
                data = 100 * (playtime / length) + (100 * (playtime % length)) / length;
                data /= playcount;
            }
            break;

        /* How many commits before the file has been added to the DB. */
        case tag_virt_entryage:
            data = current_tcmh.commitid
                   - tc_find_tag(tag_commitid, idx_id, idx) - 1;
            break;

        case tag_virt_basename:
            tag = tag_filename; /* return filename; caller handles basename */
            /* FALLTHRU */

        default:
            data = tc_find_tag(tag, idx_id, idx);
    }

    return data;
}

long tagcache_get_numeric(const struct tagcache_search *tcs, int tag)
{
    struct index_entry idx;

    if (!tc_stat.ready)
        return false;

    if (!TAGCACHE_IS_NUMERIC(tag))
        return -1;

    if (!get_index(tcs->masterfd, tcs->idx_id, &idx, true))
        return -2;

    return check_virtual_tags(tag, tcs->idx_id, &idx);
}

inline static bool str_ends_with(const char *str1, const char *str2)
{
    logf_clauses("%s %s %s", str1, __func__, str2);
    int str_len = strlen(str1);
    int clause_len = strlen(str2);

    if (clause_len > str_len)
        return false;

    return !strcasecmp(&str1[str_len - clause_len], str2);
}

inline static bool str_oneof(const char *str, const char *list)
{
    logf_clauses("%s %s %s", str, __func__, list);
    const char *sep;
    int l, len = strlen(str);

    while (*list)
    {
        sep = strchr(list, '|');
        l = sep ? (intptr_t)sep - (intptr_t)list : (int)strlen(list);
        if ((l==len) && !strncasecmp(str, list, len))
            return true;
        list += sep ? l + 1 : l;
    }

    return false;
}

inline static bool str_begins_ends_oneof(const char *str, const char *list, bool begins)
{
    logf_clauses("%s %s (%s) %s", str, __func__, begins ? "begins" : "ends", list);
    const char *sep;
    int l, p, len = strlen(str);

    while (*list)
    {
        sep = strchr(list, '|');
        l = sep ? (intptr_t)sep - (intptr_t)list : (int)strlen(list);
        p = begins ? 0 : len - l;
        if (l <= len && !strncasecmp(&str[p], list, l))
            return true;
        list += sep ? l + 1 : l;
    }

    return false;
}

inline static bool str_contains_oneof(const char *str, char *list)
{
    logf_clauses("%s %s %s", str, __func__, list);
	const char *sep;
	int l, len = strlen(str);
	
	while (*list)
	{
		sep = strchr(list, '|');
		l = sep ? (intptr_t)sep - (intptr_t)list : (int)strlen(list);
		list[l] = '\0';
		if (l <= len && strcasestr(str, list) != NULL) {
			if (sep) list[l] = '|';
			return true;
		}
		if (sep) list[l] = '|';
		list += sep ? l + 1 : l;
	}
	
	return false;
}

static bool check_against_clause(long numeric, const char *str,
                                 const struct tagcache_search_clause *clause)
{
    if (clause->numeric)
    {
        switch (clause->type)
        {
            case clause_is:
                return numeric == clause->numeric_data;
            case clause_is_not:
                return numeric != clause->numeric_data;
            case clause_gt:
                return numeric > clause->numeric_data;
            case clause_gteq:
                return numeric >= clause->numeric_data;
            case clause_lt:
                return numeric < clause->numeric_data;
            case clause_lteq:
                return numeric <= clause->numeric_data;
            default:
                logf("Incorrect numeric tag: %d", clause->type);
        }
    }
    else
    {
        switch (clause->type)
        {
            case clause_is:
                return !strcasecmp(clause->str, str);
            case clause_is_not:
                return strcasecmp(clause->str, str);
            case clause_gt:
                return 0>strcasecmp(clause->str, str);
            case clause_gteq:
                return 0>=strcasecmp(clause->str, str);
            case clause_lt:
                return 0<strcasecmp(clause->str, str);
            case clause_lteq:
                return 0<=strcasecmp(clause->str, str);
            case clause_contains:
                return (strcasestr(str, clause->str) != NULL);
            case clause_not_contains:
                return (strcasestr(str, clause->str) == NULL);
            case clause_begins_with:
                return (strcasestr(str, clause->str) == str);
            case clause_not_begins_with:
                return (strcasestr(str, clause->str) != str);
            case clause_ends_with:
                return str_ends_with(str, clause->str);
            case clause_not_ends_with:
                return !str_ends_with(str, clause->str);
            case clause_oneof:
                return str_oneof(str, clause->str);
            case clause_not_oneof:
                return !str_oneof(str, clause->str);
            case clause_ends_oneof:
                /* Fall-Through */
            case clause_begins_oneof:
                return str_begins_ends_oneof(str, clause->str,
                                             clause->type == clause_begins_oneof);
            case clause_not_ends_oneof:
                /* Fall-Through */
            case clause_not_begins_oneof:
                return !str_begins_ends_oneof(str, clause->str,
                                            clause->type == clause_not_begins_oneof);
			case clause_contains_oneof:
				return str_contains_oneof(str, clause->str);
			case clause_not_contains_oneof:
				return !str_contains_oneof(str, clause->str);
            default:
                logf("Incorrect tag: %d", clause->type);
        }
    }

    return false;
}

static bool check_clauses(struct tagcache_search *tcs,
                          struct index_entry *idx,
                          struct tagcache_search_clause **clauses, int count)
{
    int i;

    /* Go through all conditional clauses. */
    for (i = 0; i < count; i++)
    {
        int seek;
        char buf[256];
        const int bufsz = sizeof(buf);
        char *str = buf;
        struct tagcache_search_clause *clause = clauses[i];

        logf_clauses("%s clause %d %s %s [%ld] %s",
            "Checking",  i, tag_type_str[clause->type],
            tags_str[clause->tag],  clause->numeric_data,
            (clause->numeric || clause->str == NULL) ? "[NUMERIC?]" : clause->str);

        if (clause->type == clause_logical_or)
        {
            logf_clauses("Bailing");
            break; /* all conditions before logical-or satisfied --
                      stop processing clauses */
        }
        seek = check_virtual_tags(clause->tag, tcs->idx_id, idx);

#ifdef HAVE_TC_RAMCACHE
        if (tcs->ramsearch)
        {
            struct tagfile_entry *tfe;

            if (!TAGCACHE_IS_NUMERIC(clause->tag))
            {
                if (clause->tag == tag_filename
                    || clause->tag == tag_virt_basename)
                {
                    retrieve(tcs, IF_DIRCACHE(tcs->idx_id,) idx, clause->tag,
                             buf, bufsz);
                }
                else
                {
                    tfe = (struct tagfile_entry *)
                                        &tcramcache.hdr->tags[clause->tag][seek];
                    /* str points to movable data, but no locking required here,
                     * as no yield() is following */
                    str = tfe->tag_data;
                }
            }
        }
        else
#endif /* HAVE_TC_RAMCACHE */
        {
            struct tagfile_entry tfe;

            if (!TAGCACHE_IS_NUMERIC(clause->tag))
            {
                int tag = clause->tag;
                if (tag == tag_virt_basename)
                    tag = tag_filename;

                int fd = tcs->idxfd[tag];
                lseek(fd, seek, SEEK_SET);

                switch (read_tagfile_entry_and_tag(fd, &tfe, str, bufsz))
                {
                    case e_SUCCESS_LEN_ZERO: /* Check if entry has been deleted. */
                        return false;
                    case e_SUCCESS:
                        if (clause->tag == tag_virt_basename)
                        {
                            char *basename = strrchr(str, '/');
                            if (basename)
                                str = basename + 1;
                        }
                        break;
                    case e_ENTRY_SIZEMISMATCH:
                        logf("read error #15");
                        return false;
                    case e_TAG_TOOLONG:
                        logf("too long tag #6");
                        return false;
                    case e_TAG_SIZEMISMATCH:
                        logf("read error #16");
                        return false;
                    default:
                        logf("unknown_error");
                        break;;
                }
            }
        }

        if (!check_against_clause(seek, str, clause))
        {
            /* Clause failed -- try finding a logical-or clause */
            while (++i < count)
            {
                if (clauses[i]->type == clause_logical_or)
                    break;
            }

            if (i < count)        /* Found logical-or? */
                continue;         /* Check clauses after logical-or */

            return false;
        }

        logf_clauses("%s clause %d %s %s [%ld] %s",
            "Found",  i, tag_type_str[clause->type],
            tags_str[clause->tag],  clause->numeric_data,
            (clause->numeric || clause->str == NULL) ? "[NUMERIC?]" : clause->str);
    }

    return true;
}

bool tagcache_check_clauses(struct tagcache_search *tcs,
                            struct tagcache_search_clause **clause, int count)
{
    struct index_entry idx;

    if (count == 0)
        return true;

    if (!get_index(tcs->masterfd, tcs->idx_id, &idx, true))
        return false;

    return check_clauses(tcs, &idx, clause, count);
}

static bool add_uniqbuf(struct tagcache_search *tcs, uint32_t id)
{
    int i;

    /* If uniq buffer is not defined we must return true for search to work. */
    if (tcs->unique_list == NULL || (!TAGCACHE_IS_UNIQUE(tcs->type)
                                     && !TAGCACHE_IS_NUMERIC(tcs->type)))
    {
        return true;
    }

    for (i = 0; i < tcs->unique_list_count; i++)
    {
        /* Return false if entry is found. */
        if (tcs->unique_list[i] == id)
        {
            //logf("%d Exists @ %d", id, i);
            return false;
        }
    }

    if (tcs->unique_list_count < tcs->unique_list_capacity)
    {
        tcs->unique_list[i] = id;
        tcs->unique_list_count++;
    }

    return true;
}

static bool build_lookup_list(struct tagcache_search *tcs)
{
    struct index_entry entry;
    int i, j;

    tcs->seek_list_count = 0;

#ifdef HAVE_TC_RAMCACHE
    if (tcs->ramsearch)
    {
        tcrc_buffer_lock(); /* lock because below makes a pointer to movable data */

        for (i = tcs->seek_pos; i < current_tcmh.tch.entry_count; i++)
        {
            struct tagcache_seeklist_entry *seeklist;
            /* idx points to movable data, don't yield or reload */
            struct index_entry *idx = &tcramcache.hdr->indices[i];
            if (tcs->seek_list_count == SEEK_LIST_SIZE)
                break ;

            /* Skip deleted files. */
            if (idx->flag & FLAG_DELETED)
                continue;

            /* Go through all filters.. */
            for (j = 0; j < tcs->filter_count; j++)
            {
                if (idx->tag_seek[tcs->filter_tag[j]] != tcs->filter_seek[j])
                {
                    break ;
                }
            }

            if (j < tcs->filter_count)
                continue ;

            /* Check for conditions. */
            if (!check_clauses(tcs, idx, tcs->clause, tcs->clause_count))
                continue;
            /* Add to the seek list if not already in uniq buffer (doesn't yield)*/
            if (!add_uniqbuf(tcs, idx->tag_seek[tcs->type]))
                continue;

            /* Lets add it. */
            seeklist = &tcs->seeklist[tcs->seek_list_count];
            seeklist->seek = idx->tag_seek[tcs->type];
            seeklist->flag = idx->flag;
            seeklist->idx_id = i;
            tcs->seek_list_count++;
        }

        tcrc_buffer_unlock();

        tcs->seek_pos = i;

        return tcs->seek_list_count > 0;
    }
#endif /* HAVE_TC_RAMCACHE */

    if (tcs->masterfd < 0)
    {
        struct master_header tcmh;
        tcs->masterfd = open_master_fd(&tcmh, false);
    }

    lseek(tcs->masterfd, tcs->seek_pos * sizeof(struct index_entry) +
            sizeof(struct master_header), SEEK_SET);

    while (read_index_entries(tcs->masterfd, &entry, 1) == sizeof(struct index_entry))
    {
        struct tagcache_seeklist_entry *seeklist;

        if (tcs->seek_list_count == SEEK_LIST_SIZE)
            break ;

        i = tcs->seek_pos;
        tcs->seek_pos++;

        /* Check if entry has been deleted. */
        if (entry.flag & FLAG_DELETED)
            continue;

        /* Go through all filters.. */
        for (j = 0; j < tcs->filter_count; j++)
        {
            if (entry.tag_seek[tcs->filter_tag[j]] != tcs->filter_seek[j])
                break ;
        }

        if (j < tcs->filter_count)
            continue ;

        /* Check for conditions. */
        if (!check_clauses(tcs, &entry, tcs->clause, tcs->clause_count))
            continue;

        /* Add to the seek list if not already in uniq buffer. */
        if (!add_uniqbuf(tcs, entry.tag_seek[tcs->type]))
            continue;

        /* Lets add it. */
        seeklist = &tcs->seeklist[tcs->seek_list_count];
        seeklist->seek = entry.tag_seek[tcs->type];
        seeklist->flag = entry.flag;
        seeklist->idx_id = i;
        tcs->seek_list_count++;

        yield();
    }

    return tcs->seek_list_count > 0;
}


bool tagcache_search(struct tagcache_search *tcs, int tag)
{
    /* NOTE: call tagcache_search_finish(&tcs) when finished or BAD things may happen (TM) */
    struct tagcache_header tag_hdr;
    struct master_header   master_hdr;
    int i;

    while (read_lock)
        sleep(1);

    memset(tcs, 0, sizeof(struct tagcache_search));
    if (tc_stat.commit_step > 0 || !tc_stat.ready)
        return false;

    tcs->position = sizeof(struct tagcache_header);
    tcs->type = tag;
    tcs->seek_pos = 0;
    tcs->list_position = 0;
    tcs->seek_list_count = 0;
    tcs->filter_count = 0;
    tcs->masterfd = -1;

    for (i = 0; i < TAG_COUNT; i++)
        tcs->idxfd[i] = -1;

#ifndef HAVE_TC_RAMCACHE
    tcs->ramsearch = false;
#else
    tcs->ramsearch = tc_stat.ramcache;
    if (tcs->ramsearch)
    {
        tcs->entry_count = tcramcache.hdr->entry_count[tcs->type];
    }
    else
#endif
    {
        /* Always open as R/W so we can pass tcs to functions that modify data also
         * without failing. */
        tcs->masterfd = open_master_fd(&master_hdr, true);
        if (tcs->masterfd < 0)
            return false;

        if (!TAGCACHE_IS_NUMERIC(tcs->type))
        {
            tcs->idxfd[tcs->type] = open_tag_fd(&tag_hdr, tcs->type, false);
            if (tcs->idxfd[tcs->type] < 0)
                return false;

            tcs->entry_count = tag_hdr.entry_count;
        }
        else
        {
            tcs->entry_count = master_hdr.tch.entry_count;
        }
    }

    tcs->valid = true;
    tcs->initialized = true;
    write_lock++;

    return true;
}

void tagcache_search_set_uniqbuf(struct tagcache_search *tcs,
                                 void *buffer, long length)
{
    tcs->unique_list = (uint32_t *)buffer;
    tcs->unique_list_capacity = length / sizeof(*tcs->unique_list);
    tcs->unique_list_count = 0;
    memset(tcs->unique_list, 0, tcs->unique_list_capacity);
}

bool tagcache_search_add_filter(struct tagcache_search *tcs,
                                int tag, int seek)
{
    if (tcs->filter_count == TAGCACHE_MAX_FILTERS)
        return false;

    if (TAGCACHE_IS_NUMERIC_OR_NONUNIQUE(tag))
        return false;

    tcs->filter_tag[tcs->filter_count] = tag;
    tcs->filter_seek[tcs->filter_count] = seek;
    tcs->filter_count++;

    return true;
}

bool tagcache_search_add_clause(struct tagcache_search *tcs,
                                struct tagcache_search_clause *clause)
{
    int i;
    int clause_count = tcs->clause_count;

    if (clause_count >= TAGCACHE_MAX_CLAUSES)
    {
        logf("Too many clauses");
        return false;
    }

    if (clause->type != clause_logical_or)
    {
        /* BUGFIX OR'd clauses seem to be mishandled once made into a filter */
        if (clause_count <= 1 || tcs->clause[clause_count - 1]->type != clause_logical_or)
        {
            /* Check if there is already a similar filter in present (filters are
             * much faster than clauses).
             */
            for (i = 0; i < tcs->filter_count; i++)
            {
                if (tcs->filter_tag[i] == clause->tag)
                {
                    return true;
                }
            }
        }

        if (!TAGCACHE_IS_NUMERIC(clause->tag) && tcs->idxfd[clause->tag] < 0)
        {
            char fname[MAX_PATH];
            tcs->idxfd[clause->tag] = open_pathfmt(fname, sizeof(fname), O_RDONLY,
                                                   "%s/" TAGCACHE_FILE_INDEX,
                                                   tc_stat.db_path, clause->tag);
        }
    }

    tcs->clause[tcs->clause_count] = clause;
    tcs->clause_count++;

    return true;
}

static bool get_next(struct tagcache_search *tcs, bool is_numeric, char *buf, long bufsz)
{
    struct tagfile_entry entry;
#if defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE)
    long flag = 0;
#endif

    if (tcs->idxfd[tcs->type] < 0 && !is_numeric
#ifdef HAVE_TC_RAMCACHE
        && !tcs->ramsearch
#endif
        )
        return false;

    /* Relative fetch. */
    if (tcs->filter_count > 0 || tcs->clause_count > 0 || is_numeric
#if defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE)
        /* We need to retrieve flag status for dircache. */
        || (tcs->ramsearch && tcs->type == tag_filename)
#endif
        )
    {
        struct tagcache_seeklist_entry *seeklist;

        /* Check for end of list. */
        if (tcs->list_position == tcs->seek_list_count)
        {
            tcs->list_position = 0;

            /* Try to fetch more. */
            if (!build_lookup_list(tcs))
            {
                tcs->valid = false;
                return false;
            }
        }

        seeklist = &tcs->seeklist[tcs->list_position];
#if defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE)
        flag = seeklist->flag;
#endif
        tcs->position = seeklist->seek;
        tcs->idx_id = seeklist->idx_id;
        tcs->list_position++;
    }
    else
    {
        if (tcs->entry_count == 0)
        {
            tcs->valid = false;
            return false;
        }

        tcs->entry_count--;
    }

    tcs->result_seek = tcs->position;

    if (is_numeric)
    {
        itoa_buf(buf, bufsz, tcs->position);
        tcs->result = buf;
        tcs->result_len = strlen(buf) + 1;
        return true;
    }

    /* Direct fetch. */
#ifdef HAVE_TC_RAMCACHE
    if (tcs->ramsearch)
    {
#ifdef HAVE_DIRCACHE
        if (tcs->type == tag_filename && (flag & FLAG_DIRCACHE))
        {
            ssize_t len = dircache_get_fileref_path(&tcrc_dcfrefs[tcs->idx_id],
                                                    buf, bufsz);
            if (len >= 0)
            {
                tcs->result_len = len + 1;
                tcs->result     = buf;
                tcs->ramresult  = false;
                return true;
            }
            /* else do it the hard way */
        }
#endif /* HAVE_DIRCACHE */

        if (tcs->type != tag_filename)
        {
            struct tagfile_entry *ep;

            ep = (struct tagfile_entry *)&tcramcache.hdr->tags[tcs->type][tcs->position];
            /* don't return ep->tag_data directly as it may move */
            tcs->result_len = strlcpy(buf, ep->tag_data, bufsz) + 1;
            tcs->result = buf;
            tcs->idx_id = ep->idx_id;
            tcs->ramresult = false; /* was true before we copied to buf too */

            /* Increase position for the next run. This may get overwritten. */
            tcs->position += sizeof(struct tagfile_entry) + ep->tag_length;

            return true;
        }
    }
#endif /* HAVE_TC_RAMCACHE */

    if (!open_files(tcs, tcs->type))
    {
        tcs->valid = false;
        return false;
    }

    /* Seek stream to the correct position and continue to direct fetch. */
    lseek(tcs->idxfd[tcs->type], tcs->position, SEEK_SET);

    switch (read_tagfile_entry_and_tag(tcs->idxfd[tcs->type], &entry, buf, bufsz))
    {
        case e_SUCCESS_LEN_ZERO:
        case e_SUCCESS:
             break;
        case e_ENTRY_SIZEMISMATCH:
            logf("read error #5");
            tcs->valid = false;
            return false;
        case e_TAG_TOOLONG:
            tcs->valid = false;
            logf("too long tag #2");
            logf("P:%lX/%" PRIX32, (unsigned long) tcs->position, entry.tag_length);
            return false;
        case e_TAG_SIZEMISMATCH:
            tcs->valid = false;
            logf("read error #4");
            return false;
    }

    /**
     Update the position for the next read (this may be overridden
     if filters or clauses are being used).
     */
    tcs->position += sizeof(struct tagfile_entry) + entry.tag_length;
    str_setlen(buf, entry.tag_length);

    tcs->result = buf;
    tcs->result_len = entry.tag_length + 1;
    tcs->idx_id = entry.idx_id;
    tcs->ramresult = false;

    return true;
}

bool tagcache_get_next(struct tagcache_search *tcs, char *buf, long size)
{
    if (tcs->valid && tagcache_is_usable())
    {
        bool is_numeric = TAGCACHE_IS_NUMERIC(tcs->type);
        while (get_next(tcs, is_numeric, buf, size))
        {
            if (tcs->result_len > 1)
                return true;
        }
    }
#ifdef LOGF_ENABLE
    if (tcs->unique_list_count > 0)
        logf(" uniqbuf: %d used / %d avail", tcs->unique_list_count, tcs->unique_list_capacity);
#endif

    return false;
}

bool tagcache_retrieve(struct tagcache_search *tcs, int idxid,
                       int tag, char *buf, long size)
{
    struct index_entry idx;

    *buf = '\0';
    if (!get_index(tcs->masterfd, idxid, &idx, true))
        return false;

    return retrieve(tcs, IF_DIRCACHE(idxid,) &idx, tag, buf, size);
}

void tagcache_search_finish(struct tagcache_search *tcs)
{
    int i;

    if (!tcs->initialized)
        return;

    if (tcs->masterfd >= 0)
    {
        close(tcs->masterfd);
        tcs->masterfd = -1;
    }

    for (i = 0; i < TAG_COUNT; i++)
    {
        if (tcs->idxfd[i] >= 0)
        {
            close(tcs->idxfd[i]);
            tcs->idxfd[i] = -1;
        }
    }

    tcs->ramsearch = false;
    tcs->valid = false;
    tcs->initialized = 0;
    if (write_lock > 0)
        write_lock--;
}

#if defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE)
static struct tagfile_entry *get_tag(const struct index_entry *entry, int tag)
{
    return (struct tagfile_entry *)&tcramcache.hdr->tags[tag][entry->tag_seek[tag]];
}

static long get_tag_numeric(const struct index_entry *entry, int tag, int idx_id)
{
    return check_virtual_tags(tag, idx_id, entry);
}

static char* get_tag_string(const struct index_entry *entry, int tag)
{
    char* s = get_tag(entry, tag)->tag_data;
    return strcmp(s, UNTAGGED) ? s : NULL;
}

bool tagcache_fill_tags(struct mp3entry *id3, const char *filename)
{
    struct index_entry *entry;
    int idx_id;

    if (!tc_stat.ready || !tc_stat.ramcache)
        return false;

    /* Find the corresponding entry in tagcache. */

    if (filename != NULL)
        memset(id3, 0, sizeof(struct mp3entry));
    else /* Note: caller clears id3 prior to call */
        filename = id3->path;

    idx_id = find_entry_ram(filename);
    if (idx_id < 0)
        return false;

    entry = &tcramcache.hdr->indices[idx_id];

    char* buf = id3->id3v2buf;
    ssize_t remaining = sizeof(id3->id3v2buf);

    /* this macro sets id3 strings by copying to the id3v2buf */
#define SET(x, y) do                                                           \
    {                                                                          \
        if (remaining > 0)                                                     \
        {                                                                      \
            x          = NULL; /* initialize with null if tag doesn't exist */ \
            char* src = get_tag_string(entry, y);                              \
            if (src)                                                           \
            {                                                                  \
                x = buf;                                                       \
                size_t len = strlcpy(buf, src, remaining) +1;                  \
                buf += len; remaining -= len;                                  \
            }                                                                  \
        }                                                                      \
    } while(0)


    SET(id3->title,         tag_title);
    SET(id3->artist,        tag_artist);
    SET(id3->album,         tag_album);
    SET(id3->genre_string,  tag_genre);
    SET(id3->composer,      tag_composer);
    SET(id3->comment,       tag_comment);
    SET(id3->albumartist,   tag_albumartist);
    SET(id3->grouping,      tag_grouping);

    id3->length     = get_tag_numeric(entry, tag_length, idx_id);
    id3->playcount  = get_tag_numeric(entry, tag_playcount, idx_id);
    id3->rating     = get_tag_numeric(entry, tag_rating, idx_id);
    id3->lastplayed = get_tag_numeric(entry, tag_lastplayed, idx_id);
    id3->score      = get_tag_numeric(entry, tag_virt_autoscore, idx_id) / 10;
    id3->year       = get_tag_numeric(entry, tag_year, idx_id);

    id3->discnum = get_tag_numeric(entry, tag_discnumber, idx_id);
    id3->tracknum = get_tag_numeric(entry, tag_tracknumber, idx_id);
    id3->bitrate = get_tag_numeric(entry, tag_bitrate, idx_id);
    if (id3->bitrate == 0)
        id3->bitrate = 1;

    if (global_settings.autoresume_enable)
    {
        id3->elapsed = get_tag_numeric(entry, tag_lastelapsed, idx_id);
        logf("tagcache_fill_tags: Set elapsed for %s to %lX\n",
             id3->title, id3->elapsed);

        id3->offset = get_tag_numeric(entry, tag_lastoffset, idx_id);
        logf("tagcache_fill_tags: Set offset for %s to %lX\n",
             id3->title, id3->offset);
    }

    return true;
}
#endif /* defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE) */

static inline void write_item(const char *item)
{
    int len = strlen(item) + 1;

    data_size += len;
    write(cachefd, item, len);
}

static int check_if_empty(char **tag)
{
    int length;

    if (*tag == NULL || **tag == '\0')
    {
        *tag = UNTAGGED;
        return sizeof(UNTAGGED); /* Tag length */
    }

    length = strlen(*tag);
    if (length > TAG_MAXLEN)
    {
        logf("over length tag: %s", *tag);
        length = TAG_MAXLEN;
        str_setlen((*tag), length);
    }

    return length + 1;
}

#ifdef __PCTOOL__
static void db_log(const char *prefix, const char *msg)
{
    /* Crude logging for the sim - to aid in debugging */
    int logfd = open(ROCKBOX_DIR "/database.log",
                     O_WRONLY | O_APPEND | O_CREAT, 0666);
    if (logfd >= 0)
    {
        write(logfd, prefix, strlen(prefix));
        write(logfd, ": ", 2);
        write(logfd, msg, strlen(msg));
        write(logfd, "\n", 1);
        close(logfd);
    }
}
#endif

/* GCC 3.4.6 for Coldfire can choose to inline this function. Not a good
 * idea, as it uses lots of stack and is called from a recursive function
 * (check_dir).
 */
static void NO_INLINE add_tagcache(char *path, unsigned long mtime)
{
    #define ADD_TAG(entry, tag, data) \
        /* Adding tag */                              \
        entry.tag_length[tag] = check_if_empty(data); \
        entry.tag_offset[tag] = offset;               \
        offset += entry.tag_length[tag]

    struct mp3entry id3;
    struct temp_file_entry entry;
    bool ret;
    int idx_id = -1;
    char tracknumfix[3];
    int offset = 0;
    int path_length = strlen(path);
    bool has_artist;
    bool has_grouping;

    DB_LOG("file", path);

    if (cachefd < 0)
        return ;

    /* Check for overlength file path. */
    if (path_length > MAX_PATH || path_length > TAG_MAXLEN)
    {
        /* Path can't be shortened. */
        logf("Too long path: %s", path);
        DB_LOG("error", "path too long");
        return ;
    }

    /* Check if the file is supported. */
#ifdef TC_BUILD_TIMES
    long t0 = current_tick;
#endif
    int afmt = probe_file_format(path);
#ifdef TC_BUILD_TIMES
    bt.t_probe += current_tick - t0;
#endif
    if (afmt == AFMT_UNKNOWN)
        return;

    /* Check if the file is already cached. */
#if defined(HAVE_TC_RAMCACHE) && defined(HAVE_DIRCACHE)
    idx_id = find_entry_ram(path);
#endif

    /* Be sure the entry doesn't exist. */
#ifdef TC_BUILD_TIMES
    t0 = current_tick;
#endif
    if (filenametag_fd >= 0 && idx_id < 0)
        idx_id = find_entry_disk(path, false);
#ifdef TC_BUILD_TIMES
    bt.t_find += current_tick - t0;
    if (idx_id >= 0)
        bt.n_known++;
#endif
#ifdef TC_SEEN_BITMAP
    if (idx_id >= 0)
        seen_mark(idx_id);
#endif

    /* Check if file has been modified. */
    if (idx_id >= 0)
    {
        struct index_entry idx;

        /* TODO: Mark that the index exists (for fast reverse scan) */
        //found_idx[idx_id/8] |= idx_id%8;

#ifdef TC_BUILD_TIMES
        t0 = current_tick;
        bool got = get_index(scan_masterfd, idx_id, &idx, true);
        bt.t_index += current_tick - t0;
        if (!got)
#else
        if (!get_index(-1, idx_id, &idx, true))
#endif
        {
            logf("failed to retrieve index entry");
            DB_LOG("error", "failed to retrieve index entry");
            return ;
        }

        if ((unsigned long)idx.tag_seek[tag_mtime] == mtime)
        {
            /* No changes to file. */
            return ;
        }

        /* Metadata might have been changed. Delete the entry. */
        logf("Re-adding: %s", path);
        DB_LOG("info", "re-adding");
#ifdef TC_BUILD_TIMES
        /* delete_entry() writes the index through its own descriptor */
        if (scan_masterfd >= 0)
            close(scan_masterfd);
        scan_masterfd = -1;
#endif
        bool deleted = delete_entry(idx_id);
#ifdef TC_BUILD_TIMES
        struct master_header mh;
        scan_masterfd = open_master_fd(&mh, false);
#endif
        if (!deleted)
        {
            logf("delete_entry failed: %d", idx_id);
            DB_LOG("error", "delete entry failed");
            return ;
        }
    }

    /*memset(&id3, 0, sizeof(struct mp3entry)); -- get_metadata does this for us */
    memset(&entry, 0, sizeof(struct temp_file_entry));
    memset(&tracknumfix, 0, sizeof(tracknumfix));
    ret = get_metadata_afmt(&id3, -1, path, afmt, METADATA_EXCLUDE_ID3_PATH);

    if (!ret)
    {
        logf("get_metadata failed: %s", path);
        DB_LOG("error", "get_metadata failed");
        return ;
    }

    logf("-> %s", path);

    if (id3.tracknum < 0)              /* Track number missing? */
    {
        id3.tracknum = -1;
    }

    /* Numeric tags */
    entry.tag_offset[tag_year] = id3.year;
    entry.tag_offset[tag_discnumber] = id3.discnum;
    entry.tag_offset[tag_tracknumber] = id3.tracknum;
    entry.tag_offset[tag_length] = id3.length;
    entry.tag_offset[tag_bitrate] = id3.bitrate;
    entry.tag_offset[tag_mtime] = mtime;

    /* String tags. */
    has_artist = id3.artist != NULL
        && strlen(id3.artist) > 0;
    has_grouping = id3.grouping != NULL
        && strlen(id3.grouping) > 0;

    ADD_TAG(entry, tag_filename, &path);
    ADD_TAG(entry, tag_title, &id3.title);
    ADD_TAG(entry, tag_artist, &id3.artist);
    ADD_TAG(entry, tag_album, &id3.album);
    ADD_TAG(entry, tag_genre, &id3.genre_string);
    ADD_TAG(entry, tag_composer, &id3.composer);
    ADD_TAG(entry, tag_comment, &id3.comment);
    ADD_TAG(entry, tag_albumartist, &id3.albumartist);
    if (has_artist)
    {
        ADD_TAG(entry, tag_virt_canonicalartist, &id3.artist);
    }
    else
    {
        ADD_TAG(entry, tag_virt_canonicalartist, &id3.albumartist);
    }
    if (has_grouping)
    {
        ADD_TAG(entry, tag_grouping, &id3.grouping);
    }
    else
    {
        ADD_TAG(entry, tag_grouping, &id3.title);
    }
    entry.data_length = offset;

    /* Write the header */
    write(cachefd, &entry, sizeof(struct temp_file_entry));

    /* And tags also... Correct order is critical */
    write_item(path);
    write_item(id3.title);
    write_item(id3.artist);
    write_item(id3.album);
    write_item(id3.genre_string);
    write_item(id3.composer);
    write_item(id3.comment);
    write_item(id3.albumartist);
    if (has_artist)
    {
        write_item(id3.artist);
    }
    else
    {
        write_item(id3.albumartist);
    }
    if (has_grouping)
    {
        write_item(id3.grouping);
    }
    else
    {
        write_item(id3.title);
    }

    total_entry_count++;

    #undef ADD_TAG
}
#endif /*!defined(PLUGIN)*/


static bool tempbuf_insert(char *str, int id, int idx_id, bool unique)
{
    struct tempbuf_searchidx *index = (struct tempbuf_searchidx *)tempbuf;
    int len = strlen(str)+1;
    int i;
    unsigned *crcbuf = (unsigned *)&tempbuf[tempbuf_size-4];
    unsigned crc32 = 0xffffffff;
    char chr_lower;
    for (i = 0; str[i] != '\0' && i < len -1; i++)
    {
        chr_lower = tolower(str[i]);
        crc32 = crc_32(&chr_lower, 1, crc32);
    }

    if (unique)
    {
        /* Check if the crc does not exist -> entry does not exist for sure. */
        for (i = 0; i < tempbufidx; i++)
        {
            if (crcbuf[-i] != crc32)
                continue;

            if (!strcasecmp(str, index[i].str))
            {
                if (id < 0 || id >= lookup_buffer_depth)
                {
                    logf("lookup buf overf.: %d", id);
                    return false;
                }

                lookup[id] = &index[i];
                return true;
            }
        }
    }

    /* Insert to CRC buffer. */
    crcbuf[-tempbufidx] = crc32;
    tempbuf_left -= 4;

    /* Insert it to the buffer. */
    tempbuf_left -= len;
    if (tempbuf_left - 4 < 0 || tempbufidx >= commit_entry_count)
    {
        logf("temp buf error rem: %ld idx: %ld / %ld",
             tempbuf_left, tempbufidx, commit_entry_count-1);
#ifdef TC_SEEN_BITMAP
        tempbuf_overflow = true;
#endif
        return false;
    }
    if (id >= lookup_buffer_depth)
    {
        logf("lookup buf overf. #2: %d", id);
        return false;
    }

    if (id >= 0)
    {
        lookup[id] = &index[tempbufidx];
        index[tempbufidx].idlist.id = id;
    }
    else
        index[tempbufidx].idlist.id = -1;

    index[tempbufidx].idlist.next = NULL;
    index[tempbufidx].idx_id = idx_id;
    index[tempbufidx].seek = -1;
    index[tempbufidx].str = &tempbuf[tempbuf_pos];
    memcpy(index[tempbufidx].str, str, len);
    tempbuf_pos += len;
    tempbufidx++;

    return true;
}

static int compare(const void *p1, const void *p2)
{
    do_timed_yield();

    struct tempbuf_searchidx *e1 = (struct tempbuf_searchidx *)p1;
    struct tempbuf_searchidx *e2 = (struct tempbuf_searchidx *)p2;

    if (strcmp(e1->str, UNTAGGED) == 0)
    {
        if (strcmp(e2->str, UNTAGGED) == 0)
            return 0;
        return -1;
    }
    else if (strcmp(e2->str, UNTAGGED) == 0)
        return 1;

    return strncasecmp(e1->str, e2->str, TAG_MAXLEN);
}

static int tempbuf_sort(int fd)
{
    struct tempbuf_searchidx *index = (struct tempbuf_searchidx *)tempbuf;
    struct tagfile_entry fe;
    int i;
    int length;

    /* Generate reverse lookup entries. */
    for (i = 0; i < lookup_buffer_depth; i++)
    {
        struct tempbuf_id_list *idlist;

        if (!lookup[i])
            continue;

        if (lookup[i]->idlist.id == i)
            continue;

        idlist = &lookup[i]->idlist;
        while (idlist->next != NULL)
            idlist = idlist->next;

        ALIGN_BUFFER(tempbuf_pos, tempbuf_left, alignof(struct tempbuf_id_list));
        tempbuf_left -= sizeof(struct tempbuf_id_list);
        if (tempbuf_left < 0)
        {
#ifdef TC_SEEN_BITMAP
            tempbuf_overflow = true;
#endif
            return -1;
        }

        idlist->next = (struct tempbuf_id_list *)&tempbuf[tempbuf_pos];
        tempbuf_pos += sizeof(struct tempbuf_id_list);

        idlist = idlist->next;
        idlist->id = i;
        idlist->next = NULL;

        do_timed_yield();
    }

    qsort(index, tempbufidx, sizeof(struct tempbuf_searchidx), compare);
    memset(lookup, 0, lookup_buffer_depth * sizeof(struct tempbuf_searchidx **));

    for (i = 0; i < tempbufidx; i++)
    {
        struct tempbuf_id_list *idlist = &index[i].idlist;

        /* Fix the lookup list. */
        while (idlist != NULL)
        {
            if (idlist->id >= 0)
                lookup[idlist->id] = &index[i];
            idlist = idlist->next;
        }

        index[i].seek = lseek(fd, 0, SEEK_CUR);
        length = strlen(index[i].str) + 1;
        fe.tag_length = length;
        fe.idx_id = index[i].idx_id;

        /* Check the chunk alignment. */
        if ((fe.tag_length + sizeof(struct tagfile_entry))
            % TAGFILE_ENTRY_CHUNK_LENGTH)
        {
            fe.tag_length += TAGFILE_ENTRY_CHUNK_LENGTH -
                ((fe.tag_length + sizeof(struct tagfile_entry))
                 % TAGFILE_ENTRY_CHUNK_LENGTH);
        }

        if (write_tagfile_entry(fd, &fe) != sizeof(struct tagfile_entry))
        {
            logf("tempbuf_sort: write error #1");
            return -1;
        }

        if (write(fd, index[i].str, length) != length)
        {
            logf("tempbuf_sort: write error #2");
            return -2;
        }

        /* Write some padding. */
        if (fe.tag_length - length > 0)
            write(fd, "XXXXXXXX", fe.tag_length - length);
    }

    return i;
}

inline static struct tempbuf_searchidx* tempbuf_locate(int id)
{
    if (id < 0 || id >= lookup_buffer_depth)
        return NULL;

    return lookup[id];
}


inline static int tempbuf_find_location(int id)
{
    struct tempbuf_searchidx *entry;

    entry = tempbuf_locate(id);
    if (entry == NULL)
        return -1;

    return entry->seek;
}

static bool build_numeric_indices(struct tagcache_header *h, int tmpfd)
{
    struct master_header tcmh;
    struct index_entry idx;
    int masterfd;
    int masterfd_pos;
    struct temp_file_entry *entrybuf = (struct temp_file_entry *)tempbuf;
    int max_entries;
    int entries_processed = 0;
    int i, j;

    max_entries = tempbuf_size / sizeof(struct temp_file_entry) - 1;

    logf("Building numeric indices...");
    lseek(tmpfd, sizeof(struct tagcache_header), SEEK_SET);

    if ( (masterfd = open_master_fd(&tcmh, true)) < 0)
        return false;

    masterfd_pos = lseek(masterfd, tcmh.tch.entry_count * sizeof(struct index_entry),
                         SEEK_CUR);
    if (masterfd_pos < 0)
    {
        logf("we can't append!");
        close(masterfd);
        return false;
    }

    while (entries_processed < h->entry_count && !USR_CANCEL)
    {
        int count = MIN(h->entry_count - entries_processed, max_entries);

        /* Read in as many entries as possible. */
        for (i = 0; i < count; i++)
        {
            struct temp_file_entry *tfe = &entrybuf[i];
            int datastart;

            /* Read in numeric data. */
            if (read(tmpfd, tfe, sizeof(struct temp_file_entry)) !=
                sizeof(struct temp_file_entry))
            {
                logf("read fail #1");
                close(masterfd);
                return false;
            }

            datastart = lseek(tmpfd, 0, SEEK_CUR);

            /**
             * Read string data from the following tags:
             * - tag_filename
             * - tag_artist
             * - tag_album
             * - tag_title
             *
             * A crc32 hash is calculated from the read data
             * and stored back to the data offset field kept in memory.
             */
#define tmpdb_read_string_tag(tag) \
    lseek(tmpfd, tfe->tag_offset[tag], SEEK_CUR); \
    if ((unsigned long)tfe->tag_length[tag] > (unsigned long)build_idx_bufsz) \
    { \
        logf("read fail: buffer overflow"); \
        close(masterfd); \
        return false; \
    } \
    \
    if (read(tmpfd, build_idx_buf, tfe->tag_length[tag]) != \
        tfe->tag_length[tag]) \
    { \
        logf("read fail #2"); \
        close(masterfd); \
        return false; \
    } \
    str_setlen(build_idx_buf, tfe->tag_length[tag]); \
    \
    tfe->tag_offset[tag] = crc_32(build_idx_buf, strlen(build_idx_buf), 0xffffffff); \
    lseek(tmpfd, datastart, SEEK_SET)

            tmpdb_read_string_tag(tag_filename);
            tmpdb_read_string_tag(tag_artist);
            tmpdb_read_string_tag(tag_album);
            tmpdb_read_string_tag(tag_title);

            /* Seek to the end of the string data. */
            lseek(tmpfd, tfe->data_length, SEEK_CUR);
        }

        /* Backup the master index position. */
        masterfd_pos = lseek(masterfd, 0, SEEK_CUR);
        lseek(masterfd, sizeof(struct master_header), SEEK_SET);

        /* Check if we can resurrect some deleted runtime statistics data. */
        for (i = 0; i < tcmh.tch.entry_count && !USR_CANCEL; i++)
        {
            /* Read the index entry. */
            if (read_index_entries(masterfd, &idx, 1) != sizeof(struct index_entry))
            {
                logf("read fail #3");
                close(masterfd);
                return false;
            }

            /**
             * Skip unless the entry is marked as being deleted
             * or the data has already been resurrected.
             */
            if (!(idx.flag & FLAG_DELETED) || (idx.flag & FLAG_RESURRECTED))
                continue;

            /* Now try to match the entry. */
            /**
             * To succesfully match a song, the following conditions
             * must apply:
             *
             * For numeric fields: tag_length
             * - Full identical match is required
             *
             * If tag_filename matches, no further checking necessary.
             *
             * For string hashes: tag_artist, tag_album, tag_title
             * - All three of these must match
             */
            for (j = 0; j < count; j++)
            {
                struct temp_file_entry *tfe = &entrybuf[j];

                /* Try to match numeric fields first. */
                if (tfe->tag_offset[tag_length] != idx.tag_seek[tag_length])
                    continue;

                /* Now it's time to do the hash matching. */
                if (tfe->tag_offset[tag_filename] != idx.tag_seek[tag_filename])
                {
                    int match_count = 0;

                    /* No filename match, check if we can match two other tags. */
#define tmpdb_match(tag) \
    if (tfe->tag_offset[tag] == idx.tag_seek[tag]) \
        match_count++

                    tmpdb_match(tag_artist);
                    tmpdb_match(tag_album);
                    tmpdb_match(tag_title);

                    if (match_count < 3)
                    {
                        /* Still no match found, give up. */
                        continue;
                    }
                }

                /* A match found, now copy & resurrect the statistical data. */
#define tmpdb_copy_tag(tag) \
    tfe->tag_offset[tag] = idx.tag_seek[tag]

                tmpdb_copy_tag(tag_playcount);
                tmpdb_copy_tag(tag_rating);
                tmpdb_copy_tag(tag_playtime);
                tmpdb_copy_tag(tag_lastplayed);
                tmpdb_copy_tag(tag_commitid);
                tmpdb_copy_tag(tag_lastelapsed);
                tmpdb_copy_tag(tag_lastoffset);

                /* Avoid processing this entry again. */
                idx.flag |= FLAG_RESURRECTED;

                lseek(masterfd, -(off_t)sizeof(struct index_entry), SEEK_CUR);
                if (write_index_entries(masterfd, &idx, 1) != sizeof(struct index_entry))
                {
                    logf("masterfd writeback fail #1");
                    close(masterfd);
                    return false;
                }

                logf("Entry resurrected");
            }
        }


        /* Restore the master index position. */
        lseek(masterfd, masterfd_pos, SEEK_SET);

        /* Commit the data to the index. */
        for (i = 0; i < count && !USR_CANCEL; i++)
        {
            int loc = lseek(masterfd, 0, SEEK_CUR);

            if (read_index_entries(masterfd, &idx, 1) != sizeof(struct index_entry))
            {
                logf("read fail #3");
                close(masterfd);
                return false;
            }

            for (j = 0; j < TAG_COUNT; j++)
            {
                if (!TAGCACHE_IS_NUMERIC(j))
                    continue;

                idx.tag_seek[j] = entrybuf[i].tag_offset[j];
            }
            idx.flag = entrybuf[i].flag;

            if (idx.tag_seek[tag_commitid])
            {
                /* Data has been resurrected. */
                idx.flag |= FLAG_DIRTYNUM;
            }
            else if (tc_stat.ready && current_tcmh.commitid > 0)
            {
                idx.tag_seek[tag_commitid] = current_tcmh.commitid;
                idx.flag |= FLAG_DIRTYNUM;
            }

            /* Write back the updated index. */
            lseek(masterfd, loc, SEEK_SET);
            if (write_index_entries(masterfd, &idx, 1) != sizeof(struct index_entry))
            {
                logf("write fail");
                close(masterfd);
                return false;
            }
        }

        entries_processed += count;
        logf("%d/%" PRId32 " entries processed", entries_processed, h->entry_count);
    }

    close(masterfd);

    return true;
}

#ifdef TC_SEEN_BITMAP
/* ------------------------------------------------------------------------
 * Sorting an index on the card, for a library too big for tempbuf.
 *
 * build_index() holds every string of a sorted index in tempbuf to sort
 * it; on the player that ran out at one or two thousand songs. When an
 * index does not fit, build_index_ext() sorts it in pieces instead:
 *   1. read the old index file and the new tags into tempbuf until it is
 *      full, sort that and write it out as a run file; repeat;
 *   2. merge the run files two at a time until one is left;
 *   3. write the index file from the last run, merging repeats of a unique
 *      tag, and note each string's new place;
 *   4. point the master index entries at the new places.
 * Only an array of seek positions (4 bytes a string) stays in memory.
 * The files come out as build_index() writes them: entries in the same
 * order (equal strings are ordered by where they came from, which also
 * keeps the variant build_index() keeps of a unique tag that differs only
 * in case: the old one, else the first new one).
 * --------------------------------------------------------------------- */
#define TAGCACHE_FILE_RUN "database_run%d.tcd"
#define EXT_RUN_MAX 64          /* run file numbers: n runs use 2n-1 */
#define EXT_WORK_MIN (4 * TAGCACHE_BUFSZ)

struct ext_rec {                /* in a run file, followed by the string */
    int32_t ref;                /* < nold: old string; else new entry */
    int32_t len;                /* string length with its NUL */
};

static bool tag_ext[TAG_COUNT]; /* set by commit_fits() */

static int ext_strcmp(const char *a, const char *b)
{
    /* as compare() */
    if (strcmp(a, UNTAGGED) == 0)
        return strcmp(b, UNTAGGED) == 0 ? 0 : -1;
    if (strcmp(b, UNTAGGED) == 0)
        return 1;
    return strncasecmp(a, b, TAG_MAXLEN);
}

static int ext_compare(const void *p1, const void *p2)
{
    const struct ext_rec *r1 = *(const struct ext_rec * const *)p1;
    const struct ext_rec *r2 = *(const struct ext_rec * const *)p2;
    int c;

    do_timed_yield();
    c = ext_strcmp((const char *)(r1 + 1), (const char *)(r2 + 1));
    if (c != 0)
        return c;
    return r1->ref < r2->ref ? -1 : (r1->ref > r2->ref);
}

static int ext_open_run(int n, int flags)
{
    char buf[MAX_PATH];
    return open_pathfmt(buf, sizeof(buf), flags, "%s/" TAGCACHE_FILE_RUN,
                        tc_stat.db_path, n);
}

static void ext_remove_run(int n)
{
    char buf[MAX_PATH];
    snprintf(buf, sizeof(buf), TAGCACHE_FILE_RUN, n);
    remove_db_file(buf);
}

/* Reads one record into rec (struct, then the string): false at the end
 * of the run or on a damaged one (*bad set). */
static bool ext_read_rec(int fd, struct ext_rec *rec, bool *bad)
{
    ssize_t rc = read(fd, rec, sizeof(*rec));
    if (rc == 0)
        return false;
    if (rc != sizeof(*rec) || rec->len <= 0 || rec->len > TAGCACHE_BUFSZ
        || read(fd, rec + 1, rec->len) != rec->len)
    {
        *bad = true;
        return false;
    }
    ((char *)(rec + 1))[rec->len - 1] = '\0';
    return true;
}

static bool ext_write_rec(int fd, const struct ext_rec *rec)
{
    ssize_t n = sizeof(*rec) + rec->len;
    return write(fd, rec, n) == n;
}

/* The run being filled: records from the top of the area down, pointers
 * to them from the bottom up. */
struct ext_fill {
    char *base;
    long size;
    long nptr;                  /* pointers at base */
    long top;                   /* records start here */
    int runs;
};

static bool ext_flush(struct ext_fill *f)
{
    struct ext_rec **ptr = (struct ext_rec **)f->base;
    int fd;
    long i;

    if (f->nptr == 0)
        return true;
    if (f->runs >= EXT_RUN_MAX / 2)
        return false;   /* too many to merge: refuse before any write */
    qsort(ptr, f->nptr, sizeof(*ptr), ext_compare);
    fd = ext_open_run(f->runs, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return false;
    for (i = 0; i < f->nptr; i++)
    {
        if (!ext_write_rec(fd, ptr[i]))
        {
            close(fd);
            return false;
        }
        do_timed_yield();
    }
    close(fd);
    f->runs++;
    f->nptr = 0;
    f->top = f->size;
    return true;
}

static bool ext_add(struct ext_fill *f, int32_t ref, const char *str)
{
    long len = strlen(str) + 1;
    long need = ALIGN_UP(sizeof(struct ext_rec) + len, sizeof(long));

    if ((f->nptr + 1) * (long)sizeof(void *) > f->top - need)
    {
        if (!ext_flush(f))
            return false;
    }
    f->top -= need;
    struct ext_rec *rec = (struct ext_rec *)(f->base + f->top);
    rec->ref = ref;
    rec->len = len;
    memcpy(rec + 1, str, len);
    ((struct ext_rec **)f->base)[f->nptr++] = rec;
    return true;
}

/* Merges runs a and b into run out. */
static bool ext_merge2(int a, int b, int out, char *buf)
{
    struct ext_rec *rec_a = (struct ext_rec *)buf;
    struct ext_rec *rec_b = (struct ext_rec *)(buf + sizeof(struct ext_rec)
                                            + TAGCACHE_BUFSZ);
    bool bad = false, ok = true;
    int fa = ext_open_run(a, O_RDONLY);
    int fb = ext_open_run(b, O_RDONLY);
    int fo = ext_open_run(out, O_WRONLY | O_CREAT | O_TRUNC);

    if (fa < 0 || fb < 0 || fo < 0)
        ok = false;
    else
    {
        bool ha = ext_read_rec(fa, rec_a, &bad);
        bool hb = ext_read_rec(fb, rec_b, &bad);

        while (ok && !bad && (ha || hb))
        {
            bool take_a = ha && (!hb || ext_compare(&rec_a, &rec_b) <= 0);
            if (!ext_write_rec(fo, take_a ? rec_a : rec_b))
                ok = false;
            else if (take_a)
                ha = ext_read_rec(fa, rec_a, &bad);
            else
                hb = ext_read_rec(fb, rec_b, &bad);
        }
        if (bad)
            ok = false;
    }
    if (fa >= 0) close(fa);
    if (fb >= 0) close(fb);
    if (fo >= 0) close(fo);
    ext_remove_run(a);
    ext_remove_run(b);
    return ok;
}

#ifdef TC_SEEN_BITMAP
/* Writes rec to the index file as step 3 of build_index_ext() does: a
 * unique tag once (case aside), newseek[ref] = where its string is. */
static bool ext_emit(int fd, const struct ext_rec *rec, bool unique,
                     char *prev, bool *have_prev, int32_t *prevseek,
                     int32_t *newseek, long nref, struct tagcache_header *tch)
{
    const char *str = (const char *)(rec + 1);

    if (rec->ref < 0 || rec->ref >= nref)
        return false;
    /* as tempbuf_insert(): a unique tag once, case aside */
    if (!(unique && *have_prev && strcasecmp(str, prev) == 0))
    {
        struct tagfile_entry fe;
        int length = rec->len;

        *prevseek = lseek(fd, 0, SEEK_CUR);
        fe.tag_length = length;
        fe.idx_id = unique ? -1 : rec->ref;
        if ((fe.tag_length + sizeof(struct tagfile_entry))
            % TAGFILE_ENTRY_CHUNK_LENGTH)
        {
            fe.tag_length += TAGFILE_ENTRY_CHUNK_LENGTH -
                ((fe.tag_length + sizeof(struct tagfile_entry))
                 % TAGFILE_ENTRY_CHUNK_LENGTH);
        }
        if (write_tagfile_entry(fd, &fe) != sizeof(fe)
            || write(fd, str, length) != length)
            return false;
        if (fe.tag_length - length > 0)
            write(fd, "XXXXXXXX", fe.tag_length - length);
        tch->entry_count++;
        memcpy(prev, str, rec->len);   /* len <= TAGCACHE_BUFSZ, ends in NUL */
        *have_prev = true;
    }
    if (newseek[rec->ref] >= 0)
        return false;   /* two strings for one entry */
    newseek[rec->ref] = *prevseek;
    return true;
}

/* The next string of the old index file, in file order, as a record:
 * a unique tag's ref is its ordinal (oldseek[] gets its place), any
 * other tag's the master entry it belongs to. Skips deleted strings.
 * False at the end (*left entries read) or on a damaged file (*bad). */
static bool ext_old_rec(int fd, struct ext_rec *rec, bool unique,
                        int32_t *oldseek, long *nold, long nmaster,
                        long *left, bool *bad)
{
    while (*left > 0)
    {
        struct tagfile_entry entry;
        char *str = (char *)(rec + 1);
        int loc = lseek(fd, 0, SEEK_CUR);

        (*left)--;
        switch (read_tagfile_entry_and_tag(fd, &entry, str, TAGCACHE_BUFSZ))
        {
            case e_SUCCESS_LEN_ZERO:
                continue;
            case e_SUCCESS:
                break;
            default:
                *bad = true;
                return false;
        }
        if (unique)
        {
            oldseek[*nold] = loc;
            rec->ref = (*nold)++;
        }
        else
        {
            rec->ref = entry.idx_id;
            if (rec->ref < 0 || rec->ref >= nmaster)
            {
                *bad = true;
                return false;
            }
        }
        rec->len = strlen(str) + 1;
        return true;
    }
    return false;
}

/* The free end of tempbuf as an index_entry buffer for the master index
 * passes. With IDX_BUF_DEPTH (16) entries a pass read, sought back and
 * wrote 1.5 KB at a time: each sorted tag took 1.7 s to rewrite the
 * master index of 923 entries on the player, even for a tag file of
 * a few strings (2026-12-17). NULL when it holds no more than idxbuf. */
static struct index_entry *idx_bigbuf(const char *from, const char *end,
                                      int *depth)
{
    const char *a = (const char *)ALIGN_UP((uintptr_t)from, sizeof(long));
    long n = (end > a) ? (end - a) / (long)sizeof(struct index_entry) : 0;
    if (n <= IDX_BUF_DEPTH)
        return NULL;
    *depth = (int)MIN(n, 0x7fffL);
    return (struct index_entry *)a;
}
#endif

/* Like build_index(), for a sorted index that does not fit in tempbuf.
 * Same return values. */
static int NO_INLINE build_index_ext(int index_type, struct tagcache_header *h,
                           int tmpfd)
{
    struct tagcache_header tch;
    struct master_header tcmh;
    struct index_entry idxbuf[IDX_BUF_DEPTH];
    struct ext_fill fill;
    bool unique = TAGCACHE_IS_UNIQUE(index_type);
    bool error = false, init;
    long nold = 0;              /* old strings (unique) or master entries */
    long nmaster = 0;
    int32_t *oldseek = NULL;    /* unique: seek of each old string */
    long i;
    int fd = -1, masterfd = -1, run_lo, run_hi;
    int masterfd_pos;
    long newbase;               /* ref of the first new entry */
    bool merge = false;
    long old_count = 0;         /* entries of the old index file */
    int out_run = -1;           /* merge: the new index file, renamed last */

    logf("Building index on the card: %d", index_type);

    masterfd = open_master_fd(&tcmh, false);
    if (masterfd >= 0)
    {
        nmaster = tcmh.tch.entry_count;
        close(masterfd);
        masterfd = -1;
    }
    else
        remove_files(); /* as build_index() */

    /* 1. runs */
    fd = open_tag_fd(&tch, index_type, true);
    if (fd >= 0 && unique)
        oldseek = (int32_t *)tempbuf;
    else if (!unique)
        nold = nmaster;

#ifdef TC_SEEN_BITMAP
    /* An update: the old file is in order already. Only the new strings
     * are sorted, then merged with it while it is read (step 3). Sorting
     * all of it again in runs took 6-9 s for the titles of 923 songs on
     * the player, for one new song (2026-12-17). */
    merge = fd >= 0 && nmaster > 0 && h->entry_count > 0;
#endif
    if (fd >= 0)
        old_count = tch.entry_count;

    fill.base = tempbuf + ALIGN_UP((unique && fd >= 0 ? tch.entry_count : 0)
                                   * sizeof(int32_t), sizeof(long));
    fill.size = tempbuf_size - (fill.base - tempbuf);
    fill.size &= ~(long)(sizeof(long) - 1);
    fill.nptr = 0;
    fill.top = fill.size;
    fill.runs = 0;
    if (fill.size < EXT_WORK_MIN)
    {
        if (fd >= 0)
            close(fd);
        return 0;
    }

    if (fd >= 0 && !merge)
    {
        for (i = 0; i < tch.entry_count && !USR_CANCEL; i++)
        {
            struct tagfile_entry entry;
            int loc = lseek(fd, 0, SEEK_CUR);
            int32_t ref;

            switch (read_tagfile_entry_and_tag(fd, &entry, build_idx_buf,
                                               build_idx_bufsz))
            {
                case e_SUCCESS_LEN_ZERO:
                    continue;
                case e_SUCCESS:
                    break;
                default:
                    close(fd);
                    return -2;
            }
            if (unique)
            {
                oldseek[nold] = loc;
                ref = nold++;
            }
            else
            {
                ref = entry.idx_id;     /* the master entry it belongs to */
                if (ref < 0 || ref >= nmaster)
                {
                    close(fd);
                    for (long r = 0; r < fill.runs; r++)
                        ext_remove_run(r);
                    return -2;          /* nothing written yet */
                }
            }
            if (!ext_add(&fill, ref, build_idx_buf))
            {
                close(fd);
                return 0;
            }
            do_timed_yield();
        }
    }

    /* above the old ordinals: in a merge they are counted in step 3 */
    newbase = (merge && unique) ? old_count : nold;
    lseek(tmpfd, sizeof(struct tagcache_header), SEEK_SET);
    for (i = 0; i < h->entry_count && !USR_CANCEL; i++)
    {
        struct temp_file_entry entry;

        if (read(tmpfd, &entry, sizeof(entry)) != sizeof(entry)
            || entry.tag_length[index_type] >= build_idx_bufsz)
        {
            error = true;
            break;
        }
        lseek(tmpfd, entry.tag_offset[index_type], SEEK_CUR);
        if (read(tmpfd, build_idx_buf, entry.tag_length[index_type])
            != entry.tag_length[index_type])
        {
            error = true;
            break;
        }
        str_setlen(build_idx_buf, entry.tag_length[index_type]);
        if (!ext_add(&fill, newbase + i, build_idx_buf))
        {
            if (fd >= 0)
                close(fd);
            return 0;
        }
        lseek(tmpfd, entry.data_length - entry.tag_offset[index_type]
              - entry.tag_length[index_type], SEEK_CUR);
        do_timed_yield();
    }
    /* the old file is read: free its handle for the merge (tmpfd, three
     * run files, the font) and write the new one in its place below */
    if (fd >= 0)
    {
        close(fd);
        fd = -1;
    }
    if (error || USR_CANCEL || !ext_flush(&fill))
    {
        for (i = 0; i < fill.runs; i++)
            ext_remove_run(i);
        return error ? -2 : USR_CANCEL ? -1 : 0;
    }

    /* 2. merge: runs run_lo..run_hi-1 are live; new ones go on top */
    run_lo = 0;
    run_hi = fill.runs;
    while (run_hi - run_lo > 1 && !USR_CANCEL)
    {
        if (run_hi >= EXT_RUN_MAX)
        {
            error = true;   /* cannot happen: ext_flush() stops at half */
            break;
        }
        if (!ext_merge2(run_lo, run_lo + 1, run_hi, fill.base))
        {
            error = true;
            break;
        }
        run_lo += 2;
        run_hi++;
    }
    if (error || USR_CANCEL)
    {
        for (i = run_lo; i < run_hi; i++)
            ext_remove_run(i);
        return error ? -2 : -1;
    }

    /* 3. the index file from the last run (merged with the old file in
     * an update); newseek[ref] = its place */
    long nref = newbase + h->entry_count;
    int32_t *newseek = (int32_t *)fill.base;
    char *prev = (char *)(newseek + nref);
    struct ext_rec *rec = (struct ext_rec *)ALIGN_UP((uintptr_t)
                          (prev + TAGCACHE_BUFSZ), sizeof(long));
    struct ext_rec *rec2 = (struct ext_rec *)ALIGN_UP((uintptr_t)
                          ((char *)(rec + 1) + TAGCACHE_BUFSZ), sizeof(long));
    if ((char *)(rec2 + 1) + TAGCACHE_BUFSZ > tempbuf + tempbuf_size)
    {
        /* commit_fits() checked this: nothing has been written yet */
        error = true;
        goto ext_cleanup;
    }
    for (i = 0; i < nref; i++)
        newseek[i] = -1;

    if (merge)
    {
        /* written beside the old file, which is read meanwhile */
        out_run = run_hi;
        fd = ext_open_run(out_run, O_RDWR | O_CREAT | O_TRUNC);
        if (fd < 0)
        {
            out_run = -1;
            error = true;
            goto ext_cleanup;
        }
    }
    else if (fd < 0)
    {
        fd = open_pathfmt(build_idx_buf, build_idx_bufsz,
                          O_RDWR | O_CREAT | O_TRUNC,
                          "%s/" TAGCACHE_FILE_INDEX,
                          tc_stat.db_path, index_type);
        if (fd < 0)
        {
            error = true;
            goto ext_cleanup;
        }
    }
    tch.magic = TAGCACHE_MAGIC;
    tch.entry_count = 0;
    tch.datasize = 0;
    lseek(fd, 0, SEEK_SET);
    if (write_tagcache_header(fd, &tch) != sizeof(struct tagcache_header))
    {
        error = true;
        goto ext_cleanup;
    }
    ftruncate(fd, sizeof(struct tagcache_header));

    {
        int runfd = run_hi > run_lo ? ext_open_run(run_lo, O_RDONLY) : -1;
        bool bad = false, have_prev = false;
        int32_t prevseek = -1;

        if (runfd < 0 && run_hi > run_lo)
        {
            error = true;
            goto ext_cleanup;
        }
        if (merge)
        {
            struct tagcache_header otch;
            int oldfd = open_tag_fd(&otch, index_type, false);
            long left = old_count;
            bool ha, hb;

            if (oldfd < 0)
                bad = true;
            ha = !bad && ext_old_rec(oldfd, rec, unique, oldseek, &nold,
                                     nmaster, &left, &bad);
            hb = !bad && runfd >= 0 && ext_read_rec(runfd, rec2, &bad);
            /* as ext_merge2(): old strings first among equals, as their
             * refs are lower */
            while (!bad && (ha || hb))
            {
                bool take_a = ha && (!hb || ext_compare(&rec, &rec2) <= 0);
                if (!ext_emit(fd, take_a ? rec : rec2, unique, prev,
                              &have_prev, &prevseek, newseek, nref, &tch))
                {
                    bad = true;
                    break;
                }
                if (take_a)
                    ha = ext_old_rec(oldfd, rec, unique, oldseek, &nold,
                                     nmaster, &left, &bad);
                else
                    hb = ext_read_rec(runfd, rec2, &bad);
                do_timed_yield();
            }
            if (oldfd >= 0)
                close(oldfd);
#ifdef TC_BUILD_TIMES
            bt.tag_merge |= 1UL << index_type;
#endif
        }
        else
        {
            while (runfd >= 0 && ext_read_rec(runfd, rec, &bad))
            {
                if (!ext_emit(fd, rec, unique, prev, &have_prev, &prevseek,
                              newseek, nref, &tch))
                {
                    bad = true;
                    break;
                }
                do_timed_yield();
            }
        }
        if (runfd >= 0)
        {
            close(runfd);
            ext_remove_run(run_lo);
        }
        if (bad)
        {
            error = true;
            goto ext_cleanup_written;
        }
    }

    /* 4. the master index entries; prev and the records are free again */
    int depth = IDX_BUF_DEPTH;
    struct index_entry *ib = idx_bigbuf(prev, tempbuf + tempbuf_size, &depth);
    if (!ib)
        ib = idxbuf;
#ifdef TC_BUILD_TIMES
    if (!bt.idx_depth || depth < bt.idx_depth)
        bt.idx_depth = depth;
#endif
    masterfd = open_db_fd(TAGCACHE_FILE_MASTER, O_RDWR);
    if (masterfd < 0)
    {
        masterfd = open_db_fd(TAGCACHE_FILE_MASTER,
                              O_WRONLY | O_CREAT | O_TRUNC);
        if (masterfd < 0)
        {
            error = true;
            goto ext_cleanup_written;
        }
        memset(&tcmh, 0, sizeof(struct master_header));
        tcmh.tch = *h;
        tcmh.tch.entry_count = 0;
        tcmh.tch.datasize = 0;
        tcmh.dirty = true;
        write_master_header(masterfd, &tcmh);
        init = true;
        masterfd_pos = lseek(masterfd, 0, SEEK_CUR);
    }
    else
    {
        if (read_master_header(masterfd, &tcmh) != sizeof(struct master_header)
            || tcmh.tch.magic != TAGCACHE_MAGIC)
        {
            error = true;
            goto ext_cleanup_written;
        }
        masterfd_pos = lseek(masterfd, tcmh.tch.entry_count
                             * sizeof(struct index_entry), SEEK_CUR);
        init = (masterfd_pos == ffilesize(masterfd));

        lseek(masterfd, sizeof(struct master_header), SEEK_SET);
        for (i = 0; i < tcmh.tch.entry_count && !error; )
        {
            int j, n = MIN(tcmh.tch.entry_count - i, depth);
            int loc = lseek(masterfd, 0, SEEK_CUR);

            if (read_index_entries(masterfd, ib, n)
                != (ssize_t)sizeof(struct index_entry) * n)
            {
                error = true;
                break;
            }
            for (j = 0; j < n; j++)
            {
                int32_t seek;
                if (ib[j].flag & FLAG_DELETED)
                    continue;
                if (unique)
                {
                    /* oldseek[] is in file order: find the string */
                    long lo = 0, hi = nold;
                    int32_t want = ib[j].tag_seek[index_type];
                    seek = -1;
                    while (lo < hi)
                    {
                        long mid = (lo + hi) / 2;
                        if (oldseek[mid] < want)
                            lo = mid + 1;
                        else
                            hi = mid;
                    }
                    if (lo < nold && oldseek[lo] == want)
                        seek = newseek[lo];
                }
                else
                    seek = (i + j < nold) ? newseek[i + j] : -1;
                if (seek < 0)
                {
                    logf("ext update error: %ld", i + j);
                    error = true;
                    break;
                }
                ib[j].tag_seek[index_type] = seek;
            }
            lseek(masterfd, loc, SEEK_SET);
            if (!error && write_index_entries(masterfd, ib, n)
                != (ssize_t)sizeof(struct index_entry) * n)
                error = true;
            i += n;
            do_timed_yield();
        }
    }

    lseek(masterfd, masterfd_pos, SEEK_SET);
    for (i = 0; i < h->entry_count && !error; )
    {
        int j, n = MIN(h->entry_count - i, depth);
        int loc = lseek(masterfd, 0, SEEK_CUR);

        if (init)
            memset(ib, 0, sizeof(struct index_entry) * n);
        else
        {
            if (read_index_entries(masterfd, ib, n)
                != (ssize_t)sizeof(struct index_entry) * n)
            {
                error = true;
                break;
            }
            lseek(masterfd, loc, SEEK_SET);
        }
        for (j = 0; j < n; j++)
        {
            int32_t seek = newseek[newbase + i + j];
            if (seek < 0)
            {
                error = true;
                break;
            }
            ib[j].tag_seek[index_type] = seek;
        }
        if (!error && write_index_entries(masterfd, ib, n)
            != (ssize_t)sizeof(struct index_entry) * n)
            error = true;
        i += n;
        do_timed_yield();
    }

ext_cleanup_written:
    tch.datasize = lseek(fd, 0, SEEK_END) - sizeof(struct tagcache_header);
    lseek(fd, 0, SEEK_SET);
    write_tagcache_header(fd, &tch);
    if (index_type != tag_filename)
        h->datasize += tch.datasize;
ext_cleanup:
    for (i = run_lo; i < run_hi; i++)
        ext_remove_run(i);
    if (fd >= 0)
        close(fd);
    if (masterfd >= 0)
        close(masterfd);
    if (out_run >= 0)
    {
        /* the merged file takes the old one's place */
        if (!error)
        {
            char from[MAX_PATH], to[MAX_PATH];
            snprintf(from, sizeof(from), "%s/" TAGCACHE_FILE_RUN,
                     tc_stat.db_path, out_run);
            snprintf(to, sizeof(to), "%s/" TAGCACHE_FILE_INDEX,
                     tc_stat.db_path, index_type);
            remove(to);
            if (rename(from, to) < 0)
                error = true;
        }
        if (error)
            ext_remove_run(out_run);
    }
    return error ? -2 : 1;
}
#endif

/**
 * Return values:
 *     > 0   success
 *    == 0   temporary failure
 *     < 0   fatal error
 */
static int NO_INLINE build_index(int index_type, struct tagcache_header *h, int tmpfd)
{
    int i;
    struct tagcache_header tch;
    struct master_header   tcmh;
    struct index_entry idxbuf[IDX_BUF_DEPTH];
    struct index_entry *ib = idxbuf;   /* idx_bigbuf() when it fits */
    int depth = IDX_BUF_DEPTH;
#ifdef TC_SEEN_BITMAP
    bool old_complete = false;  /* every string of the old file is loaded */
#endif
    int idxbuf_pos;
    int fd = -1, masterfd;
    bool error = false;
    int init;
    int masterfd_pos;

    logf("Building index: %d", index_type);

    /* Check the number of entries we need to allocate ram for. */
    commit_entry_count = h->entry_count + 1;

    masterfd = open_master_fd(&tcmh, false);
    if (masterfd >= 0)
    {
        commit_entry_count += tcmh.tch.entry_count;
        close(masterfd);
    }
    else
        remove_files(); /* Just to be sure we are clean. */

    /* Open the index file, which contains the tag names. */
    fd = open_tag_fd(&tch, index_type, true);
    if (fd >= 0)
    {
        logf("tch.datasize=%" PRId32, tch.datasize);
        lookup_buffer_depth = 1 +
        /* First part */ commit_entry_count +
        /* Second part */ (tch.datasize / TAGFILE_ENTRY_CHUNK_LENGTH);
    }
    else
    {
        lookup_buffer_depth = 1 +
        /* First part */ commit_entry_count +
        /* Second part */ 0;
    }

    logf("lookup_buffer_depth=%ld", lookup_buffer_depth);
    logf("commit_entry_count=%ld", commit_entry_count);

    /* Allocate buffer for all index entries from both old and new
     * tag files. */
    tempbufidx = 0;
    tempbuf_pos = commit_entry_count * sizeof(struct tempbuf_searchidx);

#ifdef TC_SEEN_BITMAP
    /* An index that is not sorted (filename) never touches tempbuf: its
     * tags go straight from the temporary file to the index file. Yet it
     * was made to reserve the arrays below, and with long paths the
     * lookup alone took more room than any sorted index (simulator,
     * 2026-12-17): the filename index set the song limit. */
    if (!TAGCACHE_IS_SORTED(index_type))
        goto tempbuf_ready;
#endif

    /* Check the room before using it: the lookup memset below ran before
     * the check further down, and with a few thousand files it cleared
     * memory past the end of tempbuf (the simulator crashed at 3,000 files,
     * 2026-12-17; the player overwrote whatever follows the heap). */
    if ((long)tempbuf_size - 8 - tempbuf_pos
        - lookup_buffer_depth * (long)sizeof(void **)
        - TAGFILE_ENTRY_AVG_LENGTH * commit_entry_count < 0)
    {
        logf("Buffer way too small!");
        if (fd >= 0)
            close(fd);
        return 0;
    }

    /* Allocate lookup buffer. The first portion of commit_entry_count
     * contains the new tags in the temporary file and the second
     * part for locating entries already in the db.
     *
     *  New tags  Old tags
     * +---------+---------------------------+
     * |  index  | position/ENTRY_CHUNK_SIZE |  lookup buffer
     * +---------+---------------------------+
     *
     * Old tags are inserted to a temporary buffer with position:
     *     tempbuf_insert(position/ENTRY_CHUNK_SIZE, ...);
     * And new tags with index:
     *     tempbuf_insert(idx, ...);
     *
     * The buffer is sorted and written into tag file:
     *     tempbuf_sort(...);
     * leaving master index locations messed up.
     *
     * That is fixed using the lookup buffer for old tags:
     *     new_seek = tempbuf_find_location(old_seek, ...);
     * and for new tags:
     *     new_seek = tempbuf_find_location(idx);
     */
    lookup = (struct tempbuf_searchidx **)&tempbuf[tempbuf_pos];
    tempbuf_pos += lookup_buffer_depth * sizeof(void **);
    memset(lookup, 0, lookup_buffer_depth * sizeof(void **));

    /* And calculate the remaining data space used mainly for storing
     * tag data (strings). */
    tempbuf_left = tempbuf_size - tempbuf_pos - 8;
    if (tempbuf_left - TAGFILE_ENTRY_AVG_LENGTH * commit_entry_count < 0)
    {
        logf("Buffer way too small!");
        close(fd);
        return 0;
    }

#ifdef TC_SEEN_BITMAP
tempbuf_ready:
#endif
    if (fd >= 0)
    {
        /**
         * If tag file contains unique tags (sorted index), we will load
         * it entirely into memory so we can resort it later for use with
         * chunked browsing.
         */
        if (TAGCACHE_IS_SORTED(index_type))
        {
            logf("loading tags...");
#ifdef TC_SEEN_BITMAP
            old_complete = true;
#endif
            for (i = 0; i < tch.entry_count && !USR_CANCEL; i++)
            {
                struct tagfile_entry entry;
                int loc = lseek(fd, 0, SEEK_CUR);
                bool ret;
                switch (read_tagfile_entry_and_tag(fd, &entry, build_idx_buf, build_idx_bufsz))
                {
                    case e_SUCCESS_LEN_ZERO: /* Skip deleted entries. */
#ifdef TC_SEEN_BITMAP
                        old_complete = false;   /* a rewrite drops it */
#endif
                        continue;
                    case e_SUCCESS:
                         break;
                    case e_ENTRY_SIZEMISMATCH:
                        logf("read error #7");
                        close(fd);
                        return -2;
                    case e_TAG_TOOLONG:
                        logf("too long tag #3");
                        close(fd);
                        return -2;
                    case e_TAG_SIZEMISMATCH:
                        logf("read error #8");
                        close(fd);
                        return -2;
                }

                /**
                 * Save the tag and tag id in the memory buffer. Tag id
                 * is saved so we can later reindex the master lookup
                 * table when the index gets resorted.
                 */
#ifdef TC_SEEN_BITMAP
                long before = tempbufidx;
#endif
                ret = tempbuf_insert(build_idx_buf, loc/TAGFILE_ENTRY_CHUNK_LENGTH
                                     + commit_entry_count, entry.idx_id,
                                     TAGCACHE_IS_UNIQUE(index_type));
                if (!ret)
                {
                    close(fd);
                    return -3;
                }
#ifdef TC_SEEN_BITMAP
                /* where it is now, for an index kept as it is
                 * (tempbuf_sort() sets it again otherwise) */
                if (tempbufidx > before)
                    ((struct tempbuf_searchidx *)tempbuf)[before].seek = loc;
#endif
                do_timed_yield();
            }
            logf("done");
        }
        else
            tempbufidx = tch.entry_count;
    }
    else
    {
        logf("Create New Index: %d", index_type);
        /**
         * Creating new index file to store the tags. No need to preload
         * anything whether the index type is sorted or not.
         *
         * Note: although we are creating a file under the db path, it must
         * already exist by this point so no mkdir is required.
         */
        fd = open_pathfmt(build_idx_buf, build_idx_bufsz,
                          O_WRONLY | O_CREAT | O_TRUNC,
                          "%s/" TAGCACHE_FILE_INDEX,
                          tc_stat.db_path, index_type);
        if (fd < 0)
        {
            logf(TAGCACHE_FILE_INDEX " open fail", index_type);
            return -2;
        }

        tch.magic = TAGCACHE_MAGIC;
        tch.entry_count = 0;
        tch.datasize = 0;

        if (write_tagcache_header(fd, &tch) != sizeof(struct tagcache_header))
        {
            logf("header write failed");
            close(fd);
            return -2;
        }
    }

    /* Loading the tag lookup file as "master file". */
    logf("Loading index file");
    masterfd = open_db_fd(TAGCACHE_FILE_MASTER, O_RDWR);

    if (masterfd < 0)
    {
        logf("Creating new DB");
        masterfd = open_db_fd(TAGCACHE_FILE_MASTER, O_WRONLY | O_CREAT | O_TRUNC);

        if (masterfd < 0)
        {
            logf("Failure to create index file (%s)", TAGCACHE_FILE_MASTER);
            close(fd);
            return -2;
        }

        /* Write the header (write real values later). */
        memset(&tcmh, 0, sizeof(struct master_header));
        tcmh.tch = *h;
        tcmh.tch.entry_count = 0;
        tcmh.tch.datasize = 0;
        tcmh.dirty = true;
        write_master_header(masterfd, &tcmh);
        init = true;
        masterfd_pos = lseek(masterfd, 0, SEEK_CUR);
    }
    else
    {
        /**
         * Master file already exists so we need to process the current
         * file first.
         */
        init = false;

        if (read_master_header(masterfd, &tcmh) != sizeof(struct master_header) ||
            tcmh.tch.magic != TAGCACHE_MAGIC)
        {
            logf("header error");
            close(fd);
            close(masterfd);
            return -2;
        }

        /**
         * If we reach end of the master file, we need to expand it to
         * hold new tags. If the current index is not sorted, we can
         * simply append new data to end of the file.
         * However, if the index is sorted, we need to update all tag
         * pointers in the master file for the current index.
         */
        masterfd_pos = lseek(masterfd, tcmh.tch.entry_count * sizeof(struct index_entry),
            SEEK_CUR);
        if (masterfd_pos == ffilesize(masterfd))
        {
            logf("appending...");
            init = true;
        }
    }

    /**
     * Load new unique tags in memory to be sorted later and added
     * to the master lookup file.
     */
    if (TAGCACHE_IS_SORTED(index_type))
    {
        lseek(tmpfd, sizeof(struct tagcache_header), SEEK_SET);
        /* h is the header of the temporary file containing new tags. */
        logf("inserting new tags...");
        for (i = 0; i < h->entry_count && !USR_CANCEL; i++)
        {
            struct temp_file_entry entry;

            if (read(tmpfd, &entry, sizeof(struct temp_file_entry)) !=
                sizeof(struct temp_file_entry))
            {
                logf("read fail #3");
                error = true;
                goto error_exit;
            }

            /* Read data. */
            if (entry.tag_length[index_type] >= build_idx_bufsz)
            {
                logf("too long entry!");
                error = true;
                goto error_exit;
            }

            lseek(tmpfd, entry.tag_offset[index_type], SEEK_CUR);
            if (read(tmpfd, build_idx_buf, entry.tag_length[index_type]) !=
                entry.tag_length[index_type])
            {
                logf("read fail #4");
                error = true;
                goto error_exit;
            }
            str_setlen(build_idx_buf, entry.tag_length[index_type]);

#if defined(PLUGIN)
            if (user_check_tag(index_type, build_idx_buf))
#endif /*defined(PLUGIN)*/
            {
                if (TAGCACHE_IS_UNIQUE(index_type))
                    error = !tempbuf_insert(build_idx_buf, i, -1, true);
                else
                    error = !tempbuf_insert(build_idx_buf, i,
                                            tcmh.tch.entry_count + i, false);

                if (error)
                {
                    logf("insert error");
                    goto error_exit;
                }
            }
            /* Skip to next. */
            lseek(tmpfd, entry.data_length - entry.tag_offset[index_type] -
                    entry.tag_length[index_type], SEEK_CUR);
            do_timed_yield();
        }
        logf("done");

#ifdef TC_SEEN_BITMAP
        /* Every new string is already in the old file (the artist, album
         * or genre of a new episode): the file and the old entries' seeks
         * stay as they are. Sorting and writing it again, then rewriting
         * the master index for it, took 1.2-1.8 s a tag on the player for
         * one new song (2026-12-17). A file with deleted strings or merged
         * duplicates is written again, as a rewrite would change it. */
        if (TAGCACHE_IS_UNIQUE(index_type) && old_complete && !error
            && tempbufidx == tch.entry_count)
        {
#ifdef TC_BUILD_TIMES
            bt.tag_kept |= 1UL << index_type;
#endif
            goto new_entries;
        }
#endif
        /* Sort the buffer data and write it to the index file. */
        lseek(fd, sizeof(struct tagcache_header), SEEK_SET);
        /**
         * We need to truncate the index file now. There can be junk left
         * at the end of file (however, we _should_ always follow the
         * entry_count and don't crash with that).
         */
        ftruncate(fd, lseek(fd, 0, SEEK_CUR));

        i = tempbuf_sort(fd);
        if (i < 0)
            goto error_exit;
        logf("sorted %d tags", i);

#ifdef TC_SEEN_BITMAP
        /* the sort is done: what is left of tempbuf past the strings
         * (and the crc list at its end) holds many index entries */
        ib = idx_bigbuf(&tempbuf[tempbuf_pos],
                        &tempbuf[tempbuf_size - 4 * (tempbufidx + 1)], &depth);
        if (!ib)
        {
            ib = idxbuf;
            depth = IDX_BUF_DEPTH;
        }
#endif
#ifdef TC_BUILD_TIMES
        if (!bt.idx_depth || depth < bt.idx_depth)
            bt.idx_depth = depth;
#endif
        /**
         * Now update all indexes in the master lookup file.
         */
        logf("updating indices...");
        lseek(masterfd, sizeof(struct master_header), SEEK_SET);
        for (i = 0; i < tcmh.tch.entry_count && !USR_CANCEL; i += idxbuf_pos)
        {
            int j;
            int loc = lseek(masterfd, 0, SEEK_CUR);

            idxbuf_pos = MIN(tcmh.tch.entry_count - i, depth);

            if (read_index_entries(masterfd, ib, idxbuf_pos) !=
                (ssize_t)sizeof(struct index_entry) * idxbuf_pos)
            {
                logf("read fail #5");
                error = true;
                goto error_exit ;
            }
            lseek(masterfd, loc, SEEK_SET);

            for (j = 0; j < idxbuf_pos; j++)
            {
                if (ib[j].flag & FLAG_DELETED)
                {
                    /* We can just ignore deleted entries. */
                    // ib[j].tag_seek[index_type] = 0;
                    continue;
                }

                ib[j].tag_seek[index_type] = tempbuf_find_location(
                    ib[j].tag_seek[index_type]/TAGFILE_ENTRY_CHUNK_LENGTH
                    + commit_entry_count);

                if (ib[j].tag_seek[index_type] < 0)
                {
                    logf("update error: %" PRId32 "/%d/%" PRId32,
                         ib[j].flag, i+j, tcmh.tch.entry_count);
                    error = true;
                    goto error_exit;
                }

                do_timed_yield();
            }

            /* Write back the updated index. */
            if (write_index_entries(masterfd, ib, idxbuf_pos) !=
                (ssize_t)sizeof(struct index_entry) * idxbuf_pos)
            {
                logf("write fail");
                error = true;
                goto error_exit;
            }
        }
        logf("done");
    }

    /**
     * Walk through the temporary file containing the new tags.
     */
#ifdef TC_SEEN_BITMAP
new_entries:
#endif
    // build_normal_index(h, tmpfd, masterfd, idx);
    logf("updating new indices...");
    lseek(masterfd, masterfd_pos, SEEK_SET);
    lseek(tmpfd, sizeof(struct tagcache_header), SEEK_SET);
    lseek(fd, 0, SEEK_END);
    for (i = 0; i < h->entry_count && !USR_CANCEL; i += idxbuf_pos)
    {
        int j;

        idxbuf_pos = MIN(h->entry_count - i, depth);
        if (init)
        {
            memset(ib, 0, sizeof(struct index_entry)*idxbuf_pos);
        }
        else
        {
            int loc = lseek(masterfd, 0, SEEK_CUR);

            if (read_index_entries(masterfd, ib, idxbuf_pos) !=
                (ssize_t)sizeof(struct index_entry) * idxbuf_pos)
            {
                logf("read fail #6");
                error = true;
                break ;
            }
            lseek(masterfd, loc, SEEK_SET);
        }

        /* Read entry headers. */
        for (j = 0; j < idxbuf_pos; j++)
        {
            if (!TAGCACHE_IS_SORTED(index_type))
            {
                struct temp_file_entry entry;
                struct tagfile_entry fe;

                if (read(tmpfd, &entry, sizeof(struct temp_file_entry)) !=
                    sizeof(struct temp_file_entry))
                {
                    logf("read fail #7");
                    error = true;
                    break ;
                }

                /* Read data. */
                if (entry.tag_length[index_type] >= build_idx_bufsz)
                {
                    logf("too long entry!");
                    logf("length=%d", entry.tag_length[index_type]);
                    logf("pos=0x%02lx", (unsigned long) lseek(tmpfd, 0, SEEK_CUR));
                    error = true;
                    break ;
                }

                lseek(tmpfd, entry.tag_offset[index_type], SEEK_CUR);
                if (read(tmpfd, build_idx_buf, entry.tag_length[index_type]) !=
                    entry.tag_length[index_type])
                {
                    logf("read fail #8");
                    logf("offset=0x%02" PRIx32, entry.tag_offset[index_type]);
                    logf("length=0x%02x", entry.tag_length[index_type]);
                    error = true;
                    break ;
                }

                /* Write to index file. */
                ib[j].tag_seek[index_type] = lseek(fd, 0, SEEK_CUR);
                fe.tag_length = entry.tag_length[index_type];
                fe.idx_id = tcmh.tch.entry_count + i + j;
                write_tagfile_entry(fd, &fe);
                write(fd, build_idx_buf, fe.tag_length);
                tempbufidx++;

                /* Skip to next. */
                lseek(tmpfd, entry.data_length - entry.tag_offset[index_type] -
                      entry.tag_length[index_type], SEEK_CUR);
            }
            else
            {
                /* Locate the correct entry from the sorted array. */
                ib[j].tag_seek[index_type] = tempbuf_find_location(i + j);
                if (ib[j].tag_seek[index_type] < 0)
                {
                    logf("entry not found (%d)", j);
                    error = true;
                    break ;
                }
            }
        }

        /* Write index. */
        if (write_index_entries(masterfd, ib, idxbuf_pos) !=
            (ssize_t)sizeof(struct index_entry) * idxbuf_pos)
        {
            logf("tagcache: write fail #4");
            error = true;
            break ;
        }

        do_timed_yield();
    }
    logf("done");

    /* Finally write the header. */
    tch.magic = TAGCACHE_MAGIC;
    tch.entry_count = tempbufidx;
    tch.datasize = lseek(fd, 0, SEEK_END) - sizeof(struct tagcache_header);
    lseek(fd, 0, SEEK_SET);
    write_tagcache_header(fd, &tch);

    if (index_type != tag_filename)
        h->datasize += tch.datasize;
    logf("s:%d/%" PRId32 "/%" PRId32, index_type, tch.datasize, h->datasize);
    error_exit:

    close(fd);
    close(masterfd);

    if (error)
        return -2;

    return 1;
}

#ifdef TC_SEEN_BITMAP
/* Whether every index fits in tempbuf, worked out before the database is
 * marked dirty. Past the limit the commit used to fail half way: the
 * database stayed dirty and even the songs already in it could not be
 * browsed. Each build_index() reuses tempbuf from the start, so the
 * largest single index is what must fit. Strings of the unique tags are
 * counted as if none repeat, so this can refuse a commit that would have
 * just fitted, never pass one that cannot. Writes the figures to
 * database_mem.txt for working out the limit on the player. */
static bool commit_fits(const struct tagcache_header *h, int tmpfd)
{
    static long newlen[TAG_COUNT];
    static long needs[TAG_COUNT];
    static long needs_ext[TAG_COUNT];
    struct master_header tcmh;
    struct tagcache_header tch;
    bool ready = tc_stat.ready;   /* the open helpers clear it on a miss */
    long n = h->entry_count + 1;
    long worst = 0;
    int worst_tag = -1;
    int i, t, fd;

    memset(newlen, 0, sizeof(newlen));
    memset(needs, 0, sizeof(needs));
    memset(needs_ext, 0, sizeof(needs_ext));
    memset(tag_ext, 0, sizeof(tag_ext));
#if (CONFIG_PLATFORM & PLATFORM_HOSTED)
    /* simulator test: sort every index on the card */
    fd = open_db_fd("database_ext.txt", O_RDONLY);
    bool force_ext = fd >= 0;
    if (fd >= 0)
        close(fd);
#endif

    long nmaster = 0;
    long card_need = 0;   /* bytes of the biggest index's run files */
    long grow = 0;        /* what the index files grow by */
    fd = open_master_fd(&tcmh, false);
    if (fd >= 0)
    {
        nmaster = tcmh.tch.entry_count;
        n += nmaster;
        close(fd);
    }

    lseek(tmpfd, sizeof(struct tagcache_header), SEEK_SET);
    for (i = 0; i < h->entry_count; i++)
    {
        struct temp_file_entry entry;

        if (read(tmpfd, &entry, sizeof(entry)) != sizeof(entry))
            return false;   /* damaged: leave the database as it is */
        for (t = 0; t < TAG_COUNT; t++)
        {
            if (!TAGCACHE_IS_SORTED(t))
                continue;
            /* string + crc; a repeat of a unique tag takes an id list
             * node in tempbuf_sort() instead */
            long cost = entry.tag_length[t] + 4;
            if (TAGCACHE_IS_UNIQUE(t) &&
                cost < (long)sizeof(struct tempbuf_id_list))
                cost = sizeof(struct tempbuf_id_list);
            newlen[t] += cost;
        }
        for (t = 0; t < TAG_COUNT; t++)
        {
            if (!TAGCACHE_IS_NUMERIC(t))
                grow += entry.tag_length[t] + sizeof(struct tagfile_entry)
                      + TAGFILE_ENTRY_CHUNK_LENGTH;
        }
        lseek(tmpfd, entry.data_length, SEEK_CUR);
        do_timed_yield();
    }

    for (t = 0; t < TAG_COUNT; t++)
    {
        long datasize = 0, kfile = 0, need, strings;

        /* only the sorted indexes use tempbuf (see build_index()) */
        if (!TAGCACHE_IS_SORTED(t))
            continue;
        fd = open_tag_fd(&tch, t, false);
        if (fd >= 0)
        {
            datasize = tch.datasize;
            kfile = tch.entry_count;
            close(fd);
        }

        /* as laid out in build_index() */
        need = 8 + n * (long)sizeof(struct tempbuf_searchidx)
             + (1 + n + datasize / TAGFILE_ENTRY_CHUNK_LENGTH)
               * (long)sizeof(void **);
        strings = TAGFILE_ENTRY_AVG_LENGTH * n;
        /* old entries: tag + 8 byte header, more than tag + crc; plus
         * one alignment of the id list nodes */
        if (datasize + newlen[t] + (long)sizeof(struct tempbuf_id_list)
            > strings)
            strings = datasize + newlen[t]
                    + (long)sizeof(struct tempbuf_id_list);
        need += strings;
        needs[t] = need;

        /* sorted on the card (build_index_ext()): the seek arrays, a few
         * strings, and no more than EXT_RUN_MAX/2 runs to merge */
        long nold = TAGCACHE_IS_UNIQUE(t) ? kfile : nmaster;
        long nref = nold + h->entry_count;
        long front = TAGCACHE_IS_UNIQUE(t)
                   ? (long)ALIGN_UP(kfile * sizeof(int32_t), sizeof(long)) : 0;
        long back = nref * (long)sizeof(int32_t) + TAGCACHE_BUFSZ
                  + 2 * ((long)sizeof(long) + (long)sizeof(struct ext_rec)
                         + TAGCACHE_BUFSZ);
        long ext = front + MAX((long)EXT_WORK_MIN, back);
        long fillsz = (long)tempbuf_size - front;
        long recs = datasize + newlen[t] + nref * (long)(sizeof(void *)
                  + sizeof(struct ext_rec) + sizeof(long));
        /* a run can end a record short of full: leave a margin */
        if (fillsz < EXT_WORK_MIN
            || recs / (fillsz - (long)(sizeof(struct ext_rec) + TAGCACHE_BUFSZ
                                        + sizeof(void *) + sizeof(long)))
               >= EXT_RUN_MAX / 2 - 2)
            ext = LONG_MAX;
        needs_ext[t] = ext;

        tag_ext[t] = need > (long)tempbuf_size;
        if (recs > card_need)
            card_need = recs;
#if (CONFIG_PLATFORM & PLATFORM_HOSTED)
        if (force_ext)
            tag_ext[t] = true;
#endif
        if (tag_ext[t])
            need = ext;
        if (need > worst)
        {
            worst = need;
            worst_tag = t;
        }
    }
    tc_stat.ready = ready;

    bool ext_any = false;
    for (t = 0; t < TAG_COUNT; t++)
        ext_any |= tag_ext[t];
    (void)ext_any;
#if !(CONFIG_PLATFORM & PLATFORM_HOSTED) && !defined(PLUGIN)
    /* the runs and one merge output: twice an index's records. Short of
     * room the sort would fail half way, with the database dirty. */
    if (ext_any)
    {
        sector_t free_kib = 0;
        long cluster = volume_get_cluster_size(IF_MV(0));
        long room = 2 * card_need + grow
                  + h->entry_count * (long)sizeof(struct index_entry)
                  + (EXT_RUN_MAX / 2 + 2) * cluster;
        volume_size(IF_MV(0,) NULL, &free_kib);
        if ((long)free_kib < room / 1024 + 256)
            worst = LONG_MAX;
    }
#endif

    fd = open_db_fd(TAGCACHE_FILE_COMMITMEM, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd >= 0)
    {
        char buf[64];
        int len = snprintf(buf, sizeof(buf),
                           "entries %ld\nneed %ld (tag %d)\nhave %ld\n",
                           n - 1, worst, worst_tag, (long)tempbuf_size);
        write(fd, buf, len);
        for (t = 0; t < TAG_COUNT; t++)
        {
            if (needs[t] == 0)
                continue;
            len = snprintf(buf, sizeof(buf), "tag %d %s: %ld card %ld%s\n",
                           t, tags_str[t], needs[t], needs_ext[t],
                           tag_ext[t] ? " *" : "");
            write(fd, buf, len);
        }
        close(fd);
    }

    logf("commit needs %ld of %ld (tag %d)", worst, (long)tempbuf_size,
         worst_tag);
    return worst <= (long)tempbuf_size;
}
#endif /* TC_SEEN_BITMAP */

static bool commit(void)
{
    struct tagcache_header tch;
    struct master_header   tcmh;
    int i, len, rc;
    int tmpfd;
    int masterfd;
#ifdef HAVE_DIRCACHE
    bool dircache_buffer_stolen = false;
#endif
#ifdef TAGCACHE_LOWMEM
    bool lowmem_tempbuf = false;
#endif
#ifdef HAVE_TC_RAMCACHE
    bool ramcache_buffer_stolen = false;
#endif
    logf("committing tagcache");

    while (write_lock)
        sleep(1);

#if !defined(PLUGIN)
    int fd = open_db_fd(TAGCACHE_FILE_NOCOMMIT, O_RDONLY);
    if (fd >= 0)
    {
        logf("canceling commit");
        tc_stat.commit_delayed = true;
        close(fd);
        tmpfd = -1;
    }
    else
#endif /*!defined(PLUGIN)*/
    {
        tmpfd = open_db_fd(TAGCACHE_FILE_TEMP, O_RDONLY);
    }
    if (tmpfd < 0)
    {
        logf("nothing to commit");
        return true;
    }


    /* Load the header. */
    len = sizeof(struct tagcache_header);
    rc = read(tmpfd, &tch, len);

    if (tch.magic != TAGCACHE_MAGIC || rc != len)
    {
        logf("incorrect tmpheader");
        close(tmpfd);
        remove_db_file(TAGCACHE_FILE_TEMP);
        return false;
    }

    if (tch.entry_count == 0)
        logf("nothing to commit");
#ifdef TAGCACHE_LOWMEM
    /* An update that found nothing new: keep the database as it is. The
     * commit rewrote every file (the "Committing" progress at each update
     * and after USB) for no change. A rebuild has removed the old files, so
     * one is still committed then. */
    if (tch.entry_count == 0 && check_all_headers())
    {
        close(tmpfd);
        remove_db_file(TAGCACHE_FILE_TEMP);
        tc_stat.ready = true;
        return true;
    }
#endif

    /* Fully initialize existing headers (if any) before going further. */
    tc_stat.ready = check_all_headers();

#ifdef HAVE_EEPROM_SETTINGS
    remove_db_file(TAGCACHE_STATEFILE);
#endif

    /* At first be sure to unload the ramcache! */
#ifdef HAVE_TC_RAMCACHE
    tc_stat.ramcache = false;
#endif

    /* Beyond here, jump to commit_error to undo locks and restore dircache */
    rc = false;
    read_lock++;

    /* Try to steal every buffer we can :) */
#ifdef HAVE_DIRCACHE
    if (tempbuf_size == 0)
    {
        /* Suspend dircache to free its allocation. */
        dircache_free_buffer();
        dircache_buffer_stolen = true;

        allocate_tempbuf();
    }
#endif /* HAVE_DIRCACHE */
#ifdef TAGCACHE_LOWMEM
    /* No dircache to steal from: borrow free buflib for the commit
     * (tagcache_build_now() stops playback first). */
    if (tempbuf_size == 0)
    {
        allocate_tempbuf();
        lowmem_tempbuf = true;
    }
#endif

#ifdef HAVE_TC_RAMCACHE
    if (tempbuf_size == 0 && tc_stat.ramcache_allocated > 0)
    {
        tcrc_buffer_lock();
        tempbuf = (char *)(tcramcache.hdr + 1);
        tempbuf_size = tc_stat.ramcache_allocated - sizeof(struct ramcache_header) - 128;
        tempbuf_size &= ~0x03;
        ramcache_buffer_stolen = true;
    }
#endif /* HAVE_TC_RAMCACHE */

#if defined(PLUGIN)
    if (tempbuf_size == 0)
    {
        tempbuf = rb->plugin_get_audio_buffer(&tempbuf_size);
        tempbuf_size &= ~0x03;
    }
#endif /*defined(PLUGIN)*/

    /* And finally fail if there are no buffers available. */
    if (tempbuf_size == 0)
    {
        logf("delaying commit until next boot");
        tc_stat.commit_delayed = true;
        close(tmpfd);
        goto commit_error;
    }

    logf("commit %" PRId32 " entries...", tch.entry_count);
#ifdef TC_BUILD_TIMES
    bt.new_entries = tch.entry_count;
#endif

#ifdef TC_SEEN_BITMAP
    /* Too big: leave the database as it was (still browsable, without the
     * new songs) instead of failing with it marked dirty. */
    tempbuf_overflow = false;
    if (!commit_fits(&tch, tmpfd))
    {
        close(tmpfd);
        remove_db_file(TAGCACHE_FILE_TEMP);
        commit_failed = true;
        commit_no_memory = true;
        no_memory_notice = true;
        goto commit_error;
    }
#endif

#ifdef TC_SEEN_BITMAP
    for (i = 0; i < TAG_COUNT; i++)
    {
        if (!tag_ext[i])
            continue;
        /* runs a power cut left behind */
        for (int r = 0; r < EXT_RUN_MAX; r++)
            ext_remove_run(r);
        break;
    }
#endif

    /* Mark DB dirty so it will stay disabled if commit fails. */
    current_tcmh.dirty = true;
    update_master_header();

    /* Now create the index files. */
    tc_stat.commit_step = 0;
    tch.datasize = 0;
    tc_stat.commit_delayed = false;

    for (i = 0; i < TAG_COUNT && !USR_CANCEL; i++)
    {
        int ret;

        if (TAGCACHE_IS_NUMERIC(i))
            continue;

        tc_stat.commit_step++;
#ifdef TC_BUILD_TIMES
        long tag_start = current_tick;
#endif
#ifdef TC_SEEN_BITMAP
        /* called from here, not from build_index(): both keep an index
         * buffer on the small tagcache thread stack */
        if (tag_ext[i])
            ret = build_index_ext(i, &tch, tmpfd);
        else
#endif
        ret = build_index(i, &tch, tmpfd);
#ifdef TC_BUILD_TIMES
        bt.tag_ticks[i] = MAX(1, current_tick - tag_start);
        if (tag_ext[i])
            bt.tag_card |= 1UL << i;
#endif
        if (ret <= 0)
        {
#ifdef TC_SEEN_BITMAP
            if (tag_ext[i])
            {
                for (int r = 0; r < EXT_RUN_MAX; r++)
                    ext_remove_run(r);   /* whatever an error path left */
            }
#endif
            close(tmpfd);
            logf("tagcache failed init");
#ifdef TC_SEEN_BITMAP
            /* A reboot frees no memory here: "reboot to apply" came back at
             * every boot. Drop the waiting file too, or each boot retries
             * and each update is skipped behind it. The database stays
             * marked dirty (some tag files may be rewritten already). */
            remove_db_file(TAGCACHE_FILE_TEMP);
            commit_failed = true;
            commit_no_memory = (ret == 0 || tempbuf_overflow);
            no_memory_notice = commit_no_memory;
#else
            if (ret == 0)
                tc_stat.commit_delayed = true;
#endif

            tc_stat.commit_step = 0;
            goto commit_error;
        }
        do_timed_yield();
    }

    if (!build_numeric_indices(&tch, tmpfd))
    {
        logf("Failure to commit numeric indices");
        close(tmpfd);
        tc_stat.commit_step = 0;
        goto commit_error;
    }

    close(tmpfd);

    tc_stat.commit_step = 0;

    if (!USR_CANCEL)
    {
        /* Update the master index headers. */
        if ( (masterfd = open_master_fd(&tcmh, true)) < 0)
            goto commit_error;

        remove_db_file(TAGCACHE_FILE_TEMP);

        tcmh.tch.entry_count += tch.entry_count;
        tcmh.tch.datasize = sizeof(struct master_header)
            + sizeof(struct index_entry) * tcmh.tch.entry_count
            + tch.datasize;
        tcmh.dirty = false;
        tcmh.commitid++;

        lseek(masterfd, 0, SEEK_SET);
        write_master_header(masterfd, &tcmh);
        close(masterfd);

        logf("tagcache committed");
#ifdef TC_BUILD_TIMES
        bt.committed = true;
#endif
#ifdef TC_SEEN_BITMAP
        no_memory_notice = false;   /* an older refusal no longer holds */
#endif
        tagcache_commit_finalize();

#if defined(HAVE_TC_RAMCACHE)
        if (ramcache_buffer_stolen)
        {
            tempbuf = NULL;
            tempbuf_size = 0;
            ramcache_buffer_stolen = false;
            tcrc_buffer_unlock();
        }

        /* Reload tagcache only if we committed new entries */
        if (tc_stat.ramcache_allocated > 0 && tch.entry_count > 0)
            tagcache_start_scan();
#endif /* HAVE_TC_RAMCACHE */

        rc = true;
    } /*!USR_CANCEL*/

commit_error:
#ifdef HAVE_TC_RAMCACHE
    if (ramcache_buffer_stolen)
    {
        tempbuf = NULL;
        tempbuf_size = 0;
        tcrc_buffer_unlock();
    }
#endif /* HAVE_TC_RAMCACHE */

    read_lock--;

#ifdef HAVE_DIRCACHE
    /* Resume the dircache, if we stole the buffer. */
    if (dircache_buffer_stolen)
    {
        free_tempbuf();
        dircache_resume();
    }
#endif /* HAVE_DIRCACHE */
#ifdef TAGCACHE_LOWMEM
    if (lowmem_tempbuf)
        free_tempbuf();
#endif

    return rc;
}

void tagcache_commit_finalize(void)
{
    tc_stat.ready = check_all_headers();
    tc_stat.readyvalid = true;
}

#if !defined(PLUGIN)
#ifndef __PCTOOL__

static bool modify_numeric_entry(int masterfd, int idx_id, int tag, long data)
{
    struct index_entry idx;

    if (!tc_stat.ready)
        return false;

    if (!TAGCACHE_IS_NUMERIC(tag))
        return false;

    if (!get_index(masterfd, idx_id, &idx, false))
        return false;

    idx.tag_seek[tag] = data;
    idx.flag |= FLAG_DIRTYNUM;

    return write_index(masterfd, idx_id, &idx);
}

#if 0
bool tagcache_modify_numeric_entry(struct tagcache_search *tcs,
                                   int tag, long data)
{
    struct master_header myhdr;

    if (tcs->masterfd < 0)
    {
        if ( (tcs->masterfd = open_master_fd(&myhdr, true)) < 0)
            return false;
    }

    return modify_numeric_entry(tcs->masterfd, tcs->idx_id, tag, data);
}
#endif

static bool command_queue_is_full(void)
{
    int next;

    next = command_queue_widx + 1;
    if (next >= TAGCACHE_COMMAND_QUEUE_LENGTH)
        next = 0;

    return (next == command_queue_ridx);
}

static void command_queue_sync_callback(void)
{
    struct master_header myhdr;
    int masterfd;

    mutex_lock(&command_queue_mutex);

    if ( (masterfd = open_master_fd(&myhdr, true)) < 0)
#ifdef TAGCACHE_LOWMEM
        goto discard;   /* don't return with the mutex held */
#else
        return;
#endif

    while (command_queue_ridx != command_queue_widx)
    {
        struct tagcache_command_entry *ce = &command_queue[command_queue_ridx];

        switch (ce->command)
        {
            case CMD_UPDATE_MASTER_HEADER:
            {
                close(masterfd);
                update_master_header();

                /* Re-open the masterfd. */
                if ( (masterfd = open_master_fd(&myhdr, true)) < 0)
#ifdef TAGCACHE_LOWMEM
                    goto discard;
#else
                    return;
#endif

                break;
            }
            case CMD_UPDATE_NUMERIC:
            {
                modify_numeric_entry(masterfd, ce->idx_id, ce->tag, ce->data);
                break;
            }
        }

        if (++command_queue_ridx >= TAGCACHE_COMMAND_QUEUE_LENGTH)
            command_queue_ridx = 0;
    }

    close(masterfd);

#ifdef TAGCACHE_LOWMEM
    if (0)
    {
discard:    /* database gone or unreadable: drop the queued updates */
        command_queue_ridx = command_queue_widx;
    }
#endif
    tc_stat.queue_length = 0;
    mutex_unlock(&command_queue_mutex);
}

static void run_command_queue(bool force)
{
    if (COMMAND_QUEUE_IS_EMPTY)
        return;

    if (force || command_queue_is_full())
        command_queue_sync_callback();
    else
        register_storage_idle_func(command_queue_sync_callback);
}

static void queue_command(int cmd, long idx_id, int tag, long data)
{
    while (1)
    {
        int next;

        mutex_lock(&command_queue_mutex);
        next = command_queue_widx + 1;
        if (next >= TAGCACHE_COMMAND_QUEUE_LENGTH)
            next = 0;

        /* Make sure queue is not full. */
        if (next != command_queue_ridx)
        {
            struct tagcache_command_entry *ce = &command_queue[command_queue_widx];

            ce->command = cmd;
            ce->idx_id = idx_id;
            ce->tag = tag;
            ce->data = data;

            command_queue_widx = next;

            tc_stat.queue_length++;

            mutex_unlock(&command_queue_mutex);
            break;
        }

        /* Queue is full, try again later... */
        mutex_unlock(&command_queue_mutex);
        sleep(1);
    }
}

long tagcache_increase_serial(void)
{
    long old;

    if (!tc_stat.ready)
        return -2;

    while (read_lock)
        sleep(1);

    old = current_tcmh.serial++;
    queue_command(CMD_UPDATE_MASTER_HEADER, 0, 0, 0);

    return old;
}

void tagcache_update_numeric(int idx_id, int tag, long data)
{
    queue_command(CMD_UPDATE_NUMERIC, idx_id, tag, data);
}

#ifdef TAGCACHE_LOWMEM
/* Runtime statistics without a RAM cache: finding a track in the disk
 * database scans the filename index on the card, too long and too deep for
 * the audio thread that sends PLAYBACK_EVENT_TRACK_FINISH. The event only
 * records the finished track here; the tagcache thread looks it up, reads
 * its counters and writes them back. One track at a time: another one
 * finishing meanwhile (rare: each must have played 15 s) is not counted. */
static struct
{
    char path[MAX_PATH];
    long played_ms;
    volatile bool pending;
} runtime_stats;

void tagcache_record_runtime_stats(const char *path, long played_ms)
{
    if (runtime_stats.pending || !tc_stat.ready)
        return;
    strmemccpy(runtime_stats.path, path, sizeof runtime_stats.path);
    runtime_stats.played_ms = played_ms;
    runtime_stats.pending = true;
    queue_post(&tagcache_queue, Q_RUNTIME_STATS, 0);
}

/* On the tagcache thread (the playback threads keep running: the card
 * driver yields while it waits) */
static void update_runtime_stats(void)
{
    struct index_entry idx;
    int idx_id = find_index(runtime_stats.path);
    long played_ms = runtime_stats.played_ms;
    runtime_stats.pending = false;

    if (idx_id < 0 || !get_index(-1, idx_id, &idx, false))
        return;

    long lastplayed = tagcache_increase_serial();
    if (lastplayed < 0)
        return;

    tagcache_update_numeric(idx_id, tag_playcount,
                            idx.tag_seek[tag_playcount] + 1);
    tagcache_update_numeric(idx_id, tag_playtime,
                            idx.tag_seek[tag_playtime] + played_ms);
    tagcache_update_numeric(idx_id, tag_lastplayed, lastplayed);
    run_command_queue(true);
}
#endif /* TAGCACHE_LOWMEM */
#endif /* !__PCTOOL__ */

static bool write_tag(int fd, const char *tagstr, const char *datastr)
{
    char buf[512];
    const int bufsz = sizeof(buf);
    int i;

    snprintf(buf, bufsz, "%s=\"", tagstr);

    for (i = strlen(buf); i < (long)sizeof(buf)-4; i++)
    {
        if (*datastr == '\0')
            break;

        if (*datastr == '"' || *datastr == '\\')
            buf[i++] = '\\';

        else if (*datastr == '\n')
        {
            buf[i++] = '\\';
            buf[i] = 'n';
            continue;
        }

        buf[i] = *(datastr++);
    }

    str_setlen(buf, bufsz - 1);
    strmemccpy(&buf[i], "\" ", (bufsz - i - 1));

    write(fd, buf, i + 2);

    return true;
}

#ifndef __PCTOOL__

static bool read_tag(char *dest, long size,
                     const char *src, const char *tagstr)
{
    int pos;
    char current_tag[32];

    while (*src != '\0')
    {
        /* Skip all whitespace */
        while (*src == ' ')
            src++;

        if (*src == '\0')
            break;

        pos = 0;
        /* Read in tag name */
        while (*src != '=' && *src != ' ')
        {
            current_tag[pos] = *src;
            src++;
            pos++;

            if (*src == '\0' || pos >= (int) sizeof(current_tag))
                return false;
        }

        str_setlen(current_tag, pos);

        /* Read in tag data */

        /* Find the start. */
        while (*src != '"' && *src != '\0')
            src++;

        if (*src == '\0' || *(++src) == '\0')
            return false;

        /* Read the data. */
        for (pos = 0; pos < size; pos++)
        {
            if (*src == '\0')
                break;

            if (*src == '\\')
            {
                src++;
                if (*src == 'n')
                    dest[pos] = '\n';
                else
                    dest[pos] = *src;

                src++;
                continue;
            }

            if (*src == '\0')
                break;

            if (*src == '"')
            {
                src++;
                break;
            }

            dest[pos] = *(src++);
        }

        str_setlen(dest, pos);

        if (!strcasecmp(tagstr, current_tag))
            return true;
    }

    return false;
}

static int parse_changelog_line(int line_n, char *buf, void *parameters)
{
    struct index_entry idx;
    char tag_data[TAGCACHE_BUFSZ];
    int idx_id;
    long masterfd = (long)(intptr_t)parameters;
    const int import_tags[] = { tag_playcount, tag_rating, tag_playtime,
                                tag_lastplayed, tag_commitid, tag_lastelapsed,
                                tag_lastoffset };
    int i;
    (void)line_n;

    if (*buf == '#')
        return 0;

    /* logf("%d/%s", line_n, buf); */
    if (!read_tag(tag_data, sizeof tag_data, buf, "filename"))
    {
        logf("%d/filename missing", line_n);
        logf("-> %s", buf);
        return 0;
    }

    idx_id = find_index(tag_data);
    if (idx_id < 0)
    {
        logf("%d/entry not found", line_n);
        return 0;
    }

    if (!get_index(masterfd, idx_id, &idx, false))
    {
        logf("%d/failed to retrieve index entry", line_n);
        return 0;
    }

    /* Stop if tag has already been modified. */
    if (idx.flag & FLAG_DIRTYNUM)
        return 0;

    logf("%d/import: %s", line_n, tag_data);

    idx.flag |= FLAG_DIRTYNUM;
    for (i = 0; i < (long)(sizeof(import_tags)/sizeof(import_tags[0])); i++)
    {
        int data;

        if (!read_tag(tag_data, sizeof tag_data, buf,
                      tagcache_tag_to_str(import_tags[i])))
        {
            continue;
        }

        data = atoi(tag_data);
        if (data < 0)
            continue;

        idx.tag_seek[import_tags[i]] = data;

        if (import_tags[i] == tag_lastplayed && data >= current_tcmh.serial)
            current_tcmh.serial = data + 1;
        else if (import_tags[i] == tag_commitid && data >= current_tcmh.commitid)
            current_tcmh.commitid = data + 1;
    }

    return write_index(masterfd, idx_id, &idx) ? 0 : -5;
}

bool tagcache_import_changelog(void)
{
    struct master_header myhdr;
    struct tagcache_header tch;
    int clfd;
    long masterfd;
    char buf[2048];
    const int bufsz = sizeof(buf);

    if (!tc_stat.ready)
        return false;

    while (read_lock)
        sleep(1);

    clfd = open_db_fd(TAGCACHE_FILE_CHANGELOG, O_RDONLY);
    if (clfd < 0)
    {
        logf("failure to open changelog");
        return false;
    }

    if ( (masterfd = open_master_fd(&myhdr, true)) < 0)
    {
        close(clfd);
        return false;
    }

    write_lock++;

    filenametag_fd = open_tag_fd(&tch, tag_filename, false);
    find_last_pos = -1;
#ifdef TC_FNAME_FILTER
    fname_filter_free();
#endif

    fast_readline(clfd, buf, bufsz, (void *)(intptr_t)masterfd,
                  parse_changelog_line);

    close(clfd);
    close(masterfd);

    if (filenametag_fd >= 0)
    {
        close(filenametag_fd);
        filenametag_fd = -1;
    }
#ifdef TC_FNAME_FILTER
    fname_filter_free();
#endif

    write_lock--;

    update_master_header();

    return true;
}

#endif /* !__PCTOOL__ */

bool tagcache_create_changelog(struct tagcache_search *tcs)
{
    struct master_header myhdr;
    struct index_entry idx;
    char buf[TAGCACHE_BUFSZ];
    const int bufsz = sizeof(buf);
    char temp[32];
    int clfd;
    int i, j;

    if (!tc_stat.ready)
        return false;

    if (!tagcache_search(tcs, tag_filename))
        return false;

    /* Initialize the changelog */
    clfd = open_db_fd(TAGCACHE_FILE_CHANGELOG, O_WRONLY | O_CREAT | O_TRUNC);
    if (clfd < 0)
    {
        logf("failure to open changelog");
        tagcache_search_finish(tcs);
        return false;
    }

    if (tcs->masterfd < 0)
    {
        if ( (tcs->masterfd = open_master_fd(&myhdr, false)) < 0)
        {
            close(clfd);
            tagcache_search_finish(tcs);
            return false;
        }
    }
    else
    {
        lseek(tcs->masterfd, 0, SEEK_SET);
        read_master_header(tcs->masterfd, &myhdr);
    }

    write(clfd, "## Changelog version 1\n", 23);

    for (i = 0; i < myhdr.tch.entry_count; i++)
    {
        if (read_index_entries(tcs->masterfd, &idx, 1) != sizeof(struct index_entry))
        {
            logf("read error #9");
            tagcache_search_finish(tcs);
            close(clfd);
            return false;
        }

        /* Skip until the entry found has been modified. */
        if (! (idx.flag & FLAG_DIRTYNUM) )
            continue;

        /* Skip deleted entries too. */
        if (idx.flag & FLAG_DELETED)
            continue;

        /* Now retrieve all tags. */
        for (j = 0; j < TAG_COUNT; j++)
        {
            if (TAGCACHE_IS_NUMERIC(j))
            {
                itoa_buf(temp, sizeof temp, (int)idx.tag_seek[j]);
                write_tag(clfd, tagcache_tag_to_str(j), temp);
                continue;
            }

            tcs->type = j;
            tagcache_retrieve(tcs, i, tcs->type, buf, bufsz);
            write_tag(clfd, tagcache_tag_to_str(j), buf);
        }

        write(clfd, "\n", 1);
        do_timed_yield();
    }

    close(clfd);

    tagcache_search_finish(tcs);

    return true;
}

static bool delete_entry(long idx_id)
{
    int fd = -1;
    int masterfd = -1;
    int tag, i;
    struct index_entry idx, myidx;
    struct master_header myhdr;
    int in_use[TAG_COUNT];

    logf("delete_entry(): %ld", idx_id);

#ifdef HAVE_TC_RAMCACHE
    /* At first mark the entry removed from ram cache. */
    if (tc_stat.ramcache)
        tcramcache.hdr->indices[idx_id].flag |= FLAG_DELETED;
#endif

    if ( (masterfd = open_master_fd(&myhdr, true) ) < 0)
        return false;

    lseek(masterfd, idx_id * sizeof(struct index_entry), SEEK_CUR);
    if (read_index_entries(masterfd, &myidx, 1) != sizeof(struct index_entry))
    {
        logf("delete_entry(): read error");
        goto cleanup;
    }

    if (myidx.flag & FLAG_DELETED)
    {
        logf("delete_entry(): already deleted!");
        goto cleanup;
    }

    myidx.flag |= FLAG_DELETED;
    lseek(masterfd, -(off_t)sizeof(struct index_entry), SEEK_CUR);
    if (write_index_entries(masterfd, &myidx, 1) != sizeof(struct index_entry))
    {
        logf("delete_entry(): write_error #1");
        goto cleanup;
    }

    /* Now check which tags are no longer in use (if any) */
    for (tag = 0; tag < TAG_COUNT; tag++)
        in_use[tag] = 0;

    lseek(masterfd, sizeof(struct master_header), SEEK_SET);
    for (i = 0; i < myhdr.tch.entry_count; i++)
    {
        struct index_entry *idxp;

#ifdef HAVE_TC_RAMCACHE
        /* Use RAM DB if available for greater speed */
        if (tc_stat.ramcache)
            idxp = &tcramcache.hdr->indices[i];
        else
#endif
        {
            if (read_index_entries(masterfd, &idx, 1) != sizeof(struct index_entry))
            {
                logf("delete_entry(): read error #2");
                goto cleanup;
            }
            idxp = &idx;
        }

        if (idxp->flag & FLAG_DELETED)
            continue;

        for (tag = 0; tag < TAG_COUNT; tag++)
        {
            if (TAGCACHE_IS_NUMERIC(tag))
                continue;

            if (idxp->tag_seek[tag] == myidx.tag_seek[tag])
                in_use[tag]++;
        }
    }

    /* Now delete all tags no longer in use. */
    for (tag = 0; tag < TAG_COUNT; tag++)
    {
        struct tagcache_header tch;
        int oldseek = myidx.tag_seek[tag];

        if (TAGCACHE_IS_NUMERIC(tag))
            continue;

        /**
         * Replace tag seek with a hash value of the field string data.
         * That way runtime statistics of moved or altered files can be
         * resurrected.
         */
#ifdef HAVE_TC_RAMCACHE
        if (tc_stat.ramcache && tag != tag_filename)
        {
            struct tagfile_entry *tfe;
            int32_t *seek = &tcramcache.hdr->indices[idx_id].tag_seek[tag];

            /* crc_32 is assumed not to yield (why would it...?) */
            tfe = (struct tagfile_entry *)&tcramcache.hdr->tags[tag][*seek];
            *seek = crc_32(tfe->tag_data, strlen(tfe->tag_data), 0xffffffff);
            myidx.tag_seek[tag] = *seek;
        }
        else
#endif /* HAVE_TC_RAMCACHE */
        {
            struct tagfile_entry tfe;

            /* Open the index file, which contains the tag names. */
            if ((fd = open_tag_fd(&tch, tag, true)) < 0)
                goto cleanup;

            /* Skip the header block */
            lseek(fd, myidx.tag_seek[tag], SEEK_SET);

            switch (read_tagfile_entry_and_tag(fd, &tfe,
                                               build_idx_buf, build_idx_bufsz))
            {
                case e_SUCCESS_LEN_ZERO:
                    logf("deleted_entry(): SUCCESS");
                    /* FALL THROUGH */
                case e_SUCCESS:
                     break;
                case e_ENTRY_SIZEMISMATCH:
                    logf("delete_entry(): read error #3");
                    goto cleanup;
                case e_TAG_TOOLONG:
                    logf("too long tag #4");
                    goto cleanup;
                case e_TAG_SIZEMISMATCH:
                    logf("delete_entry(): read error #3");
                    goto cleanup;
            }

            myidx.tag_seek[tag] = crc_32(build_idx_buf,
                                         strlen(build_idx_buf), 0xffffffff);
        }

        if (in_use[tag])
        {
            logf("in use: %d/%d", tag, in_use[tag]);
            if (fd >= 0)
            {
                close(fd);
                fd = -1;
            }
            continue;
        }

#ifdef HAVE_TC_RAMCACHE
        /* Delete from ram. */
        if (tc_stat.ramcache && tag != tag_filename)
        {
            struct tagfile_entry *tagentry =
                    (struct tagfile_entry *)&tcramcache.hdr->tags[tag][oldseek];
            str_setlen(tagentry->tag_data, 0);
        }
#endif /* HAVE_TC_RAMCACHE */

        /* Open the index file, which contains the tag names. */
        if (fd < 0)
        {
            if ((fd = open_tag_fd(&tch, tag, true)) < 0)
                goto cleanup;
        }

        /* Skip the header block */
        lseek(fd, oldseek + sizeof(struct tagfile_entry), SEEK_SET);

        /* Debug, print 10 first characters of the tag
        read(fd, buf, 10);
        buf[10]='\0';
        logf("TAG:%s", buf);
        lseek(fd, -10, SEEK_CUR);
        */

        /* Write first data byte in tag as \0 */
        write(fd, "", 1);

        /* Now tag data has been removed */
        close(fd);
        fd = -1;
    }

    /* Write index entry back into master index. */
    lseek(masterfd, sizeof(struct master_header) +
          (idx_id * sizeof(struct index_entry)), SEEK_SET);
    if (write_index_entries(masterfd, &myidx, 1) != sizeof(struct index_entry))
    {
        logf("delete_entry(): write_error #2");
        goto cleanup;
    }

    close(masterfd);

    return true;

    cleanup:
    if (fd >= 0)
        close(fd);
    if (masterfd >= 0)
        close(masterfd);

    return false;
}

/**
 * Returns true if there is an event waiting in the queue
 * that requires the current operation to be aborted.
 */
static bool check_event_queue(void)
{
#if !defined(__PCTOOL__) && defined(TAGCACHE_LOWMEM)
    /* Anywhere in the queue, not just at its head: the storage driver's
     * SYS_USB_LUN_LOCKED broadcast can sit in front of SYS_USB_CONNECTED,
     * and the boot-time whole-card scan then runs on while USB waits for
     * our ack. */
    static const long stop_events[][2] = {
        { Q_STOP_SCAN, Q_STOP_SCAN },
        { SYS_POWEROFF, SYS_POWEROFF },
        { SYS_REBOOT, SYS_REBOOT },
        { SYS_USB_CONNECTED, SYS_USB_CONNECTED },
    };
    return queue_peek_ex(&tagcache_queue, NULL, ARRAYLEN(stop_events) - 1,
                         stop_events);
#else
#ifndef __PCTOOL__
    struct queue_event ev;

    if(!queue_peek(&tagcache_queue, &ev))
        return false;

    switch (ev.id)
    {
        case Q_STOP_SCAN:
        case SYS_POWEROFF:
        case SYS_REBOOT:
        case SYS_USB_CONNECTED:
            return true;
    }
#endif /* __PCTOOL__ */

    return false;
#endif /* TAGCACHE_LOWMEM */
}

#ifdef HAVE_TC_RAMCACHE

static void fix_ramcache(void* old_addr, void* new_addr)
{
    ptrdiff_t offpos = new_addr - old_addr;
    for (int i = 0; i < TAG_COUNT; i++)
        tcramcache.hdr->tags[i] += offpos;
}

static int move_cb(int handle, void* current, void* new)
{
    (void)handle;
    fix_ramcache(current, new);
    tcramcache.hdr = new;
    return BUFLIB_CB_OK;
}

static struct buflib_callbacks ops = {
    .move_callback = move_cb,
    .shrink_callback = NULL,
};

static bool allocate_tagcache(void)
{
    tc_stat.ramcache_allocated = 0;
    tcramcache.handle = 0;
    tcramcache.hdr = NULL;

    /* Load the header. */
    struct master_header tcmh;
    int fd = open_master_fd(&tcmh, false);
    if (fd < 0)
        return false;

    close(fd);

    /**
     * Now calculate the required cache size plus
     * some extra space for alignment fixes.
     */
    size_t alloc_size = tcmh.tch.datasize + 256 + TAGCACHE_RESERVE +
        sizeof(struct ramcache_header) + TAG_COUNT*sizeof(void *);
#ifdef HAVE_DIRCACHE
    alloc_size += tcmh.tch.entry_count*sizeof(struct dircache_fileref);
#endif

    int handle = core_alloc_ex(alloc_size, &ops);
    if (handle <= 0)
        return false;

    tcramcache.handle = handle;
    tcramcache.hdr = core_get_data(handle);
    tc_stat.ramcache_allocated = alloc_size;

    memset(tcramcache.hdr, 0, sizeof(struct ramcache_header));
    memcpy(&current_tcmh, &tcmh, sizeof current_tcmh);
    logf("tagcache: %d bytes allocated.", tc_stat.ramcache_allocated);

    return true;
}

#ifdef HAVE_EEPROM_SETTINGS
static bool tagcache_dumpload(void)
{
    struct statefile_header shdr;
    int fd, rc, handle;

    tcramcache.handle = 0;
    tcramcache.hdr = NULL;

    fd = open_db_fd(TAGCACHE_STATEFILE, O_RDONLY);
    if (fd < 0)
    {
        logf("no tagcache statedump");
        return false;
    }

    /* Check the statefile memory placement */
    rc = read(fd, &shdr, sizeof(struct statefile_header));
    if (rc != sizeof(struct statefile_header)
        || shdr.magic != TAGCACHE_STATEFILE_MAGIC
        || shdr.mh.tch.magic != TAGCACHE_MAGIC)
    {
        logf("incorrect statefile");
        close(fd);
        return false;
    }

    /* Lets allocate real memory and load it */
    handle = core_alloc_ex(shdr.tc_stat.ramcache_allocated, &ops);
    if (handle <= 0)
    {
        logf("alloc failure");
        return false;
    }

    tcramcache.handle = handle;
    tcrc_buffer_lock();
    tcramcache.hdr = core_get_data(handle);
    rc = read(fd, tcramcache.hdr, shdr.tc_stat.ramcache_allocated);
    tcrc_buffer_unlock();

    close(fd);

    if (rc != shdr.tc_stat.ramcache_allocated)
    {
        logf("read failure!");
        core_free(handle);
        return false;
    }

    tc_stat = shdr.tc_stat;

    /* Now fix the pointers */
    fix_ramcache(shdr.hdr, tcramcache.hdr);

    /* Load the tagcache master header (should match the actual DB file header). */
    memcpy(&current_tcmh, &shdr.mh, sizeof current_tcmh);

    return true;
}

static bool tagcache_dumpsave(void)
{
    struct statefile_header shdr;
    int fd;

    if (!tc_stat.ramcache)
        return false;

    fd = open_db_fd(TAGCACHE_STATEFILE, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
    {
        logf("failed to create a statedump");
        return false;
    }

    /* Create the header */
    shdr.magic = TAGCACHE_STATEFILE_MAGIC;
    shdr.hdr = tcramcache.hdr;
    memcpy(&shdr.mh, &current_tcmh, sizeof current_tcmh);
    memcpy(&shdr.tc_stat, &tc_stat, sizeof tc_stat);
    write(fd, &shdr, sizeof shdr);

    /* And dump the data too */
    tcrc_buffer_lock();
    write(fd, tcramcache.hdr, tc_stat.ramcache_allocated);
    tcrc_buffer_unlock();
    close(fd);

    return true;
}
#endif /* HAVE_EEPROM_SETTINGS */

static bool load_tagcache(void)
{
    /* DEBUG: After tagcache commit and dircache rebuild, hdr-sturcture
     * may become corrupt. */

    bool ok = false;
    ssize_t bytesleft = tc_stat.ramcache_allocated - sizeof(struct ramcache_header);
    int fd;

#ifdef HAVE_DIRCACHE
    /* Wait for any in-progress dircache build to complete */
    dircache_wait();
#endif /* HAVE_DIRCACHE */

    logf("loading tagcache to ram...");

    tcrc_buffer_lock(); /* lock for the rest of the scan, simpler to handle */

    fd = open_db_fd(TAGCACHE_FILE_MASTER, O_RDONLY);
    if (fd < 0)
    {
        logf("tagcache open failed");
        goto failure;
    }

    struct master_header tcmh;
    if (read_master_header(fd, &tcmh) != sizeof(struct master_header) ||
        tcmh.tch.magic != TAGCACHE_MAGIC)
    {
        logf("incorrect header");
        goto failure;
    }

    /* Master header copy should already match, this can be redundant to do. */
    current_tcmh = tcmh;

    /* Load the master index table. */
    for (int i = 0; i < tcmh.tch.entry_count; i++)
    {
        bytesleft -= sizeof(struct index_entry);
        if (bytesleft < 0)
        {
            logf("too big tagcache.");
            goto failure;
        }

        int rc = read_index_entries(fd, &tcramcache.hdr->indices[i], 1);
        if (rc != sizeof (struct index_entry))
        {
            logf("read error #10");
            goto failure;
        }
    }

    close(fd);
    fd = -1;

    /* Load the tags right after the index entries */
    char *p = (char *)&tcramcache.hdr->indices[tcmh.tch.entry_count];

    for (int tag = 0; tag < TAG_COUNT; tag++)
    {
        ssize_t rc;

        if (TAGCACHE_IS_NUMERIC(tag))
            continue;

        p = TC_ALIGN_PTR(p, struct tagcache_header, &rc);
        bytesleft -= rc;
        if (bytesleft < (ssize_t)sizeof(struct tagcache_header))
        {
            logf("Too big tagcache #10.5");
            goto failure;
        }

        tcramcache.hdr->tags[tag] = p;

        /* Load the header */
        struct tagcache_header *tch = (struct tagcache_header *)p;
        p += sizeof(struct tagcache_header);
        bytesleft -= sizeof (struct tagcache_header);

        fd = open_tag_fd(tch, tag, false);
        if (rc < 0)
            goto failure;

        /* Load the entries for this tag */
        for (tcramcache.hdr->entry_count[tag] = 0;
             tcramcache.hdr->entry_count[tag] < tch->entry_count;
             tcramcache.hdr->entry_count[tag]++)
        {
            /* Abort if we got a critical event in queue */
            if (do_timed_yield() && check_event_queue())
                goto failure;

            p = TC_ALIGN_PTR(p, struct tagfile_entry, &rc);
            bytesleft -= rc;
            if (bytesleft < (ssize_t)sizeof(struct tagfile_entry))
            {
                logf("Too big tagcache #10.75");
                goto failure;
            }

            struct tagfile_entry *fe = (struct tagfile_entry *)p;
            off_t pos = lseek(fd, 0, SEEK_CUR);

            /* Load the header for the tag itself */
            if (read_tagfile_entry(fd, fe) != sizeof(struct tagfile_entry))
            {
                /* End of lookup table. */
                logf("read error #11");
                goto failure;
            }

            int idx_id = fe->idx_id; /* dircache reference clobbers *fe */
            struct index_entry *idx = &tcramcache.hdr->indices[idx_id];

            if (idx_id != -1 || tag == tag_filename) /* filename NOT optional */
            {
                if (idx_id < 0 || idx_id >= tcmh.tch.entry_count)
                {
                    logf("corrupt tagfile entry:tag=%d:idxid=%d", tag, idx_id);
                    goto failure;
                }

                if (idx->tag_seek[tag] != pos)
                {
                    logf("corrupt data structures!:");
                    logf("  tag_seek[%d]=%" PRId32 ":pos=%ld", tag,
                         idx->tag_seek[tag], (long) pos);
                    goto failure;
                }
            }

            /* We have a special handling for the filename tags; neither the
               paths nor the entry headers are stored; only the tagcache header
               and dircache references are. */
            if (tag == tag_filename)
            {
            #ifdef HAVE_DIRCACHE
                if (idx->flag & FLAG_DIRCACHE)
                {
                    /* This flag must not be used yet. */
                    logf("internal error!");
                    goto failure;
                }

                p += sizeof (struct dircache_fileref);
                bytesleft -= sizeof (struct dircache_fileref);
            #endif /* HAVE_DIRCACHE */

                char filename[TAGCACHE_BUFSZ];
                if (fe->tag_length >= (long)sizeof(filename)-1)
                {
                    read(fd, filename, 10);
                    str_setlen(filename, 10);
                    logf("TAG:%s", filename);
                    logf("too long filename");
                    goto failure;
                }

                if ((idx->flag & FLAG_DELETED)
                    IFN_DIRCACHE( || !global_settings.tagcache_autoupdate ))
                {
                    /* seek over tag data instead of reading */
                    if (lseek(fd, fe->tag_length, SEEK_CUR) < 0)
                    {
                        logf("read error #11.5");
                        goto failure;
                    }

                    continue;
                }

                if (read(fd, filename, fe->tag_length) != fe->tag_length)
                {
                    logf("read error #12");
                    goto failure;
                }
                continue;
            }

            bytesleft -= sizeof(struct tagfile_entry) + fe->tag_length;
            if (bytesleft < 0)
            {
                logf("too big tagcache #2");
                logf("tl: %" PRId32, fe->tag_length);
                logf("bl: %ld", (long) bytesleft);
                goto failure;
            }

            p = fe->tag_data;
            rc = read(fd, p, fe->tag_length);
            p += rc;

            if (rc != fe->tag_length)
            {
                logf("read error #13");
                logf("rc=0x%04x", (unsigned int)rc); // 0x431
                logf("len=0x%04" PRIx32, fe->tag_length); // 0x4000
                logf("pos=0x%04lx", (unsigned long) lseek(fd, 0, SEEK_CUR)); // 0x433
                logf("tag=0x%02x", tag); // 0x00
                goto failure;
            }
        }

    #ifdef HAVE_DIRCACHE
        if (tag == tag_filename)
            p = (char *)&tcrc_dcfrefs[tcmh.tch.entry_count];
    #endif /* HAVE_DIRCACHE */

        close(fd);
    }

    tc_stat.ramcache_used = tc_stat.ramcache_allocated - bytesleft;
    logf("tagcache loaded into ram!");
    logf("utilization: %d%%", 100*tc_stat.ramcache_used / tc_stat.ramcache_allocated);

    ok = true;

failure:
    if (fd >= 0)
        close(fd);

    tcrc_buffer_unlock();
    return ok;
}
#endif /* HAVE_TC_RAMCACHE */

static bool check_file_refs(bool auto_update)
{
    int fd;
    bool ret = true;
    char buf[TAGCACHE_BUFSZ];
    const int bufsz = sizeof(buf);
    struct tagfile_entry tfe;
    struct tagcache_header hdr;

    logf("reverse scan...");

#ifdef HAVE_DIRCACHE
    if (tcramcache.handle > 0)
        tcrc_buffer_lock();
    else
        return false;
    /* Wait for any in-progress dircache build to complete */
    dircache_wait();
#else
    if (!auto_update)
        return false;
#endif

    fd = open_tag_fd(&hdr, tag_filename, false); /* open read only*/

    if (fd < 0)
    {
        logf(TAGCACHE_FILE_INDEX " open fail", tag_filename);
        return false;
    }

    processed_dir_count = 0;

    while (!check_event_queue())
    {
        int res = read_tagfile_entry_and_tag(fd, &tfe, buf, bufsz);
        processed_dir_count++;

        switch (res)
        {
            case e_ENTRY_SIZEMISMATCH:
                logf("size mismatch entry EOF?"); /* likely EOF */
                ret = false;
                goto wend_finished;
            case e_TAG_TOOLONG:
                logf("too long tag");
                ret = false;
                goto wend_finished;
            case e_TAG_SIZEMISMATCH:
                logf("size mismatch tag - read error #14");
                ret = false;
                goto wend_finished;
            case e_SUCCESS:
                break;
            case e_SUCCESS_LEN_ZERO:
                continue;
        }

        int idx_id = tfe.idx_id; /* dircache reference clobbers *tfe */
#ifdef HAVE_DIRCACHE
        struct index_entry *idx = &tcramcache.hdr->indices[idx_id];
        unsigned int searchflag;
        if (!auto_update)
        {
            if(idx->flag & FLAG_DIRCACHE) /* already found */
            {
                continue;
            }
            searchflag = DCS_CACHED_PATH; /* attempt to load cache references */
        }
        else /* If auto updating, check storage too */
        {
            searchflag = DCS_STORAGE_PATH;
        }

        int rc_cache = dircache_search(searchflag | DCS_UPDATE_FILEREF,
                                   &tcrc_dcfrefs[idx_id], buf);

        if (rc_cache > 0)           /* in cache and we have fileref */
        {
            idx->flag |= FLAG_DIRCACHE;
        }
        else if (rc_cache == 0)     /* not in cache but okay */
        {;}
        else if (auto_update && rc_cache == ENOENT)
#else
        if (!file_exists(buf))
#endif /* HAVE_DIRCACHE */
        {
            logf("Entry no longer valid.");
            logf("-> %s / %" PRId32, buf, tfe.tag_length);
            delete_entry(idx_id);
        }

        do_timed_yield();
    }

wend_finished:

#ifdef HAVE_DIRCACHE
    if (tcramcache.handle > 0)
        tcrc_buffer_unlock();
#endif
    close(fd);
    logf("done");

    return ret;
}

static bool check_deleted_files(void)
{
    return check_file_refs(true);
}

#ifdef TC_SEEN_BITMAP
/* After an update scan: remove the entries whose files it did not find.
 * Reads the master index once instead of searching the card for every
 * file. False when the scan did not cover everything (stopped, a folder
 * failed to open, no bitmap): then check the files one by one as before. */
static bool delete_unseen_entries(void)
{
    struct master_header hdr;
    struct index_entry idx;
    const off_t idxsz = sizeof(struct index_entry);
    bool ok = seen_handle > 0 && seen_scan_complete && !seen_incomplete
              && tc_stat.ready;
    int masterfd = ok ? open_master_fd(&hdr, false) : -1;

    if (masterfd < 0)
    {
        seen_free();
        return false;
    }

    /* the commit only appends: old entries keep their numbers */
    unsigned int count = MIN(seen_count, (unsigned int)hdr.tch.entry_count);
    check_total_count = count;
    processed_dir_count = 0;
    build_phase = BUILD_CHECK_DELETED;

    for (unsigned int i = 0; i < count && !check_event_queue(); i++)
    {
        processed_dir_count = i + 1;
        if (read_index_entries(masterfd, &idx, 1) != idxsz)
            break;
        const unsigned char *bits = core_get_data(seen_handle);
        if ((idx.flag & FLAG_DELETED) || (bits[i >> 3] & (1 << (i & 7))))
            continue;

        /* delete_entry() writes the index through its own descriptor */
        close(masterfd);
        logf("Entry no longer valid: %u", i);
        delete_entry(i);
#ifdef TC_BUILD_TIMES
        bt.deleted++;
#endif
        masterfd = open_master_fd(&hdr, false);
        if (masterfd < 0)
            break;
        lseek(masterfd, (i + 1) * idxsz, SEEK_CUR);
        do_timed_yield();
    }

    if (masterfd >= 0)
        close(masterfd);
    seen_free();
    return true;
}
#endif /* TC_SEEN_BITMAP */

/* Note that this function must not be inlined, otherwise the whole point
 * of having the code in a separate function is lost.
 */
static void NO_INLINE check_ignore(const char *dirname,
    int *ignore, int *unignore)
{
    char newpath[MAX_PATH];
    const int bufsz = sizeof(newpath);

    /* check for a database.ignore file */
    snprintf(newpath, bufsz, "%s/database.ignore", dirname);
    *ignore = file_exists(newpath);
    /* check for a database.unignore file */
    snprintf(newpath, bufsz, "%s/database.unignore", dirname);
    *unignore = file_exists(newpath);
}

/* max roots on native. on application more can be added via malloc() */
#define MAX_STATIC_ROOTS 12

static struct search_roots_ll {
    const char *path;
    struct search_roots_ll * next;
} roots_ll[MAX_STATIC_ROOTS];

/* check if the path is already included in the search roots, by the
 * means that the path itself or one of its parents folders is in the list */
static bool search_root_exists(const char *path)
{
    struct search_roots_ll *this;
    for(this = &roots_ll[0]; this; this = this->next)
    {
        size_t root_len = strlen(this->path);
        /* check if the link target is inside of an existing search root
         * don't add if target is inside, we'll scan it later */
        if (!strncmp(this->path, path, root_len))
            return true;
    }
    return false;
}

#ifdef APPLICATION
/*
 * This adds a path to the search roots, possibly during traveling through
 * the filesystem. It only adds if the path is not inside an already existing
 * search root.
 *
 * Returns true if it added the path to the search roots
 *
 * Windows 2000 and greater supports symlinks, but they don't provide
 * realpath() or readlink(), and symlinks are rarely used on them so
 * ignore this for windows for now
 **/
static bool add_search_root(const char *name)
{
    (void)name;
#ifndef WIN32
    struct search_roots_ll *this, *prev = NULL;
    char target[MAX_PATH];
    const int target_bufsz = sizeof(target);
    /* Okay, realpath() is almost completely broken on android
     *
     * It doesn't accept NULL for resolved_name to dynamically allocate
     * the resulting path; and it assumes resolved_name to be PATH_MAX
     * (actually MAXPATHLEN, but it's the same [as of 2.3]) long
     * and blindly writes to the end if it
     *
     * therefore use sufficiently large static storage here
     * Note that PATH_MAX != MAX_PATH
     **/
    static char abs_target[PATH_MAX];
    ssize_t len;

    len = readlink(name, target, target_bufsz-1);
    if (len < 0)
        return false;

    str_setlen(target, len);
    if (realpath(target, abs_target) == NULL)
        return false;

    if (search_root_exists(abs_target))
        return false;

    /* get the end of the list */
    for(this = &roots_ll[0]; this; prev = this, this = this->next);

    if (prev)
    {
        size_t len = strlen(abs_target) + 1; /* count \0 */
        this = malloc(sizeof(struct search_roots_ll) + len );
        if (!this || len > MIN(PATH_MAX, MAX_PATH))
        {
            logf("Error at adding a search root: %s", this ? "path too long":"OOM");
            free(this);
            prev->next = NULL;
            return false;
        }
        this->path = ((char*)this) + sizeof(struct search_roots_ll);
        strcpy((char*)this->path, abs_target); /* ok to cast const away here */
        this->next = NULL;
        prev->next = this;
        logf("Added %s to the search roots\n", abs_target);
        return true;
    }
#endif
    return false;
}

static int free_search_root_single(struct search_roots_ll * start)
{
    if (start < &roots_ll[0] && start >= &roots_ll[MAX_STATIC_ROOTS])
    {
        free(start->next);
        return sizeof(struct search_roots_ll);
    }
    return 0;
}

static int free_search_roots(struct search_roots_ll * start)
{
    int ret = 0;
    if (start->next)
    {
        ret += free_search_root_single(start->next);
    }
    return ret;
}
#else /* native, simulator */
#define add_search_root(a) do {} while(0)
#define free_search_roots(a) do {} while(0)
#endif

static bool check_dir(const char *dirname, int add_files)
{
    int success = false;

#ifdef TC_BUILD_TIMES
    long t0 = current_tick;
#endif
    DIR *dir = opendir(dirname);
#ifdef TC_BUILD_TIMES
    bt.t_dir += current_tick - t0;
#endif
    if (!dir)
    {
        logf("tagcache: opendir(%s) failed", dirname);
#ifdef TC_SEEN_BITMAP
        seen_incomplete = true; /* its files would look removed */
#endif
        return false;
    }

    /* check for a database.ignore and database.unignore */
    int ignore = 0, unignore = 0;
#ifdef TC_BUILD_TIMES
    t0 = current_tick;
#endif
#ifdef TAGCACHE_LOWMEM
    /* Look for them among the folder's names instead of opening each
     * path: without dircache a file that is not there costs a walk from
     * the root and a full read of the folder, twice a folder (2.4 s of a
     * 9 s scan of 960 files on the player, 2026-12-18). Case aside, as
     * the FAT lookup of file_exists(). */
    {
        struct dirent *e;
        while ((e = readdir(dir)) != NULL)
        {
            if (strcasecmp(e->d_name, "database.ignore") == 0)
                ignore = 1;
            else if (strcasecmp(e->d_name, "database.unignore") == 0)
                unignore = 1;
        }
        /* back to the first entry: rewinddir() is not built in
         * (firmware/common/dir.c) and opening it again walks the path
         * once, which costs less than the two lookups it replaces */
        closedir(dir);
        dir = opendir(dirname);
        if (!dir)
        {
#ifdef TC_SEEN_BITMAP
            seen_incomplete = true;
#endif
            return false;
        }
    }
#else
    check_ignore(dirname, &ignore, &unignore);
#endif
#ifdef TC_BUILD_TIMES
    bt.t_dir += current_tick - t0;
    bt.t_ignore += current_tick - t0;
#endif

    /* don't do anything if both ignore and unignore are there */
    if (ignore != unignore)
        add_files = unignore;

#ifdef TAGCACHE_LOWMEM
    /* Without dircache the walk costs ~20 ms an entry: an ignored folder's
     * subfolders are not searched for a database.unignore */
    if (ignore && !unignore)
    {
        closedir(dir);
        return true;
    }
#endif

    /* Recursively scan the dir. */
    while (!check_event_queue())
    {
#ifdef TC_BUILD_TIMES
        t0 = current_tick;
#endif
        struct dirent *entry = readdir(dir);
#ifdef TC_BUILD_TIMES
        bt.t_dir += current_tick - t0;
#endif
        if (entry == NULL)
        {
            success = true;
            break;
        }

        if (is_dotdir_name(entry->d_name))
            continue;
#ifdef TAGCACHE_LOWMEM
        /* Hidden entries hold no music: /.rockbox (~900 files), the Mac's
         * .Spotlight-V100, .fseventsd, .Trashes and ._ files. At ~20 ms an
         * entry they made each update walk over a thousand entries. */
        if (entry->d_name[0] == '.')
            continue;
#endif

#ifdef TC_BUILD_TIMES
        t0 = current_tick;
#endif
        struct dirinfo info = dir_get_info(dir, entry);
#ifdef TC_BUILD_TIMES
        bt.t_dir += current_tick - t0;
#endif
        size_t len = strlen(curpath);
        path_append(&curpath[len-1], PA_SEP_HARD, entry->d_name,
                    sizeof (curpath) - len);

        processed_dir_count++;
        if (info.attribute & ATTR_DIRECTORY)
        {
#ifndef SIMULATOR
            /* don't follow symlinks to dirs, but try to add it as a search root
             * this makes able to avoid looping in recursive symlinks */
            if (info.attribute & ATTR_LINK)
                add_search_root(curpath);
            else
#endif /* SIMULATOR */
                check_dir(curpath, add_files);
        }
        else if (add_files)
        {
            tc_stat.curentry = curpath;

            /* Add a new entry to the temporary db file. */
#ifdef TC_BUILD_TIMES
            t0 = current_tick;
#endif
            add_tagcache(curpath, info.mtime);
#ifdef TC_BUILD_TIMES
            bt.t_add += current_tick - t0;
#endif

            /* Wait until current path for debug screen is read and unset. */
            while (tc_stat.syncscreen && tc_stat.curentry != NULL)
                yield();

            tc_stat.curentry = NULL;
        }

        str_setlen(curpath, len);
    }

#ifdef TC_BUILD_TIMES
    t0 = current_tick;
#endif
    closedir(dir);
#ifdef TC_BUILD_TIMES
    bt.t_dir += current_tick - t0;
#endif

    return success;
}

void tagcache_screensync_event(void)
{
    tc_stat.curentry = NULL;
}

void tagcache_screensync_enable(bool state)
{
    tc_stat.syncscreen = state;
}

#ifndef __PCTOOL__
/* this is called by the database tool to not pull in global_settings */
static
#endif
void do_tagcache_build(const char *path[])
{
    struct tagcache_header header;
    bool ret;

    str_setlen(curpath, 0);
    data_size = 0;
    total_entry_count = 0;
    processed_dir_count = 0;

#ifdef HAVE_DIRCACHE
    dircache_wait();
#endif

    logf("updating tagcache");

    cachefd = open_db_fd(TAGCACHE_FILE_TEMP, O_RDONLY);
    if (cachefd >= 0)
    {
        logf("skipping, cache already waiting for commit");
        close(cachefd);
        return ;
    }

    cachefd = open_db_fd(TAGCACHE_FILE_TEMP, O_RDWR | O_CREAT | O_TRUNC);
    if (cachefd < 0)
    {
        logf("master file open failed: %s", TAGCACHE_FILE_TEMP);
        return ;
    }

    filenametag_fd = open_tag_fd(&header, tag_filename, false);
    find_last_pos = -1;
#ifdef TC_FNAME_FILTER
    fname_filter_free();
#endif
#ifdef TC_SEEN_BITMAP
    if (filenametag_fd >= 0 && tc_stat.ready)
    {
        /* the count on the card: current_tcmh is stale when the files
         * were changed over USB, and every entry past its count would be
         * taken for unseen and deleted (simulator, 2026-12-17) */
        struct master_header mh;
        int mfd = open_master_fd(&mh, false);
        if (mfd >= 0)
        {
            seen_alloc(mh.tch.entry_count);
#ifdef TC_BUILD_TIMES
            scan_masterfd = mfd;    /* kept for add_tagcache() */
#else
            close(mfd);
#endif
        }
        tc_stat.ready = true;
    }
#endif

    cpu_boost(true);

    logf("Scanning files...");
    /* Scan for new files. */
    memset(&header, 0, sizeof(struct tagcache_header));
    write(cachefd, &header, sizeof(struct tagcache_header));

    ret = true;

    roots_ll[0].path = path[0];
    roots_ll[0].next = NULL;

#if defined(HAVE_MULTIVOLUME) && !defined(SIMULATOR) && !defined(__PCTOOL__) && !defined(APPLICATION)
    extern bool ns_volume_is_visible(int volume); /*rb_namespace.c*/
    /* i is for the path vector, j for the roots_ll array */
    int i = 1, j = 1;
    bool added = false;
    char volnamebuf[NUM_VOLUMES][VOL_MAX_LEN + 1];
    /* we can just parse the root directory ('/') and get to any mounted
    * volume but we can also enumerate a volume in the root directory
    * when this occurs it leads to multiple entries since the files can
    * be reached through multiple paths ex, /Foo could also be /SD1/Foo
    * we used to hide the volume that was mapped but then when you switch
    * from the sd to the internal the paths don't map to the right volume
    * instead we will attempt to rewrite the root with any non-hidden volumes
    * failing that just leave the paths alone */
    if (!strcmp(PATH_ROOTSTR, path[0]))
    {
        i = 0;
        j = 0;
    }
    /* path can be skipped , but root_ll entries can't */
    for(; path[i] && j < MAX_STATIC_ROOTS; i++)
    {
        /* check if the link target is inside of an existing search root
         * don't add if target is inside, we'll scan it later */
        if (!added && !strcmp(PATH_ROOTSTR, path[i]))
        {
            for (int v = 0; v < NUM_VOLUMES; v++)
            {
                if (ns_volume_is_visible(v))
                {
                    make_volume_root(v, volnamebuf[v]);
                    roots_ll[j].path = volnamebuf[v];
                    if (j > 0)
                        roots_ll[j-1].next = &roots_ll[j];
                    j++;
                    added = true;
                }
            }
            if(!added)
                j = 1;
            added = true;
            continue;
        }
#else
    /* i is for the path vector, j for the roots_ll array
     * path can be skipped , but root_ll entries can't */
    for(int i = 1, j = 1; path[i] && j < MAX_STATIC_ROOTS; i++)
    {
#endif /*def HAVE_MULTIVOLUME*/
        if (search_root_exists(path[i])) /* skip this path */
            continue;

        roots_ll[j].path = path[i];
        roots_ll[j-1].next = &roots_ll[j];
        j++;
    }

    struct search_roots_ll * this;
    /* check_dir might add new roots */
    for(this = &roots_ll[0]; this; this = this->next)
    {
        logf("Search root %s", this->path);
        strmemccpy(curpath, this->path, sizeof(curpath));

        if (ret)
        {
            if (dir_exists(this->path))
                ret = check_dir(this->path, true);
            else
                logf("Dir not found %s", this->path);
        }
    }
    free_search_roots(&roots_ll[0]);

    /* Write the header. */
    header.magic = TAGCACHE_MAGIC;
    header.datasize = data_size;
    header.entry_count = total_entry_count;
    lseek(cachefd, 0, SEEK_SET);
    write(cachefd, &header, sizeof(struct tagcache_header));
    close(cachefd);

    if (filenametag_fd >= 0)
    {
        close(filenametag_fd);
        filenametag_fd = -1;
    }
#ifdef TC_BUILD_TIMES
    if (scan_masterfd >= 0)
        close(scan_masterfd);
    scan_masterfd = -1;
#endif
#ifdef TC_FNAME_FILTER
    fname_filter_free();    /* before the commit takes the free memory */
#endif

#if !defined(__PCTOOL__) && defined(TAGCACHE_LOWMEM)
    /* Back stopped the scan: commit what it found, as the next boot would.
     * Left uncommitted, the database stays unusable until then (a rebuild
     * has removed the old one), updates skip the waiting file, and the
     * Database menu shows the scan's count as a build in progress. */
    seen_scan_complete = ret && !scan_cancelled;
    if (seen_scan_complete)
        scan_hint_save(processed_dir_count);
    if (scan_cancelled)
        ret = true;
#endif
    if (!ret)
    {
        logf("Aborted.");
        cpu_boost(false);
        return ;
    }

    /* Commit changes to the database. */
#ifdef __PCTOOL__
    allocate_tempbuf();
#endif
#ifdef TC_BUILD_TIMES
    bt.scan_end = current_tick;
    bt.files = processed_dir_count;
#endif
    if (commit())
    {
        logf("tagcache built!");
    }
#ifdef TC_BUILD_TIMES
    bt.commit_end = current_tick;
#endif
#ifdef __PCTOOL__
    free_tempbuf();
#endif

#ifdef HAVE_TC_RAMCACHE
    if (tcramcache.hdr)
    {
        /* Import runtime statistics if we just initialized the db. */
        if (current_tcmh.serial == 0)
            queue_post(&tagcache_queue, Q_IMPORT_CHANGELOG, 0);
    }
#endif

    cpu_boost(false);
}

#ifndef __PCTOOL__
void tagcache_build(void)
{
    char *vect[MAX_STATIC_ROOTS + 1]; /* +1 to ensure NULL sentinel */
    char str[sizeof(global_settings.tagcache_scan_paths)];
    strmemccpy(str, global_settings.tagcache_scan_paths, sizeof(str));

    int res = split_string(str, ':', vect, MAX_STATIC_ROOTS);
    vect[res] = NULL;

    do_tagcache_build((const char**)vect);
}
#endif /* __PCTOOL__ */

#ifdef HAVE_TC_RAMCACHE
static void load_ramcache(void)
{
    if (!tcramcache.hdr)
        return ;

    cpu_boost(true);

    /* At first we should load the cache (if exists). */
    tc_stat.ramcache = load_tagcache();

    if (!tc_stat.ramcache)
    {
        /* If loading failed, it must indicate some problem with the db
         * so disable it entirely to prevent further issues. */
        tc_stat.ready = false;
        tcramcache.hdr = NULL;
        int handle = tcramcache.handle;
        tcramcache.handle = 0;
        core_free(handle);
    }

    cpu_boost(false);
}

void tagcache_unload_ramcache(void)
{
    tc_stat.ramcache = false;
    /* Just to make sure there is no statefile present. */
    // remove_db_file(TAGCACHE_STATEFILE);
}
#endif /* HAVE_TC_RAMCACHE */

#ifndef __PCTOOL__

/*
 * db_file_exists is noinline to minimize stack usage
 */
static bool NO_INLINE db_file_exists(const char* filename)
{
    char buf[MAX_PATH];

    snprintf(buf, sizeof(buf), "%s/%s", tc_stat.db_path, filename);

    return file_exists(buf);
}

static void tagcache_thread(void)
{
    struct queue_event ev;
    bool check_done = false;
    cpu_boost(true);
    /* If the previous cache build/update was interrupted, commit
     * the changes first in foreground. */
    if (db_file_exists(TAGCACHE_FILE_TEMP))
    {
        /* LOWMEM: no prompt. A dialog on this thread competes with the UI
         * thread for button events; one sat for minutes (an empty temp file
         * left by a power cut) without acking SYS_USB_CONNECTED, so USB
         * storage never attached. Committing is the prompt's default. */
#if !(defined(__APPLE__) && (CONFIG_PLATFORM & PLATFORM_SDL)) && !defined(TAGCACHE_LOWMEM)
        static const char *lines[] = {ID2P(LANG_TAGCACHE_BUSY),
                                      ID2P(LANG_TAGCACHE_UPDATE)};
        static const struct text_message message = {lines, 2};

        if (gui_syncyesno_run_w_tmo(HZ * 5, YESNO_YES, str(LANG_TAGCACHE),
                                    &message, NULL, NULL) == YESNO_YES)
#endif
        {
#ifdef TAGCACHE_LOWMEM
            build_phase = BUILD_COMMIT;
#endif
            allocate_tempbuf();
            commit();
            free_tempbuf();
#ifdef TAGCACHE_LOWMEM
            build_phase = BUILD_IDLE;
#endif
        }
    }

#ifdef HAVE_TC_RAMCACHE
#ifdef HAVE_EEPROM_SETTINGS
    if (firmware_settings.initialized && firmware_settings.disk_clean
        && global_settings.tagcache_ram)
    {
        check_done = tagcache_dumpload();
    }

    remove_db_file(TAGCACHE_STATEFILE);
#endif /* HAVE_EEPROM_SETTINGS */

    /* Allocate space for the tagcache if found on disk. */
    if (global_settings.tagcache_ram && !tc_stat.ramcache)
        allocate_tagcache();
#endif /* HAVE_TC_RAMCACHE */

    cpu_boost(false);
    tc_stat.initialized = true;

    /* Don't delay bootup with the header check but do it on background. */
    if (!tc_stat.ready)
    {
        sleep(HZ);
        tagcache_commit_finalize();
    }

    while (1)
    {
        run_command_queue(false);

        queue_wait_w_tmo(&tagcache_queue, &ev, HZ);

        switch (ev.id)
        {
            case Q_IMPORT_CHANGELOG:
                tagcache_import_changelog();
                break;

#ifdef TAGCACHE_LOWMEM
            case Q_RUNTIME_STATS:
                update_runtime_stats();
                break;
#endif

            case Q_REBUILD:
#ifdef TAGCACHE_LOWMEM
                build_begin();
#endif
#ifdef TC_BUILD_TIMES
                bt.rebuild = true;
#endif
                remove_files();
                remove_db_file(TAGCACHE_FILE_TEMP);
                tagcache_build();
#ifdef TAGCACHE_LOWMEM
                build_end();
                builds_done++;
#endif
                break;

            case Q_UPDATE:
#ifdef TAGCACHE_LOWMEM
                build_begin();
#endif
                tagcache_build();
#ifdef HAVE_TC_RAMCACHE
                load_ramcache();
#endif
#ifdef TC_SEEN_BITMAP
                if (!delete_unseen_entries())
                {
                    check_total_count = current_tcmh.tch.entry_count;
                    build_phase = BUILD_CHECK_DELETED;
                    check_deleted_files();
                }
#ifdef TC_BUILD_TIMES
                else
                    bt.check_bitmap = true;
                bt.check_end = current_tick;
#endif
#else
                check_deleted_files();
#endif
#ifdef TAGCACHE_LOWMEM
                build_end();
                builds_done++;
#endif
                break ;

            case Q_START_SCAN:
                check_done = false;
                /* fallthrough */
            case SYS_TIMEOUT:
                if (check_done || !tc_stat.ready)
                    break ;

#ifdef HAVE_TC_RAMCACHE
                if (!tc_stat.ramcache && global_settings.tagcache_ram)
                {
                    load_ramcache();
                    if (global_settings.tagcache_ram == TAGCACHE_RAM_ON)
                        check_file_refs(global_settings.tagcache_autoupdate);
                    if (tc_stat.ramcache && global_settings.tagcache_autoupdate)
                        tagcache_build();
                }
                else
#endif /* HAVE_RC_RAMCACHE */
#ifndef TAGCACHE_LOWMEM     /* tagcache_build_now() at boot instead */
                if (global_settings.tagcache_autoupdate)
#else
                if (false)
#endif
                {
                    tagcache_build();

                    /* This will be very slow unless dircache is enabled
                       or target is flash based, but do it anyway for
                       consistency. */
                    check_deleted_files();
                }

                logf("tagcache check done");

                check_done = true;
                break ;

            case Q_STOP_SCAN:
                break ;

            case SYS_POWEROFF:
            case SYS_REBOOT:
                break ;

            case SYS_USB_CONNECTED:
                logf("USB: TagCache");
                usb_acknowledge(SYS_USB_CONNECTED_ACK, ev.data);
                usb_wait_for_disconnect(&tagcache_queue);
                break ;
        }
    }
}

bool tagcache_prepare_shutdown(void)
{
    if (tagcache_get_commit_step() > 0)
        return false;

    tagcache_stop_scan();
    while (read_lock || write_lock)
        sleep(1);

    return true;
}

void tagcache_shutdown(void)
{
    /* Flush the command queue. */
    run_command_queue(true);

#if defined(HAVE_EEPROM_SETTINGS) && defined(HAVE_TC_RAMCACHE)
    if (tc_stat.ramcache)
        tagcache_dumpsave();
#endif
}

void tagcache_remove_statefile(void)
{
    remove_db_file(TAGCACHE_STATEFILE);
}

static int get_progress(void)
{
    int total_count = -1;

#ifdef HAVE_DIRCACHE
    struct dircache_info dcinfo;
    dircache_get_info(&dcinfo);
    if (dcinfo.status != DIRCACHE_IDLE &&
        ((!tc_stat.ramcache) || current_tcmh.tch.entry_count == 0))
    {
        total_count = dcinfo.entry_count;
    }
    else
#endif /* HAVE_DIRCACHE */
#ifdef HAVE_TC_RAMCACHE
    {
        if (tcramcache.hdr && tc_stat.ramcache)
            total_count = current_tcmh.tch.entry_count;
    }
#endif /* HAVE_TC_RAMCACHE */

    if (total_count < 0)
        return -1;
    else if (total_count == 0)
        return 0;
    else if (processed_dir_count > total_count)
        return 100;
    else
        return processed_dir_count * 100 / total_count;
}

struct tagcache_stat* tagcache_get_stat(void)
{
    tc_stat.total_entries = current_tcmh.tch.entry_count;
    tc_stat.progress = get_progress();
    tc_stat.processed_entries = processed_dir_count;

    return &tc_stat;
}

void tagcache_start_scan(void)
{
    queue_post(&tagcache_queue, Q_START_SCAN, 0);
}

bool tagcache_update(void)
{
    if (!tc_stat.ready)
        return false;

    queue_post(&tagcache_queue, Q_UPDATE, 0);
    return false;
}

bool tagcache_rebuild(void)
{
    queue_post(&tagcache_queue, Q_REBUILD, 0);
    return false;
}

void tagcache_stop_scan(void)
{
    queue_post(&tagcache_queue, Q_STOP_SCAN, 0);
}

#ifdef TAGCACHE_LOWMEM
/* Low memory: build in the foreground. Stop playback and block the UI so
 * the commit can borrow all free RAM and nothing allocates meanwhile.
 * Back stops the scan; what it found is committed (the commit itself runs
 * to the end). */
static volatile bool build_now_busy;

/* An update or rebuild from tagcache_build_now() is running: it may hold
   all free RAM (commit) and stopped playback; the UI waits in its splash. */
bool tagcache_build_now_busy(void)
{
    return build_now_busy;
}

/* The tagcache thread is building, checking or committing. */
bool tagcache_build_active(void)
{
    return build_phase != BUILD_IDLE;
}

/* One frame of the build progress screen: what the thread is doing, how
 * far (the scan against the last complete scan's count) and the time it
 * has taken. The count alone looked stuck on a long build. */
void tagcache_show_build_progress(long start_tick)
{
    char text[128];
    long secs = (current_tick - start_tick) / HZ;
    int count = processed_dir_count; /* tc_stat's copy moves only in tagcache_get_stat() */
    int total = 0;

    if (tc_stat.commit_step > 0)
    {
        count = tc_stat.commit_step;
        total = tagcache_get_max_commit_step();
        snprintf(text, sizeof(text), "%s [%d/%d]", str(LANG_TAGCACHE_INIT),
                 count, total);
    }
    else if (build_phase == BUILD_CHECK_DELETED)
    {
        total = check_total_count;
        snprintf(text, sizeof(text), "%s %d/%d",
                 str(LANG_TAGCACHE_CHECK_DELETED), count, total);
    }
    else if (scan_total_hint > 0)
    {
        total = MAX(scan_total_hint, count);
        snprintf(text, sizeof(text), str(LANG_BUILDING_DATABASE_OF),
                 count, total);
    }
    else
        snprintf(text, sizeof(text), str(LANG_BUILDING_DATABASE), count);

    if (total > 0)
        splash_progress(MIN(count, total), total, "%s\n%ld:%02ld",
                        text, secs / 60, secs % 60);
    else
        splashf(0, "%s\n%ld:%02ld", text, secs / 60, secs % 60);
}

void tagcache_build_now(bool rebuild)
{
    /* at boot the thread may still be checking the database headers */
    for (int i = 0; i < 20 && !tc_stat.readyvalid; i++)
        sleep(HZ/2);
    if (!rebuild && !tc_stat.ready)
        return;     /* nothing to update: like stock "Update Now" */

    build_now_busy = true;
    scan_cancelled = false;
    /* The screen stays on for the whole build, then the user's setting
     * again: it went dark during the commit (user, 2026-12-06). */
    backlight_set_timeout(0);
#if CONFIG_CHARGING
    backlight_set_timeout_plugged(0);
#endif
    backlight_on();
    audio_stop();
    /* the first frames come before the thread starts: not the last
     * build's count (it showed a full bar at the start) */
    processed_dir_count = 0;
    check_total_count = 0;
    scan_hint_load();   /* the thread reads it again; the first frames need it */
    build_phase = BUILD_SCAN;
    unsigned int done = builds_done;
    if (rebuild)
        tagcache_rebuild();
    else
        tagcache_update();

    long start = current_tick;
    while (builds_done == done)
    {
        tagcache_show_build_progress(start);

        int action = get_action(CONTEXT_STD, HZ/2);
        if (action == ACTION_STD_CANCEL && !scan_cancelled)
        {
            scan_cancelled = true;
            tagcache_stop_scan();
        }
        else
            default_event_handler(action);
    }
    backlight_set_timeout(global_settings.backlight_timeout);
#if CONFIG_CHARGING
    backlight_set_timeout_plugged(global_settings.backlight_timeout_plugged);
#endif
    build_now_busy = false;
    /* say so, instead of leaving the Database menu waiting on nothing */
    if (!tagcache_show_no_memory_notice() && !tc_stat.ready)
        splash(HZ*5, ID2P(LANG_TAGCACHE_BUSY));
}

/* Tell, once, that the last commit did not fit in memory. With the old
 * database kept, the new songs are just missing from it: without this
 * nothing would say why. Returns whether anything was shown. */
bool tagcache_show_no_memory_notice(void)
{
    if (!no_memory_notice)
        return false;
    no_memory_notice = false;
    splash(HZ*5, tc_stat.ready ? ID2P(LANG_TAGCACHE_TOO_BIG_KEPT)
                               : ID2P(LANG_TAGCACHE_TOO_BIG));
    return true;
}
#endif /* TAGCACHE_LOWMEM */

#endif /* !__PCTOOL__ */


void tagcache_init(void)
{
    memset(&tc_stat, 0, sizeof(struct tagcache_stat));
    memset(&current_tcmh, 0, sizeof(struct master_header));
    filenametag_fd = -1;
    write_lock = read_lock = 0;

#ifndef __PCTOOL__
    strmemccpy(tc_stat.db_path, global_settings.tagcache_db_path,
               sizeof(tc_stat.db_path));
    mutex_init(&command_queue_mutex);
    queue_init(&tagcache_queue, true);
    create_thread(tagcache_thread, tagcache_stack,
                  sizeof(tagcache_stack), 0, tagcache_thread_name
                  IF_PRIO(, PRIORITY_BACKGROUND)
                  IF_COP(, CPU));
#else
    /* use default DB path */
    strcpy(tc_stat.db_path, ROCKBOX_DIR);
    tc_stat.initialized = true;
    allocate_tempbuf();
    commit();
    free_tempbuf();
    tc_stat.ready = check_all_headers();
#endif
}

#ifdef __PCTOOL__
void tagcache_reverse_scan(void)
{
    logf("Checking for deleted files");
    check_deleted_files();
}
#endif

bool tagcache_is_initialized(void)
{
    return tc_stat.initialized;
}
bool tagcache_is_fully_initialized(void)
{
    return tc_stat.readyvalid;
}
bool tagcache_is_usable(void)
{
    return tc_stat.initialized && tc_stat.ready;
}
#ifdef HAVE_TC_RAMCACHE
bool tagcache_is_in_ram(void)
{
    return tc_stat.ramcache;
}
#endif
int tagcache_get_commit_step(void)
{
    return tc_stat.commit_step;
}
int tagcache_get_max_commit_step(void)
{
    return (int)(SORTED_TAGS_COUNT)+1;
}
#endif /*!defined(PLUGIN)*/
