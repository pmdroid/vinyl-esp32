#include "airplay2/bplist.h"

#include <stdlib.h>
#include <string.h>

/* ---------- node construction ---------- */

static bp_node_t *node_new(bp_type_t t)
{
    bp_node_t *n = calloc(1, sizeof(*n));
    if (n) {
        n->type = t;
    }
    return n;
}

bp_node_t *bp_dict(void)  { return node_new(BP_DICT); }
bp_node_t *bp_array(void) { return node_new(BP_ARRAY); }

bp_node_t *bp_string(const char *s)
{
    bp_node_t *n = node_new(BP_STRING);
    if (n) {
        n->u.string.s = strdup(s);
        if (!n->u.string.s) {
            free(n);
            return NULL;
        }
    }
    return n;
}

bp_node_t *bp_int(uint64_t v)
{
    bp_node_t *n = node_new(BP_INT);
    if (n) {
        n->u.i = v;
    }
    return n;
}

bp_node_t *bp_real(double v)
{
    bp_node_t *n = node_new(BP_REAL);
    if (n) {
        n->u.d = v;
    }
    return n;
}

bp_node_t *bp_bool(bool v)
{
    bp_node_t *n = node_new(BP_BOOL);
    if (n) {
        n->u.b = v;
    }
    return n;
}

bp_node_t *bp_data(const uint8_t *p, size_t len)
{
    bp_node_t *n = node_new(BP_DATA);
    if (n) {
        n->u.data.p = malloc(len ? len : 1);
        if (!n->u.data.p) {
            free(n);
            return NULL;
        }
        memcpy(n->u.data.p, p, len);
        n->u.data.len = len;
    }
    return n;
}

static int grow(bp_node_t ***arr, size_t count, size_t *cap)
{
    if (count < *cap) {
        return 0;
    }
    size_t ncap = *cap ? *cap * 2 : 8;
    bp_node_t **na = realloc(*arr, ncap * sizeof(*na));
    if (!na) {
        return -1;
    }
    *arr = na;
    *cap = ncap;
    return 0;
}

int bp_dict_set(bp_node_t *dict, const char *key, bp_node_t *val)
{
    if (!dict || dict->type != BP_DICT || !val) {
        bp_free(val);
        return -1;
    }
    bp_node_t *k = bp_string(key);
    if (!k ||
        grow(&dict->u.dict.keys, dict->u.dict.count, &dict->u.dict.cap) != 0) {
        bp_free(k);
        bp_free(val);
        return -1;
    }
    /* keys and vals grow in lockstep; cap was just ensured for keys */
    size_t vcap = dict->u.dict.cap;
    bp_node_t **nv = realloc(dict->u.dict.vals, vcap * sizeof(*nv));
    if (!nv) {
        bp_free(k);
        bp_free(val);
        return -1;
    }
    dict->u.dict.vals = nv;
    dict->u.dict.keys[dict->u.dict.count] = k;
    dict->u.dict.vals[dict->u.dict.count] = val;
    dict->u.dict.count++;
    return 0;
}

int bp_array_append(bp_node_t *array, bp_node_t *item)
{
    if (!array || array->type != BP_ARRAY || !item) {
        bp_free(item);
        return -1;
    }
    if (grow(&array->u.array.items, array->u.array.count,
             &array->u.array.cap) != 0) {
        bp_free(item);
        return -1;
    }
    array->u.array.items[array->u.array.count++] = item;
    return 0;
}

void bp_free(bp_node_t *n)
{
    if (!n) {
        return;
    }
    switch (n->type) {
    case BP_DICT:
        for (size_t i = 0; i < n->u.dict.count; i++) {
            bp_free(n->u.dict.keys[i]);
            bp_free(n->u.dict.vals[i]);
        }
        free(n->u.dict.keys);
        free(n->u.dict.vals);
        break;
    case BP_ARRAY:
        for (size_t i = 0; i < n->u.array.count; i++) {
            bp_free(n->u.array.items[i]);
        }
        free(n->u.array.items);
        break;
    case BP_STRING:
        free(n->u.string.s);
        break;
    case BP_DATA:
        free(n->u.data.p);
        break;
    default:
        break;
    }
    free(n);
}

/* ---------- writer ---------- */

typedef struct {
    const bp_node_t **objs;
    size_t count, cap;
    uint8_t *buf;
    size_t len, bufcap;
    size_t *offsets;
} bp_writer_t;

static int w_flatten(bp_writer_t *w, const bp_node_t *n)
{
    if (w->count == w->cap) {
        size_t ncap = w->cap ? w->cap * 2 : 16;
        const bp_node_t **no = realloc(w->objs, ncap * sizeof(*no));
        if (!no) {
            return -1;
        }
        w->objs = no;
        w->cap = ncap;
    }
    w->objs[w->count++] = n;

    if (n->type == BP_DICT) {
        for (size_t i = 0; i < n->u.dict.count; i++) {
            if (w_flatten(w, n->u.dict.keys[i]) != 0) {
                return -1;
            }
        }
        for (size_t i = 0; i < n->u.dict.count; i++) {
            if (w_flatten(w, n->u.dict.vals[i]) != 0) {
                return -1;
            }
        }
    } else if (n->type == BP_ARRAY) {
        for (size_t i = 0; i < n->u.array.count; i++) {
            if (w_flatten(w, n->u.array.items[i]) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static size_t w_index_of(const bp_writer_t *w, const bp_node_t *n)
{
    for (size_t i = 0; i < w->count; i++) {
        if (w->objs[i] == n) {
            return i;
        }
    }
    return 0; /* unreachable: every node was flattened */
}

static int w_put(bp_writer_t *w, const uint8_t *p, size_t len)
{
    if (w->len + len > w->bufcap) {
        size_t ncap = w->bufcap ? w->bufcap : 256;
        while (ncap < w->len + len) {
            ncap *= 2;
        }
        uint8_t *nb = realloc(w->buf, ncap);
        if (!nb) {
            return -1;
        }
        w->buf = nb;
        w->bufcap = ncap;
    }
    memcpy(w->buf + w->len, p, len);
    w->len += len;
    return 0;
}

static int w_put_byte(bp_writer_t *w, uint8_t b)
{
    return w_put(w, &b, 1);
}

static int w_put_be(bp_writer_t *w, uint64_t v, int bytes)
{
    uint8_t tmp[8];
    for (int i = 0; i < bytes; i++) {
        tmp[i] = (uint8_t)(v >> (8 * (bytes - 1 - i)));
    }
    return w_put(w, tmp, bytes);
}

/* marker nibble + length, with extended-length int when len >= 15 */
static int w_marker(bp_writer_t *w, uint8_t high, size_t len)
{
    if (len < 15) {
        return w_put_byte(w, high | (uint8_t)len);
    }
    if (w_put_byte(w, high | 0x0F) != 0) {
        return -1;
    }
    if (len <= 0xFF) {
        return w_put_byte(w, 0x10) || w_put_be(w, len, 1);
    }
    if (len <= 0xFFFF) {
        return w_put_byte(w, 0x11) || w_put_be(w, len, 2);
    }
    return w_put_byte(w, 0x12) || w_put_be(w, len, 4);
}

static int w_object(bp_writer_t *w, size_t idx)
{
    const bp_node_t *n = w->objs[idx];
    w->offsets[idx] = w->len;

    switch (n->type) {
    case BP_BOOL:
        return w_put_byte(w, n->u.b ? 0x09 : 0x08);
    case BP_INT:
        /* always 8-byte: also the only valid encoding for values >= 2^63 */
        return w_put_byte(w, 0x13) || w_put_be(w, n->u.i, 8);
    case BP_REAL: {
        uint64_t bits;
        memcpy(&bits, &n->u.d, 8);
        return w_put_byte(w, 0x23) || w_put_be(w, bits, 8);
    }
    case BP_STRING: {
        size_t l = strlen(n->u.string.s);
        return w_marker(w, 0x50, l) ||
               w_put(w, (const uint8_t *)n->u.string.s, l);
    }
    case BP_DATA:
        return w_marker(w, 0x40, n->u.data.len) ||
               w_put(w, n->u.data.p, n->u.data.len);
    case BP_ARRAY:
        if (w_marker(w, 0xA0, n->u.array.count) != 0) {
            return -1;
        }
        for (size_t i = 0; i < n->u.array.count; i++) {
            if (w_put_byte(w, (uint8_t)w_index_of(w, n->u.array.items[i])) != 0) {
                return -1;
            }
        }
        return 0;
    case BP_DICT:
        if (w_marker(w, 0xD0, n->u.dict.count) != 0) {
            return -1;
        }
        for (size_t i = 0; i < n->u.dict.count; i++) {
            if (w_put_byte(w, (uint8_t)w_index_of(w, n->u.dict.keys[i])) != 0) {
                return -1;
            }
        }
        for (size_t i = 0; i < n->u.dict.count; i++) {
            if (w_put_byte(w, (uint8_t)w_index_of(w, n->u.dict.vals[i])) != 0) {
                return -1;
            }
        }
        return 0;
    }
    return -1;
}

int bp_serialize(const bp_node_t *root, uint8_t **out, size_t *out_len)
{
    bp_writer_t w = { 0 };
    int ret = -1;

    if (w_flatten(&w, root) != 0 || w.count > 255) {
        goto out;
    }
    w.offsets = calloc(w.count, sizeof(*w.offsets));
    if (!w.offsets) {
        goto out;
    }

    if (w_put(&w, (const uint8_t *)"bplist00", 8) != 0) {
        goto out;
    }
    for (size_t i = 0; i < w.count; i++) {
        if (w_object(&w, i) != 0) {
            goto out;
        }
    }

    size_t table_off = w.len;
    int off_size = table_off <= 0xFF ? 1 : (table_off <= 0xFFFF ? 2 : 4);
    for (size_t i = 0; i < w.count; i++) {
        if (w_put_be(&w, w.offsets[i], off_size) != 0) {
            goto out;
        }
    }

    /* trailer: 6 zero bytes, offset int size, object ref size,
     * num objects, top object, offset table start (all BE64) */
    uint8_t trailer[32] = { 0 };
    trailer[6] = (uint8_t)off_size;
    trailer[7] = 1;
    for (int i = 0; i < 8; i++) {
        trailer[8 + i] = (uint8_t)(((uint64_t)w.count) >> (8 * (7 - i)));
        trailer[24 + i] = (uint8_t)(((uint64_t)table_off) >> (8 * (7 - i)));
    }
    if (w_put(&w, trailer, sizeof(trailer)) != 0) {
        goto out;
    }

    *out = w.buf;
    *out_len = w.len;
    w.buf = NULL;
    ret = 0;
out:
    free(w.objs);
    free(w.offsets);
    free(w.buf);
    return ret;
}

/* ---------- parser ---------- */

typedef struct {
    const uint8_t *buf;
    size_t len;
    int off_size;
    int ref_size;
    uint64_t num_objects;
    uint64_t table_off;
    int depth;
} bp_reader_t;

static uint64_t r_be(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

static bp_node_t *r_object(bp_reader_t *r, uint64_t idx);

static int r_offset(bp_reader_t *r, uint64_t idx, size_t *out)
{
    if (idx >= r->num_objects) {
        return -1;
    }
    size_t pos = r->table_off + (size_t)idx * r->off_size;
    if (pos + r->off_size > r->len) {
        return -1;
    }
    *out = (size_t)r_be(r->buf + pos, r->off_size);
    return *out < r->len ? 0 : -1;
}

static bp_node_t *r_object_at(bp_reader_t *r, size_t off);

static int r_marker_len(bp_reader_t *r, size_t *off, uint8_t marker,
                        uint64_t *out_len)
{
    uint64_t l = marker & 0x0F;
    if (l == 0x0F) {
        if (*off >= r->len) {
            return -1;
        }
        uint8_t im = r->buf[(*off)++];
        if ((im & 0xF0) != 0x10) {
            return -1;
        }
        int n = 1 << (im & 0x0F);
        if (n > 8 || *off + n > r->len) {
            return -1;
        }
        l = r_be(r->buf + *off, n);
        *off += n;
    }
    *out_len = l;
    return 0;
}

static bp_node_t *r_object_at(bp_reader_t *r, size_t off)
{
    if (off >= r->len || r->depth > 16) {
        return NULL;
    }
    r->depth++;
    bp_node_t *result = NULL;
    uint8_t marker = r->buf[off++];

    switch (marker & 0xF0) {
    case 0x00:
        if (marker == 0x08) {
            result = bp_bool(false);
        } else if (marker == 0x09) {
            result = bp_bool(true);
        }
        break;
    case 0x10: { /* int, 2^n bytes */
        int n = 1 << (marker & 0x0F);
        if (n <= 8 && off + n <= r->len) {
            result = bp_int(r_be(r->buf + off, n));
        }
        break;
    }
    case 0x20: { /* real */
        int n = 1 << (marker & 0x0F);
        if (n == 8 && off + 8 <= r->len) {
            uint64_t bits = r_be(r->buf + off, 8);
            double d;
            memcpy(&d, &bits, 8);
            result = bp_real(d);
        } else if (n == 4 && off + 4 <= r->len) {
            uint32_t bits = (uint32_t)r_be(r->buf + off, 4);
            float f;
            memcpy(&f, &bits, 4);
            result = bp_real((double)f);
        }
        break;
    }
    case 0x40: { /* data */
        uint64_t l;
        if (r_marker_len(r, &off, marker, &l) == 0 && off + l <= r->len) {
            result = bp_data(r->buf + off, (size_t)l);
        }
        break;
    }
    case 0x50: { /* ascii string */
        uint64_t l;
        if (r_marker_len(r, &off, marker, &l) == 0 && off + l <= r->len) {
            char *s = malloc((size_t)l + 1);
            if (s) {
                memcpy(s, r->buf + off, (size_t)l);
                s[l] = 0;
                result = node_new(BP_STRING);
                if (result) {
                    result->u.string.s = s;
                } else {
                    free(s);
                }
            }
        }
        break;
    }
    case 0x60: { /* utf16 string: decode as latin-1-ish ascii fallback */
        uint64_t l;
        if (r_marker_len(r, &off, marker, &l) == 0 && off + l * 2 <= r->len) {
            char *s = malloc((size_t)l + 1);
            if (s) {
                for (uint64_t i = 0; i < l; i++) {
                    uint16_t cu = (uint16_t)r_be(r->buf + off + i * 2, 2);
                    s[i] = (cu < 0x80) ? (char)cu : '?';
                }
                s[l] = 0;
                result = node_new(BP_STRING);
                if (result) {
                    result->u.string.s = s;
                } else {
                    free(s);
                }
            }
        }
        break;
    }
    case 0xA0: { /* array */
        uint64_t l;
        if (r_marker_len(r, &off, marker, &l) != 0 ||
            off + l * r->ref_size > r->len) {
            break;
        }
        bp_node_t *arr = bp_array();
        if (!arr) {
            break;
        }
        bool ok = true;
        for (uint64_t i = 0; i < l && ok; i++) {
            uint64_t ref = r_be(r->buf + off + i * r->ref_size, r->ref_size);
            bp_node_t *item = r_object(r, ref);
            ok = item && bp_array_append(arr, item) == 0;
        }
        if (ok) {
            result = arr;
        } else {
            bp_free(arr);
        }
        break;
    }
    case 0xD0: { /* dict */
        uint64_t l;
        if (r_marker_len(r, &off, marker, &l) != 0 ||
            off + l * 2 * r->ref_size > r->len) {
            break;
        }
        bp_node_t *dict = bp_dict();
        if (!dict) {
            break;
        }
        bool ok = true;
        for (uint64_t i = 0; i < l && ok; i++) {
            uint64_t kref = r_be(r->buf + off + i * r->ref_size, r->ref_size);
            uint64_t vref = r_be(r->buf + off + (l + i) * r->ref_size,
                                 r->ref_size);
            bp_node_t *k = r_object(r, kref);
            bp_node_t *v = k ? r_object(r, vref) : NULL;
            if (k && v && k->type == BP_STRING &&
                grow(&dict->u.dict.keys, dict->u.dict.count,
                     &dict->u.dict.cap) == 0) {
                bp_node_t **nv = realloc(dict->u.dict.vals,
                                         dict->u.dict.cap * sizeof(*nv));
                if (nv) {
                    dict->u.dict.vals = nv;
                    dict->u.dict.keys[dict->u.dict.count] = k;
                    dict->u.dict.vals[dict->u.dict.count] = v;
                    dict->u.dict.count++;
                    continue;
                }
            }
            bp_free(k);
            bp_free(v);
            ok = false;
        }
        if (ok) {
            result = dict;
        } else {
            bp_free(dict);
        }
        break;
    }
    default:
        break;
    }
    r->depth--;
    return result;
}

static bp_node_t *r_object(bp_reader_t *r, uint64_t idx)
{
    size_t off;
    if (r_offset(r, idx, &off) != 0) {
        return NULL;
    }
    return r_object_at(r, off);
}

bp_node_t *bp_parse(const uint8_t *buf, size_t len)
{
    if (len < 8 + 32 || memcmp(buf, "bplist0", 7) != 0) {
        return NULL;
    }
    const uint8_t *tr = buf + len - 32;
    bp_reader_t r = {
        .buf = buf,
        .len = len - 32,
        .off_size = tr[6],
        .ref_size = tr[7],
        .num_objects = r_be(tr + 8, 8),
        .table_off = r_be(tr + 24, 8),
    };
    uint64_t top = r_be(tr + 16, 8);
    if (r.off_size < 1 || r.off_size > 8 || r.ref_size < 1 || r.ref_size > 8 ||
        r.table_off >= r.len) {
        return NULL;
    }
    return r_object(&r, top);
}

bp_node_t *bp_dict_get(const bp_node_t *dict, const char *key)
{
    if (!dict || dict->type != BP_DICT) {
        return NULL;
    }
    for (size_t i = 0; i < dict->u.dict.count; i++) {
        if (strcmp(dict->u.dict.keys[i]->u.string.s, key) == 0) {
            return dict->u.dict.vals[i];
        }
    }
    return NULL;
}

bool bp_get_int(const bp_node_t *dict, const char *key, int64_t *out)
{
    bp_node_t *n = bp_dict_get(dict, key);
    if (!n || n->type != BP_INT) {
        return false;
    }
    *out = (int64_t)n->u.i;
    return true;
}

bool bp_get_real(const bp_node_t *dict, const char *key, double *out)
{
    bp_node_t *n = bp_dict_get(dict, key);
    if (!n || n->type != BP_REAL) {
        return false;
    }
    *out = n->u.d;
    return true;
}
