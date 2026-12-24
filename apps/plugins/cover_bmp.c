/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Make covers: album art the player can show, made on the player
 *
 * The YP3 build has no JPEG decoder in the core (no memory for it): only
 * BMP album art is shown (firmware/export/config/yp3.h). A plugin runs in
 * the codec buffer, where the JPEG decoder fits. This one walks the card,
 * takes the JPEG cover inside each music file (ID3 APIC, FLAC PICTURE, MP4
 * covr) or a cover/folder/front.jpg beside it, and writes a 114x114 BMP
 * that the album art loader finds (apps/recorder/albumart.c):
 *   - cover.bmp when every track of a folder has the same picture,
 *   - <track>.bmp for each track when the pictures differ.
 * Music files are never changed; tracks that already have a BMP (in the tag,
 * <track>.bmp or the folder's cover.bmp) are left alone, so a second run
 * only does new music.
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
#include "plugin.h"
#include "../recorder/jpeg_load.h"
#include "../recorder/resize.h"   /* format_native: the scaler needs it in plugins */

#define SIDE 114            /* the default theme's (CoverFull128) art box */
#define MAX_WIDE (2 * SIDE) /* a wider picture is fitted, not cropped */
#define MAX_DEPTH 12

/* pluginlib_jpeg_load.c is the core jpeg_load.c built with HAVE_ALBUMART,
 * which reads unsynchronised ID3 pictures and Vorbis base64 pictures with
 * metadata helpers the plugin API does not export. The ID3 one is given
 * here; Vorbis pictures are not looked for (cover_bmp only asks for
 * AA_FLAG_ID3_UNSYNC), so those stubs fail. */
struct ogg_file;
int id3_unsynchronize(char *tag, int len, bool *ff_found)
{
    unsigned char *rp = (unsigned char *)tag, *wp = rp;
    for (int i = 0; i < len; i++)
    {
        unsigned char c = *rp++;
        *wp = c;
        if (*ff_found)
        {
            if (c != 0)
                wp++;
            *ff_found = false;
        }
        else
        {
            if (c == 0xff)
                *ff_found = true;
            wp++;
        }
    }
    return wp - (unsigned char *)tag;
}
size_t base64_decode(const char *in, size_t in_len, unsigned char *out)
{
    (void)in; (void)in_len; (void)out;
    return 0;
}
int get_ogg_format_and_move_to_comments(int fd, unsigned char *buf)
{
    (void)fd; (void)buf;
    return -1;
}
bool ogg_file_init(struct ogg_file *file, int fd, int type, int remaining)
{
    (void)file; (void)fd; (void)type; (void)remaining;
    return false;
}
ssize_t ogg_file_read(struct ogg_file *file, void *buffer, size_t buffer_size)
{
    (void)file; (void)buffer; (void)buffer_size;
    return -1;
}

enum art_kind { ART_NONE, ART_JPEG, ART_PNG, ART_BMP };

struct art
{
    enum art_kind kind;
    off_t pos;          /* picture data in the file */
    unsigned long len;  /* its length in the file (0: to the end) */
    int flags;          /* AA_FLAG_ID3_UNSYNC */
    uint32_t key;       /* tells pictures apart: length and first bytes */
};

static struct
{
    int covers, tracks, had, none, png, failed, folders;
} count;

static char path[MAX_PATH];
static unsigned char *buf;  /* the plugin buffer: decoder and bitmap */
static size_t buf_size;
static bool aborted;
static long last_draw;

/* ---------------------------------------------------------------- UI */

static void draw(const char *folder)
{
    int h;
    rb->lcd_getstringsize("A", NULL, &h);
    rb->lcd_clear_display();
    rb->lcd_putsxy(0, 2, "커버 만들기");
    rb->lcd_putsxyf(0, h * 2, "폴더 %d개 봄", count.folders);
    rb->lcd_putsxyf(0, h * 3, "cover.bmp %d개", count.covers);
    rb->lcd_putsxyf(0, h * 4, "곡별 BMP %d개", count.tracks);
    rb->lcd_putsxyf(0, h * 5, "이미 있음 %d곡", count.had);
    rb->lcd_putsxyf(0, h * 6, "그림 없음 %d곡", count.none + count.png);
    if (count.failed)
        rb->lcd_putsxyf(0, h * 7, "실패 %d개", count.failed);
    if (folder)
        rb->lcd_putsxy(0, LCD_HEIGHT - h * 2, folder);
    if (folder)
        rb->lcd_putsxy(0, LCD_HEIGHT - h, "취소: 멈추기");
    rb->lcd_update();
}

static void progress(void)
{
    if (TIME_AFTER(*rb->current_tick, last_draw + HZ / 4))
    {
        last_draw = *rb->current_tick;
        const char *name = rb->strrchr(path, '/');
        draw(name && name[1] ? name + 1 : path);
    }
    if (rb->action_userabort(TIMEOUT_NOBLOCK))
        aborted = true;
}

/* ------------------------------------------------------- reading files */

static bool read_at(int fd, off_t pos, void *dst, size_t n)
{
    return rb->lseek(fd, pos, SEEK_SET) == pos &&
           rb->read(fd, dst, n) == (ssize_t)n;
}

static uint32_t be32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | p[2] << 8 | p[3];
}

static uint32_t syncsafe(const unsigned char *p)
{
    return (uint32_t)(p[0] & 0x7f) << 21 | (p[1] & 0x7f) << 14 |
           (p[2] & 0x7f) << 7 | (p[3] & 0x7f);
}

static enum art_kind kind_of(const unsigned char *p)
{
    if (p[0] == 0xff && p[1] == 0xd8)
        return ART_JPEG;
    if (p[0] == 0x89 && p[1] == 'P')
        return ART_PNG;
    if (p[0] == 'B' && p[1] == 'M')
        return ART_BMP;
    return ART_NONE;
}

/* Key of the picture at a->pos: its length and a CRC of its first bytes */
static void make_key(int fd, struct art *a, const unsigned char *head, int n)
{
    (void)fd;
    a->key = rb->crc_32(head, n, (uint32_t)a->len);
}

/* An ID3v2 APIC/PIC frame: the picture after the frame's header fields.
 * raw: the frame's first bytes as stored; with unsync, they are decoded
 * here and the raw length of the header fields is counted. */
static bool id3_picture(int fd, off_t frame, uint32_t size, int ver,
                        bool unsync, struct art *a)
{
    unsigned char raw[160], dec[160];
    int nraw = MIN(size, sizeof(raw));
    if (!read_at(fd, frame, raw, nraw))
        return false;
    /* decode, remembering where each decoded byte came from */
    short from[160];
    int n = 0;
    bool ff = false;
    for (int i = 0; i < nraw; i++)
    {
        if (unsync && ff && raw[i] == 0)
        {
            ff = false;
            continue;
        }
        ff = raw[i] == 0xff;
        from[n] = i;
        dec[n++] = raw[i];
    }
    int p = 1;                               /* past the text encoding */
    int enc = dec[0];
    if (ver == 2)
        p += 3;                              /* image format "JPG" */
    else
    {
        while (p < n && dec[p])              /* MIME type */
            p++;
        p++;
    }
    p++;                                     /* picture type */
    if (enc == 1 || enc == 2)                /* UTF-16 description */
    {
        while (p + 1 < n && (dec[p] || dec[p + 1]))
            p += 2;
        p += 2;
    }
    else
    {
        while (p < n && dec[p])
            p++;
        p++;
    }
    if (p + 4 > n)
        return false;
    enum art_kind k = kind_of(dec + p);
    if (k == ART_NONE)
        return false;
    int raw_off = from[p];
    a->kind = k;
    a->pos = frame + raw_off;
    a->len = size - raw_off;
    a->flags = unsync ? AA_FLAG_ID3_UNSYNC : 0;
    make_key(fd, a, dec + p, n - p);
    return true;
}

/* ID3v2 at the start: the first BMP, else the first JPEG, else a PNG */
static void id3_art(int fd, const unsigned char *h, struct art *best)
{
    int ver = h[3];
    if (ver < 2 || ver > 4)
        return;
    bool tag_unsync = (h[5] & 0x80) && ver < 4;
    off_t end = 10 + syncsafe(h + 6);
    off_t pos = 10;
    unsigned char f[10];
    if (h[5] & 0x40 && ver >= 3)             /* extended header */
    {
        if (!read_at(fd, pos, f, 4))
            return;
        pos += ver == 3 ? 4 + be32(f) : syncsafe(f);
    }
    int hl = ver == 2 ? 6 : 10;
    while (pos + hl <= end && !aborted)
    {
        if (!read_at(fd, pos, f, hl) || !f[0])
            return;
        uint32_t size;
        bool unsync = tag_unsync;
        off_t data = pos + hl;
        if (ver == 2)
            size = f[3] << 16 | f[4] << 8 | f[5];
        else if (ver == 3)
            size = be32(f + 4);
        else
        {
            size = syncsafe(f + 4);
            if (f[9] & 0x0c)                 /* compressed or encrypted */
                goto next;
            unsync = f[9] & 0x02;
            if (f[9] & 0x01)                 /* data length indicator */
                data += 4;
        }
        if (size == 0 || data + (off_t)size > end + 4)
            return;
        if ((ver == 2 && !rb->memcmp(f, "PIC", 3)) ||
            (ver > 2 && !rb->memcmp(f, "APIC", 4)))
        {
            struct art a;
            uint32_t len = size - (data - pos - hl);
            if (id3_picture(fd, data, len, ver, unsync, &a))
            {
                if (a.kind == ART_BMP)
                {
                    *best = a;
                    return;
                }
                if (best->kind == ART_NONE ||
                    (best->kind == ART_PNG && a.kind == ART_JPEG))
                    *best = a;
            }
        }
    next:
        pos += hl + size;
    }
}

/* FLAC metadata: PICTURE blocks */
static void flac_art(int fd, struct art *best)
{
    off_t pos = 4;
    unsigned char b[8];
    for (int i = 0; i < 64 && !aborted; i++)
    {
        if (!read_at(fd, pos, b, 4))
            return;
        bool last = b[0] & 0x80;
        uint32_t len = b[1] << 16 | b[2] << 8 | b[3];
        if ((b[0] & 0x7f) == 6)
        {
            off_t p = pos + 8;               /* past header and picture type */
            if (!read_at(fd, p, b, 4))
                return;
            p += 4 + be32(b);                /* MIME */
            if (!read_at(fd, p, b, 4))
                return;
            p += 4 + be32(b) + 16;           /* description, size, colours */
            if (!read_at(fd, p, b, 4))
                return;
            p += 4;
            uint32_t dlen = be32(b);
            unsigned char head[64];
            int n = MIN(dlen, sizeof(head));
            if (n >= 4 && read_at(fd, p, head, n))
            {
                struct art a = { kind_of(head), p, dlen, 0, 0 };
                make_key(fd, &a, head, n);
                if (a.kind == ART_BMP)
                {
                    *best = a;
                    return;
                }
                if (a.kind != ART_NONE && (best->kind == ART_NONE ||
                    (best->kind == ART_PNG && a.kind == ART_JPEG)))
                    *best = a;
            }
        }
        pos += 4 + len;
        if (last)
            return;
    }
}

/* MP4: moov/udta/meta/ilst/covr/data */
static bool mp4_find(int fd, off_t pos, off_t end, const char *name,
                     off_t *start, off_t *stop)
{
    unsigned char b[8];
    while (pos + 8 <= end)
    {
        if (!read_at(fd, pos, b, 8))
            return false;
        uint32_t size = be32(b);
        if (size < 8 || pos + (off_t)size > end)
            return false;
        if (!rb->memcmp(b + 4, name, 4))
        {
            *start = pos + 8;
            *stop = pos + size;
            return true;
        }
        pos += size;
    }
    return false;
}

static void mp4_art(int fd, struct art *best)
{
    static const char *const way[] = { "moov", "udta", "meta", "ilst", "covr", "data" };
    off_t s = 0, e = rb->lseek(fd, 0, SEEK_END);
    for (unsigned i = 0; i < ARRAYLEN(way); i++)
    {
        if (!mp4_find(fd, s, e, way[i], &s, &e))
            return;
        if (i == 2)
            s += 4;                          /* meta: version and flags */
    }
    s += 8;                                  /* data: type and locale */
    unsigned char head[64];
    int n = MIN(e - s, (off_t)sizeof(head));
    if (n < 4 || !read_at(fd, s, head, n))
        return;
    struct art a = { kind_of(head), s, e - s, 0, 0 };
    if (a.kind == ART_NONE)
        return;
    make_key(fd, &a, head, n);
    *best = a;
}

static const char *ext_of(const char *name)
{
    const char *dot = rb->strrchr(name, '.');
    return dot ? dot + 1 : "";
}

static bool is_music(const char *name)
{
    static const char *const exts[] = {
        "mp3", "mp2", "mpa", "flac", "m4a", "m4b", "mp4", "aac", "ogg",
        "oga", "opus", "wma", "wav", "aiff", "aif", "ape", "wv", "mpc",
    };
    const char *e = ext_of(name);
    for (unsigned i = 0; i < ARRAYLEN(exts); i++)
        if (!rb->strcasecmp(e, exts[i]))
            return true;
    return false;
}

/* The picture inside the music file at path */
static void find_art(struct art *a)
{
    rb->memset(a, 0, sizeof(*a));
    int fd = rb->open(path, O_RDONLY);
    if (fd < 0)
        return;
    unsigned char h[10];
    if (read_at(fd, 0, h, 10))
    {
        if (!rb->memcmp(h, "ID3", 3))
            id3_art(fd, h, a);
        else if (!rb->memcmp(h, "fLaC", 4))
            flac_art(fd, a);
        else if (!rb->memcmp(h + 4, "ftyp", 4))
            mp4_art(fd, a);
    }
    rb->close(fd);
}

/* ------------------------------------------------------ making a BMP */

/* Decode the JPEG at a (in the file at src) to fill SIDE x SIDE, and write
 * the middle square to dst as a 24-bit BMP */
static bool make_bmp(const char *src, const struct art *a, const char *dst)
{
    int fd = rb->open(src, O_RDONLY);
    if (fd < 0)
        return false;
    struct bitmap bm;
    int rc = -1;
    int w = SIDE, h = SIDE;
    for (int pass = 0; pass < 2; pass++)
    {
        if (rb->lseek(fd, a->pos, SEEK_SET) != a->pos)
            break;
        rb->memset(&bm, 0, sizeof(bm));
        bm.width = w;
        bm.height = h;
        bm.data = buf;
        rc = clip_jpeg_fd(fd, a->flags, a->len, &bm, buf_size,
                          FORMAT_NATIVE | FORMAT_RESIZE |
                          (pass ? 0 : FORMAT_KEEP_ASPECT), &format_native);
        if (rc <= 0 || pass)
            break;
        /* pass 0 gave the aspect: a square picture is done; for another,
         * decode again so the short side is SIDE and crop the long one */
        if (bm.width >= SIDE - 1 && bm.height >= SIDE - 1)
            break;
        if (bm.width > bm.height)
            w = MIN(MAX_WIDE, (SIDE * bm.width + bm.height / 2) / bm.height);
        else
            h = MIN(MAX_WIDE, (SIDE * bm.height + bm.width / 2) / bm.width);
    }
    rb->close(fd);
    if (rc <= 0)
        return false;

    int ow = MIN(bm.width, SIDE), oh = MIN(bm.height, SIDE);
    int x0 = (bm.width - ow) / 2, y0 = (bm.height - oh) / 2;
    int line = (ow * 3 + 3) & ~3;
    unsigned char hdr[54] = { 'B', 'M' };
    uint32_t img = line * oh;
    uint32_t v[] = { 54 + img, 0, 54, 40, ow, oh };
    for (int i = 0; i < 6; i++)
        for (int b = 0; b < 4; b++)
            hdr[2 + i * 4 + b] = v[i] >> (8 * b);
    hdr[26] = 1;                             /* planes */
    hdr[28] = 24;                            /* bits per pixel */
    for (int b = 0; b < 4; b++)
        hdr[34 + b] = img >> (8 * b);

    unsigned char row[SIDE * 3 + 4];
    fd = rb->creat(dst, 0666);
    if (fd < 0)
        return false;
    bool ok = rb->write(fd, hdr, sizeof(hdr)) == sizeof(hdr);
    fb_data *px = (fb_data *)bm.data;
    for (int y = oh - 1; ok && y >= 0; y--)
    {
        fb_data *s = px + (y0 + y) * bm.width + x0;
        unsigned char *d = row;
        for (int x = 0; x < ow; x++, s++)
        {
            *d++ = FB_UNPACK_BLUE(*s);
            *d++ = FB_UNPACK_GREEN(*s);
            *d++ = FB_UNPACK_RED(*s);
        }
        while (d < row + line)
            *d++ = 0;
        ok = rb->write(fd, row, line) == line;
    }
    rb->close(fd);
    if (!ok)
        rb->remove(dst);
    return ok;
}

/* <track>.bmp beside the track at path, into out */
static void track_bmp_name(char *out, size_t size)
{
    rb->strlcpy(out, path, size);
    char *dot = rb->strrchr(out, '.');
    char *slash = rb->strrchr(out, '/');
    if (dot && dot > slash)
        *dot = '\0';
    rb->strlcat(out, ".bmp", size);
}

/* --------------------------------------------------------- the walk */

/* path is a folder (no trailing slash) of length n; puts "/name" after it */
static void set_name(int n, const char *name)
{
    path[n] = '\0';
    rb->strlcat(path, "/", sizeof(path));
    rb->strlcat(path, name, sizeof(path));
}

static bool folder_image(const char *name)
{
    static const char *const names[] = { "cover", "folder", "front" };
    const char *e = ext_of(name);
    if (rb->strcasecmp(e, "jpg") && rb->strcasecmp(e, "jpeg"))
        return false;
    for (unsigned i = 0; i < ARRAYLEN(names); i++)
    {
        size_t l = rb->strlen(names[i]);
        if (!rb->strncasecmp(name, names[i], l) && name[l] == '.')
            return true;
    }
    return false;
}

/* Per-folder work is done before going into subfolders, so these need not
 * be on the (small) stack of each level */
static char first[MAX_PATH];    /* the first track with a JPEG */
static char image[MAX_PATH];    /* cover/folder/front.jpg */
static char out[MAX_PATH];
static struct art first_art;

static void do_folder(int n, int depth)
{
    DIR *dir;
    struct dirent *e;
    int need = 0, jpegs = 0, without = 0, pngs = 0, subdirs = 0;
    bool mixed = false, cover = false;

    path[n] = '\0';
    count.folders++;
    progress();
    if (!(dir = rb->opendir(n ? path : "/")))
        return;
    image[0] = '\0';
    while (!aborted && (e = rb->readdir(dir)))
    {
        if (e->d_name[0] == '.')
            continue;
        struct dirinfo info = rb->dir_get_info(dir, e);
        if (info.attribute & ATTR_DIRECTORY)
        {
            subdirs++;
            continue;
        }
        if (!rb->strcasecmp(e->d_name, "cover.bmp"))
        {
            cover = true;
            continue;
        }
        if (folder_image(e->d_name))
        {
            if (!image[0])
            {
                set_name(n, e->d_name);
                rb->strlcpy(image, path, sizeof(image));
            }
            continue;
        }
        if (!is_music(e->d_name))
            continue;
        set_name(n, e->d_name);
        progress();
        track_bmp_name(out, sizeof(out));
        if (rb->file_exists(out))
        {
            count.had++;
            continue;
        }
        struct art a;
        find_art(&a);
        if (a.kind == ART_BMP)
        {
            count.had++;
            continue;
        }
        need++;
        if (a.kind != ART_JPEG)
        {
            without++;
            pngs += a.kind == ART_PNG;
            continue;
        }
        if (!jpegs++)
        {
            first_art = a;
            rb->strlcpy(first, path, sizeof(first));
        }
        else if (a.key != first_art.key)
            mixed = true;
    }
    rb->closedir(dir);

    if (need && !aborted)
    {
        if (mixed)
        {
            /* a picture for each track */
            path[n] = '\0';
            if ((dir = rb->opendir(n ? path : "/")))
            {
                while (!aborted && (e = rb->readdir(dir)))
                {
                    if (e->d_name[0] == '.' || !is_music(e->d_name))
                        continue;
                    struct dirinfo info = rb->dir_get_info(dir, e);
                    if (info.attribute & ATTR_DIRECTORY)
                        continue;
                    set_name(n, e->d_name);
                    progress();
                    track_bmp_name(out, sizeof(out));
                    if (rb->file_exists(out))
                        continue;
                    struct art a;
                    find_art(&a);
                    if (a.kind != ART_JPEG)
                        continue;
                    if (make_bmp(path, &a, out))
                        count.tracks++;
                    else
                        count.failed++;
                }
                rb->closedir(dir);
            }
        }
        /* cover.bmp: the one picture of the folder, or for the tracks
         * without a picture the folder image */
        set_name(n, "cover.bmp");
        rb->strlcpy(out, path, sizeof(out));
        if (cover)
            count.had += mixed ? without : need;
        else if (jpegs && !mixed)
        {
            if (make_bmp(first, &first_art, out))
                count.covers++;
            else
                count.failed++;
        }
        else if (without && image[0] && !aborted)
        {
            struct art a = { ART_JPEG, 0, 0, 0, 0 };
            if (make_bmp(image, &a, out))
                count.covers++;
            else
                count.failed++;
        }
        else
        {
            count.png += pngs;
            count.none += without - pngs;
        }
    }

    /* subfolders, reopening the folder after each (few open dirs) */
    for (int k = 0; k < subdirs && depth < MAX_DEPTH && !aborted; k++)
    {
        path[n] = '\0';
        if (!(dir = rb->opendir(n ? path : "/")))
            return;
        int i = 0;
        bool found = false;
        while ((e = rb->readdir(dir)))
        {
            if (e->d_name[0] == '.')
                continue;
            struct dirinfo info = rb->dir_get_info(dir, e);
            if (!(info.attribute & ATTR_DIRECTORY))
                continue;
            if (i++ == k)
            {
                set_name(n, e->d_name);
                found = true;
                break;
            }
        }
        rb->closedir(dir);
        if (found && rb->strlen(path) < sizeof(path) - 2)
            do_folder(rb->strlen(path), depth + 1);
    }
}

enum plugin_status plugin_start(const void *parameter)
{
    if (!rb->yesno_pop("음악의 커버를 BMP로 만들까요?"))
        return PLUGIN_OK;

    buf = rb->plugin_get_buffer(&buf_size);
    rb->memset(&count, 0, sizeof(count));
    aborted = false;
    last_draw = *rb->current_tick - HZ;

    /* a folder given by the file browser, else the whole card */
    path[0] = '\0';
    if (parameter)
    {
        rb->strlcpy(path, parameter, sizeof(path));
        size_t l = rb->strlen(path);
        while (l && path[l - 1] == '/')
            path[--l] = '\0';
    }
    long start = *rb->current_tick;
#ifdef HAVE_ADJUSTABLE_CPU_FREQ
    rb->cpu_boost(true);
#endif
    do_folder(rb->strlen(path), 0);
#ifdef HAVE_ADJUSTABLE_CPU_FREQ
    rb->cpu_boost(false);
#endif
    long secs = (*rb->current_tick - start) / HZ;

    draw(NULL);
    int h;
    rb->lcd_getstringsize("A", NULL, &h);
    rb->lcd_putsxyf(0, LCD_HEIGHT - h * 2, "%s %ld분 %ld초",
                    aborted ? "멈춤" : "끝", secs / 60, secs % 60);
    rb->lcd_putsxy(0, LCD_HEIGHT - h, "아무 버튼: 나가기");
    rb->lcd_update();
    rb->sleep(HZ / 2);
    rb->button_clear_queue();
    while (rb->button_get(true) & BUTTON_REL)
        ;
    return PLUGIN_OK;
}
