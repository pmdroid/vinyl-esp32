#include "airplay2/tlv8.h"

#include <string.h>

int tlv8_add(uint8_t *buf, size_t len, size_t cap,
             uint8_t type, const uint8_t *value, size_t value_len)
{
    size_t off = 0;
    do {
        size_t chunk = value_len - off;
        if (chunk > 255) {
            chunk = 255;
        }
        if (len + 2 + chunk > cap) {
            return -1;
        }
        buf[len++] = type;
        buf[len++] = (uint8_t)chunk;
        if (chunk > 0) {
            memcpy(buf + len, value + off, chunk);
            len += chunk;
        }
        off += chunk;
    } while (off < value_len);
    return (int)len;
}

int tlv8_find(const uint8_t *data, size_t len, uint8_t type,
              uint8_t *scratch, size_t scratch_cap, const uint8_t **out)
{
    size_t i = 0;
    while (i + 2 <= len) {
        uint8_t t = data[i];
        size_t l = data[i + 1];
        if (i + 2 + l > len) {
            return -1;
        }
        if (t == type) {
            /* Single fragment: point into data directly. */
            if (l < 255) {
                *out = data + i + 2;
                return (int)l;
            }
            /* Fragmented: merge consecutive items of this type. */
            size_t total = 0;
            size_t j = i;
            while (j + 2 <= len && data[j] == type) {
                size_t fl = data[j + 1];
                if (j + 2 + fl > len || total + fl > scratch_cap) {
                    return -1;
                }
                memcpy(scratch + total, data + j + 2, fl);
                total += fl;
                j += 2 + fl;
                if (fl < 255) {
                    break;
                }
            }
            *out = scratch;
            return (int)total;
        }
        i += 2 + l;
    }
    return -1;
}
