#include "output.h"

// Cache quoted names once after the first step, allowing SQLite to recompile
// the query. Small result schemas keep their keys directly in the call frame.
typedef struct {
    char *bytes;
    size_t length;
    char local[64];
} vx_sql_key;

typedef struct {
    int count;
    vx_sql_key *fields;
    vx_sql_key local[8];
} vx_sql_keys;

static void vx_sql_free_keys(vx_sql_keys *keys) {
    for (int i = 0; i < keys->count; i++) {
        vx_sql_key *k = &keys->fields[i];
        if (k->bytes != k->local) free(k->bytes);
    }
    if (keys->fields != keys->local) free(keys->fields);
}

// An ASCII field with no bytes below 32, quote or backslash is valid
// NUL-free UTF-8 and safe to copy between JSON quotes. Compare only full
// vectors and a bounded tail. All other fields use the checked encoder.
static int vx_sql_plain(const char *text, size_t n) {
    const uint8_t *p = (const uint8_t *)text;
    while (n >= 8) {
        // For a short field the first and last eight bytes overlap.
        // Checking both covers every byte without a speculative tail read.
        uint8x16_t bytes = n >= 16 ? vld1q_u8(p)
            : vcombine_u8(vld1_u8(p), vld1_u8(p + n - 8));
        uint8x16_t unsafe = vorrq_u8(vceqq_u8(bytes, vdupq_n_u8('"')),
                                     vceqq_u8(bytes, vdupq_n_u8('\\')));
        uint8x16_t range = vsubq_u8(bytes, vdupq_n_u8(32));
        if (vmaxvq_u8(vorrq_u8(range, unsafe)) > 95) return 0;
        if (n <= 16) return 1;
        p += 16;
        n -= 16;
    }
    while (n--) {
        unsigned c = *p++;
        if (c - 32u > 95 || c == '"' || c == '\\') return 0;
    }
    return 1;
}

static int vx_sql_init_keys(sqlite3_stmt *stmt, vx_sql_keys *keys) {
    int columns = sqlite3_column_count(stmt);
    keys->fields = columns <= 8 ? keys->local : calloc(columns, sizeof(*keys->fields));
    if (!keys->fields) return 0;
    for (int i = 0; i < columns; i++) {
        const char *name = sqlite3_column_name(stmt, i);
        if (!name) return 0;
        size_t n = strlen(name);
        int plain = vx_sql_plain(name, n);
        if (n > (SIZE_MAX - 4) / 6 || (!plain && !vx_utf8(name, n))) return 0;
        vx_sql_key *k = &keys->fields[i];
        size_t capacity = (plain ? n : 6 * n) + 4;
        k->bytes = capacity <= sizeof k->local ? k->local : malloc(capacity);
        if (!k->bytes) return 0;
        keys->count++;
        k->bytes[0] = i ? ',' : '{';
        char *end = k->bytes + 1;
        if (plain) {
            *end++ = '"';
            memcpy(end, name, n);
            end += n;
            *end++ = '"';
        } else {
            end = vx_escape_into(end, name, n, 0);
        }
        *end++ = ':';
        k->length = end - k->bytes;
    }
    return 1;
}

static int vx_sql_text(vx_sql_output *out, const char *text, size_t n) {
    if (!text) return 0;
    if (vx_sql_plain(text, n)) {
        if (!vx_sql_reserve(out, n + 2)) return 0;
        out->data[out->length++] = '"';
        vx_sql_copy(out->data + out->length, text, n);
        out->length += n;
        out->data[out->length++] = '"';
        return 1;
    }
    if (!vx_utf8(text, n)) return 0;
    // SQLite text lengths fit in an int. Write ordinary fields directly
    // when the destination can hold even the worst case of six bytes each.
    if (6 * n + 2 <= out->capacity - out->length) {
        char *end = vx_escape_into(out->data + out->length, text, n, 0);
        out->length = end - out->data;
        return 1;
    }
    // A sixfold reservation may exceed the database limit even if the
    // escaped field fits. Copy only actual payload bytes from bounded chunks.
    // Escaping is bytewise, so a UTF-8 character may safely span two chunks.
    if (!vx_sql_char(out, '"')) return 0;
    while (n) {
        char quoted[6 * 256 + 2];
        size_t count = n < 256 ? n : 256;
        char *end = vx_escape_into(quoted, text, count, 0);
        if (!vx_sql_append(out, quoted + 1, (size_t)(end - quoted) - 2)) return 0;
        text += count;
        n -= count;
    }
    return vx_sql_char(out, '"');
}

static int vx_sql_integer(vx_sql_output *out, int64_t value) {
    char digits[20], *end = digits + sizeof(digits), *p = end;
    // Unsigned subtraction also covers INT64_MIN.
    uint64_t magnitude = value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
    do {
        *--p = '0' + magnitude % 10;
        magnitude /= 10;
    } while (magnitude);
    if (value < 0) *--p = '-';
    return vx_sql_append(out, p, end - p);
}

static int vx_sql_row(sqlite3_stmt *stmt, vx_sql_output *out, vx_sql_keys *keys) {
    if (!keys->fields && !vx_sql_init_keys(stmt, keys)) return 0;
    for (int i = 0; i < keys->count; i++) {
        if (!vx_sql_append(out, keys->fields[i].bytes, keys->fields[i].length)) return 0;
        switch (sqlite3_column_type(stmt, i)) {
            case SQLITE_INTEGER:
                if (!vx_sql_integer(out, sqlite3_column_int64(stmt, i))) return 0;
                break;
            case SQLITE_FLOAT: {
                double d = sqlite3_column_double(stmt, i);
                if (!isfinite(d)) return 0;
                // The longest finite binary64 general-format decimal with
                // 17 significant digits and a signed exponent fits easily.
                char digits[64];
                sqlite3_snprintf(sizeof digits, digits, "%!.17g", d);
                if (!*digits || !vx_sql_append(out, digits, strlen(digits))) return 0;
                break;
            }
            case SQLITE_NULL:
                if (!vx_sql_append(out, "null", 4)) return 0;
                break;
            case SQLITE_TEXT: {
                const char *v = (const char *)sqlite3_column_text(stmt, i);
                if (!vx_sql_text(out, v, sqlite3_column_bytes(stmt, i))) return 0;
                break;
            }
            default: return 0;
        }
    }
    return vx_sql_char(out, '}');
}
