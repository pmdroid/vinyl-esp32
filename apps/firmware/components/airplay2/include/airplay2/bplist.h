#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Minimal Apple binary plist (bplist00) writer/reader covering exactly what
 * the AirPlay 2 RTSP bodies need: dict, array, ascii string, int, real,
 * bool, data. Writer assumes < 256 objects (1-byte refs). */

typedef enum {
    BP_DICT,
    BP_ARRAY,
    BP_STRING,
    BP_INT,
    BP_REAL,
    BP_BOOL,
    BP_DATA,
} bp_type_t;

typedef struct bp_node bp_node_t;

struct bp_node {
    bp_type_t type;
    union {
        struct {
            bp_node_t **keys;   /* BP_STRING nodes */
            bp_node_t **vals;
            size_t count, cap;
        } dict;
        struct {
            bp_node_t **items;
            size_t count, cap;
        } array;
        struct {
            char *s;
        } string;
        uint64_t i;
        double d;
        bool b;
        struct {
            uint8_t *p;
            size_t len;
        } data;
    } u;
};

bp_node_t *bp_dict(void);
bp_node_t *bp_array(void);
bp_node_t *bp_string(const char *s);
bp_node_t *bp_int(uint64_t v);
bp_node_t *bp_real(double v);
bp_node_t *bp_bool(bool v);
bp_node_t *bp_data(const uint8_t *p, size_t len);

/* Both return 0 on success and take ownership of the child node. */
int bp_dict_set(bp_node_t *dict, const char *key, bp_node_t *val);
int bp_array_append(bp_node_t *array, bp_node_t *item);

void bp_free(bp_node_t *n);

/* Serializes to a malloc'd buffer. Returns 0 on success. */
int bp_serialize(const bp_node_t *root, uint8_t **out, size_t *out_len);

/* Parses a bplist00 buffer into a node tree (caller frees with bp_free). */
bp_node_t *bp_parse(const uint8_t *buf, size_t len);

/* Lookup helpers (return NULL / false when missing or wrong type). */
bp_node_t *bp_dict_get(const bp_node_t *dict, const char *key);
bool bp_get_int(const bp_node_t *dict, const char *key, int64_t *out);
bool bp_get_real(const bp_node_t *dict, const char *key, double *out);
