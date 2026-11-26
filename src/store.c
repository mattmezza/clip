#include "store.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static bool sql(Store *store, const char *statement)
{
    return sqlite3_exec(store->db, statement, NULL, NULL, NULL) == SQLITE_OK;
}

static sqlite3_stmt *prepare(Store *store, const char *query)
{
    sqlite3_stmt *stmt = NULL;
    sqlite3_prepare_v2(store->db, query, -1, &stmt, NULL);
    return stmt;
}

static bool evict(Store *store)
{
    sqlite3_stmt *stmt = prepare(store,
        "DELETE FROM clips WHERE id IN ("
        " SELECT id FROM ("
        "  SELECT id, row_number() OVER newest AS rank, sum(size) OVER newest AS bytes"
        "  FROM clips WINDOW newest AS (ORDER BY id DESC ROWS UNBOUNDED PRECEDING)"
        " ) WHERE rank > ?1 OR bytes > ?2)");
    if (!stmt)
        return false;
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)store->max_entries);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)store->max_bytes);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

static bool create_schema(Store *store)
{
    sqlite3_stmt *stmt = prepare(store, "PRAGMA user_version");
    int version = stmt && sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    sqlite3_finalize(stmt);
    if (version == 1)
        return sql(store,
            "CREATE INDEX IF NOT EXISTS formats_summary ON formats(clip_id, position, name, size)");
    if (version != 0)
        return false;
    return sql(store,
        "CREATE TABLE IF NOT EXISTS clips ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT, created_at INTEGER NOT NULL,"
        " source TEXT NOT NULL, preview TEXT NOT NULL, size INTEGER NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS formats ("
        " clip_id INTEGER NOT NULL REFERENCES clips(id) ON DELETE CASCADE,"
        " position INTEGER NOT NULL, name TEXT NOT NULL, wire_type TEXT,"
        " unit INTEGER NOT NULL CHECK(unit IN (8,16,32)),"
        " size INTEGER NOT NULL, payload BLOB NOT NULL,"
        " PRIMARY KEY (clip_id, position), UNIQUE (clip_id, name)"
        ") WITHOUT ROWID;"
        "CREATE INDEX IF NOT EXISTS formats_summary ON formats(clip_id, position, name, size);"
        "PRAGMA user_version=1;");
}

bool store_open(Store *store, const Config *config)
{
    *store = (Store){.max_entries = config->max_entries, .max_bytes = config->max_bytes};
    if (private_parent(config->database) < 0) {
        perror("clip: database directory");
        return false;
    }
    int fd = open(config->database, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) {
        perror("clip: open database");
        return false;
    }
    struct stat st;
    bool is_private = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                      st.st_uid == geteuid() && !(st.st_mode & 0077);
    close(fd);
    if (!is_private) {
        fputs("clip: database must be a private file owned by the current user\n", stderr);
        return false;
    }
    if (sqlite3_open_v2(config->database, &store->db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) != SQLITE_OK)
        return false;
    sqlite3_busy_timeout(store->db, 2000);
    if (!sql(store, "PRAGMA foreign_keys=ON; PRAGMA trusted_schema=OFF; PRAGMA secure_delete=ON;") ||
        !sql(store, "BEGIN IMMEDIATE") || !create_schema(store) ||
        !evict(store) || !sql(store, "COMMIT")) {
        sql(store, "ROLLBACK");
        return false;
    }
    return true;
}

void store_close(Store *store)
{
    sqlite3_close(store->db);
}

static bool insert_formats(Store *store, const Offer *offer, sqlite3_int64 id)
{
    sqlite3_stmt *stmt = prepare(store,
        "INSERT INTO formats(clip_id, position, name, wire_type, unit, size, payload)"
        " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)");
    if (!stmt)
        return false;
    bool ok = true;
    for (size_t i = 0; i < offer->count; i++) {
        const Format *f = &offer->formats[i];
        sqlite3_bind_int64(stmt, 1, id);
        sqlite3_bind_int64(stmt, 2, (sqlite3_int64)i);
        sqlite3_bind_text(stmt, 3, f->name, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, f->wire_type, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 5, (int)f->unit);
        sqlite3_bind_int64(stmt, 6, (sqlite3_int64)f->bytes.len);
        int rc = sqlite3_bind_blob64(stmt, 7, f->bytes.len ? (const void *)f->bytes.data : "",
                                     f->bytes.len, SQLITE_STATIC);
        if (rc != SQLITE_OK || sqlite3_step(stmt) != SQLITE_DONE) {
            ok = false;
            break;
        }
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    return ok;
}

bool store_save(Store *store, const Offer *offer, const char *source, uint64_t *id)
{
    if (!offer->count || offer->size > store->max_bytes || !sql(store, "BEGIN IMMEDIATE"))
        return false;
    sqlite3_stmt *stmt = prepare(store,
        "INSERT INTO clips(created_at, source, preview, size) VALUES (?1, ?2, ?3, ?4)");
    bool ok = false;
    if (stmt) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        char *preview = offer_preview(offer);
        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)now.tv_sec * 1000 + now.tv_nsec / 1000000);
        sqlite3_bind_text(stmt, 2, source, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, preview, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 4, (sqlite3_int64)offer->size);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        free(preview);
    }
    sqlite3_int64 key = sqlite3_last_insert_rowid(store->db);
    if (!ok || !insert_formats(store, offer, key) || !evict(store) || !sql(store, "COMMIT")) {
        sql(store, "ROLLBACK");
        return false;
    }
    *id = (uint64_t)key;
    return true;
}

bool store_clear(Store *store)
{
    return sql(store, "DELETE FROM clips");
}

int store_delete(Store *store, uint64_t id)
{
    sqlite3_stmt *stmt = prepare(store, "DELETE FROM clips WHERE id = ?1");
    if (!stmt)
        return -1;
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
    bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok ? sqlite3_changes(store->db) : -1;
}

static const char *column_text(sqlite3_stmt *stmt, int col)
{
    return (const char *)sqlite3_column_text(stmt, col);
}

static bool list_formats(sqlite3_stmt *stmt, sqlite3_int64 id, Buffer *out)
{
    sqlite3_bind_int64(stmt, 1, id);
    int step;
    const char *prefix = "";
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        char size[48];
        snprintf(size, sizeof size, ",\"size\":%lld}", sqlite3_column_int64(stmt, 1));
        if (!buf_puts(out, prefix) || !buf_puts(out, "{\"type\":") ||
            !buf_json(out, column_text(stmt, 0)) || !buf_puts(out, size))
            break;
        prefix = ",";
    }
    sqlite3_reset(stmt);
    return step == SQLITE_DONE && buf_puts(out, "]}");
}

bool store_list(Store *store, bool menu, Buffer *out)
{
    sqlite3_stmt *stmt = prepare(store,
        "SELECT id, created_at, source, preview, size FROM clips ORDER BY id DESC");
    sqlite3_stmt *formats = menu ? NULL : prepare(store,
        "SELECT name, size FROM formats INDEXED BY formats_summary"
        " WHERE clip_id=?1 ORDER BY position");
    bool ok = false;
    if (!stmt || (!menu && (!formats || !buf_puts(out, "["))))
        goto done;
    int step;
    const char *prefix = "";
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(stmt, 0);
        const char *preview = column_text(stmt, 3);
        char header[128];
        if (menu) {
            snprintf(header, sizeof header, "%lld\t", id);
            if (!buf_puts(out, header) || !buf_puts(out, *preview ? preview : "(empty)") ||
                !buf_puts(out, "\n"))
                break;
            continue;
        }
        snprintf(header, sizeof header,
                 "%s{\"id\":%lld,\"created_at\":%lld,\"size\":%lld,\"source\":",
                 prefix, id, sqlite3_column_int64(stmt, 1), sqlite3_column_int64(stmt, 4));
        if (!buf_puts(out, header) || !buf_json(out, column_text(stmt, 2)) ||
            !buf_puts(out, ",\"preview\":") || !buf_json(out, preview) ||
            !buf_puts(out, ",\"formats\":[") || !list_formats(formats, id, out))
            break;
        prefix = ",";
    }
    ok = step == SQLITE_DONE && (menu || buf_puts(out, "]\n"));
done:
    sqlite3_finalize(formats);
    sqlite3_finalize(stmt);
    return ok;
}

static bool plain_alias(const char *name)
{
    return !strcasecmp(name, CLIP_TEXT) || !strcasecmp(name, "text/plain") ||
           !strcasecmp(name, "text/plain; charset=utf-8") ||
           !strcmp(name, "UTF8_STRING");
}

static int load_rows(Store *store, uint64_t id, const char *name, bool alias, Offer *offer)
{
    const char *query = "SELECT name, wire_type, unit, payload FROM formats"
                        " WHERE clip_id=?1 ORDER BY position";
    if (name) {
        query = alias ?
            "SELECT name, wire_type, unit, payload FROM formats"
            " WHERE clip_id=?1 AND unit=8 AND lower(coalesce(wire_type,name))"
            " IN ('text/plain;charset=utf-8','text/plain; charset=utf-8','text/plain','utf8_string')"
            " ORDER BY position LIMIT 1" :
            "SELECT name, wire_type, unit, payload FROM formats WHERE clip_id=?1 AND name=?2";
    }
    sqlite3_stmt *stmt = prepare(store, query);
    if (!stmt)
        return -1;
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)id);
    if (name && !alias)
        sqlite3_bind_text(stmt, 2, name, -1, SQLITE_STATIC);
    int step;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *format = column_text(stmt, 0);
        const char *wire = column_text(stmt, 1);
        unsigned unit = (unsigned)sqlite3_column_int(stmt, 2);
        const void *data = sqlite3_column_blob(stmt, 3);
        size_t len = (size_t)sqlite3_column_bytes(stmt, 3);
        if (!format || !valid_name(format, strlen(format)) ||
            (wire && !valid_name(wire, strlen(wire))) ||
            (unit != 8 && unit != 16 && unit != 32) || len % (unit / 8) ||
            offer->count >= CLIP_FORMATS_MAX || len > CLIP_BYTES_MAX - offer->size ||
            (len && !data))
            break;
        Format f = {.name = xstrdup(format), .wire_type = wire ? xstrdup(wire) : NULL,
                    .unit = unit, .bytes = {.len = len, .cap = len}};
        if (len)
            f.bytes.data = memcpy(xmalloc(len), data, len);
        offer_add(offer, f);
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        offer_free(offer);
        return -1;
    }
    return offer->count ? 1 : 0;
}

int store_load(Store *store, uint64_t id, const char *name, Offer *offer)
{
    int result = load_rows(store, id, name, false, offer);
    if (result == 0 && name && plain_alias(name))
        result = load_rows(store, id, name, true, offer);
    return result;
}
