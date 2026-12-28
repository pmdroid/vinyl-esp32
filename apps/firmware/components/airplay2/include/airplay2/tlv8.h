#pragma once

#include <stdint.h>
#include <stddef.h>

/* HomeKit pairing TLV8 (type, len<=255, value; long values fragmented). */

#define TLV_METHOD          0x00
#define TLV_IDENTIFIER      0x01
#define TLV_SALT            0x02
#define TLV_PUBLIC_KEY      0x03
#define TLV_PROOF           0x04
#define TLV_ENCRYPTED_DATA  0x05
#define TLV_STATE           0x06
#define TLV_ERROR           0x07
#define TLV_FLAGS           0x13

/* Appends one item to buf (fragmenting values >255 bytes); returns new
 * length, or -1 if cap would be exceeded. */
int tlv8_add(uint8_t *buf, size_t len, size_t cap,
             uint8_t type, const uint8_t *value, size_t value_len);

/* Finds an item, merging consecutive 255-byte fragments of the same type.
 * On success *out points into a caller-provided scratch buffer (merged) or
 * directly into data (single fragment). Returns value length or -1. */
int tlv8_find(const uint8_t *data, size_t len, uint8_t type,
              uint8_t *scratch, size_t scratch_cap, const uint8_t **out);
