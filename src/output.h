// Construct the returned Vela string directly. Keep the database's per-value
// length limit and release partial output on every error path.
typedef struct {
    char *data;
    size_t length, capacity, limit;
} vx_sql_output;

static int vx_sql_reserve(vx_sql_output *out, size_t extra) {
    if (extra <= out->capacity - out->length) return 1;
    if (extra > out->limit - out->length) return 0;
    size_t need = out->length + extra;
    // The limit comes from SQLite as a nonnegative int. Doubling a capacity
    // below that limit fits in size_t on the supported 64-bit target.
    size_t capacity = out->capacity ? out->capacity * 2 : 1024;
    if (capacity < need) capacity = need;
    if (capacity > out->limit) capacity = out->limit;
    if (!out->data) {
        out->data = vx_alloc(capacity);
    } else {
        // The unshared Vela string has a 16-byte header and a final NUL.
        char *block = realloc(out->data - 16, capacity + 17);
        if (!block) return 0;
        out->data = block + 16;
    }
    out->capacity = capacity;
    return 1;
}

static int vx_sql_append(vx_sql_output *out, const char *src, size_t n) {
    if (!vx_sql_reserve(out, n)) return 0;
    memcpy(out->data + out->length, src, n);
    out->length += n;
    return 1;
}

static int vx_sql_char(vx_sql_output *out, char c) {
    if (!vx_sql_reserve(out, 1)) return 0;
    out->data[out->length++] = c;
    return 1;
}

// Column names and values were individually checked before escaping. All
// punctuation and numeric representations are ASCII. No second UTF-8 pass.
static vx_result vx_sql_finish(vx_sql_output *out) {
    char *s = out->data;
    s[out->length] = 0;
    ((uint64_t *)s)[-1] = out->length;
    out->data = NULL;
    return (vx_result){ s, VX_EMPTY };
}
