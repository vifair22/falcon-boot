/* The pure half of winjump: the driver-mount fallback and the cfg lines.
 * See winjumpcore.h. */

#include "winjumpcore.h"

#include <lib/string.h>

#include <media/extfind.h>

/* The byte reader extfind wants, over a reader that takes whole sectors:
 * aligned requests go straight through, anything else is read whole into
 * the bounce buffer and the asked-for bytes copied out. */
typedef struct {
    wj_sector_read read;
    void          *ctx;
    uint32_t       sector;
    uint8_t       *bounce;
} wj_bytes;

static int bytes_read(void *ctx, uint64_t off, uint64_t len, void *buf)
{
    const wj_bytes *b = ctx;
    uint8_t *out = buf;

    if ((off % b->sector) == 0 && (len % b->sector) == 0) {
        while (len > 0) {
            uint32_t n = len > WJ_BOUNCE ? WJ_BOUNCE : (uint32_t)len;

            if (b->read(b->ctx, off, n, out) != 0)
                return -1;
            off += n;
            out += n;
            len -= n;
        }
        return 0;
    }
    while (len > 0) {
        uint64_t at = off - off % b->sector;
        uint32_t skip = (uint32_t)(off - at);
        uint32_t n = b->sector - skip;

        if (n > len)
            n = (uint32_t)len;
        if (b->read(b->ctx, at, b->sector, b->bounce) != 0)
            return -1;
        memcpy(out, b->bounce + skip, n);
        off += n;
        out += n;
        len -= n;
    }
    return 0;
}

int wj_disk_holds(const extmap_hdr *hdr, wj_sector_read read, void *ctx,
                  wj_scratch *s)
{
    wj_bytes b;

    if (hdr == (const extmap_hdr *)0 || read == (wj_sector_read)0 ||
        s == (wj_scratch *)0 || hdr->block_size == 0 ||
        hdr->block_size > WJ_BOUNCE)
        return WJ_ERR_BAD_ARG;
    b.read = read;
    b.ctx = ctx;
    b.sector = hdr->block_size;
    b.bounce = s->bounce;
    return extmap_find_on_disk(hdr, bytes_read, &b, 0, &s->rec) == EXTMAP_OK
               ? WJ_OK
               : WJ_ERR_NOMATCH;
}

int wj_backing_extents(const extmap_hdr *hdr, const uint8_t *map, size_t map_len,
                       wj_extent *out, uint32_t cap, uint32_t *n)
{
    uint64_t part_base, iso_off = 0;
    uint32_t i;

    if (hdr == (const extmap_hdr *)0 || map == (const uint8_t *)0 ||
        out == (wj_extent *)0 || n == (uint32_t *)0)
        return WJ_ERR_BAD_ARG;
    if (map_len < extmap_size(hdr->n_extents))
        return WJ_ERR_FORMAT;
    if (hdr->n_extents > cap)
        return WJ_ERR_NOSPACE;

    part_base = hdr->part_lba * hdr->block_size;
    for (i = 0; i < hdr->n_extents; i++) {
        extmap_extent e;

        extmap_extent_at(map, i, &e);
        out[i].iso_offset = iso_off;
        out[i].disk_offset = part_base + e.offset;
        out[i].length = e.length;
        iso_off += e.length;
    }
    *n = hdr->n_extents;
    return WJ_OK;
}

int wj_serve(const wj_extent *ext, uint32_t n, uint64_t off, uint32_t len,
             wj_sector_read read, void *ctx, uint8_t *out)
{
    uint32_t done = 0;

    if ((ext == (const wj_extent *)0 && n > 0) || out == (uint8_t *)0 ||
        read == (wj_sector_read)0 || len > UINT64_MAX - off)
        return WJ_ERR_BAD_ARG;
    while (done < len) {
        uint64_t here = off + done;
        uint32_t run = len - done;
        const wj_extent *in = (const wj_extent *)0;
        uint32_t i;

        for (i = 0; i < n && in == (const wj_extent *)0; i++) {
            const wj_extent *e = &ext[i];

            if (here >= e->iso_offset && here - e->iso_offset < e->length)
                in = e;
            else if (e->length > 0 && e->iso_offset > here &&
                     e->iso_offset - here < run)
                run = (uint32_t)(e->iso_offset - here);
        }
        if (in != (const wj_extent *)0) {
            uint64_t at = here - in->iso_offset;

            run = len - done;
            if (in->length - at < run)
                run = (uint32_t)(in->length - at);
            if (read(ctx, in->disk_offset + at, run, out + done) != 0)
                return WJ_ERR_IO;
        } else {
            memset(out + done, 0, run);
        }
        done += run;
    }
    return WJ_OK;
}

int wj_write_fits(uint64_t offset, uint64_t length, uint64_t size,
                  uint32_t in)
{
    return length <= in && offset <= size && length <= size - offset;
}

int wj_backing_fits(uint32_t path_bytes, uint32_t count, uint32_t in)
{
    return (path_bytes & 1u) == 0 && path_bytes <= in && count > 0 &&
           count <= (in - path_bytes) / (uint32_t)sizeof(wj_extent);
}

static int kv_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

int wj_kv_line(char *line, char **key, char **value)
{
    char *eq;
    char *end;
    char *v;

    if (line == NULL || key == NULL || value == NULL)
        return 0;
    while (kv_space(*line))
        line++;
    if (*line == '\0' || *line == '#')
        return 0;
    for (eq = line; *eq != '\0' && *eq != '='; eq++)
        ;
    if (*eq == '\0')
        return 0;
    for (end = eq; end > line && kv_space(end[-1]); end--)
        ;
    if (end == line)
        return 0;
    *end = '\0';
    for (v = eq + 1; kv_space(*v); v++)
        ;
    for (end = v; *end != '\0'; end++)
        ;
    while (end > v && kv_space(end[-1]))
        end--;
    *end = '\0';
    *key = line;
    *value = v;
    return 1;
}
