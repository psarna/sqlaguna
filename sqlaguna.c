#include <ctype.h>
#include <errno.h>
#include <sqlite3ext.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

SQLITE_EXTENSION_INIT1

#define SQLAGUNA_MAX_COLS 32
#define SQLAGUNA_SQL_OPEN_TAG "<SQL>"
#define SQLAGUNA_SQL_CLOSE_TAG "</SQL>"

typedef struct SqlagunaVtab {
  sqlite3_vtab base;
  sqlite3 *db;
  struct SqlagunaDbCache *cache;
} SqlagunaVtab;

typedef struct SqlagunaValue {
  int type;
  sqlite3_int64 int_value;
  double double_value;
  int bytes;
  void *data;
} SqlagunaValue;

typedef struct SqlagunaRow {
  SqlagunaValue columns[SQLAGUNA_MAX_COLS];
} SqlagunaRow;

typedef struct SqlagunaCacheEntry {
  char *prompt;
  char *generated_sql;
  int column_count;
  int row_count;
  int row_capacity;
  int total_changes;
  SqlagunaRow *rows;
  struct SqlagunaCacheEntry *next;
} SqlagunaCacheEntry;

typedef struct SqlagunaDbCache {
  sqlite3 *db;
  int refcount;
  SqlagunaCacheEntry *entries;
  struct SqlagunaDbCache *next;
} SqlagunaDbCache;

typedef struct SqlagunaCursor {
  sqlite3_vtab_cursor base;
  SqlagunaCacheEntry *entry;
  char *prompt;
  char *error_message;
  sqlite3_int64 rowid;
  int row_index;
  bool eof;
} SqlagunaCursor;

static SqlagunaDbCache *sqlaguna_caches = NULL;

static void sqlaguna_set_error(sqlite3_vtab *vtab, const char *message) {
  sqlite3_free(vtab->zErrMsg);
  vtab->zErrMsg = sqlite3_mprintf("%s", message);
}

static void sqlaguna_cursor_set_error(SqlagunaCursor *cursor, const char *message) {
  sqlite3_free(cursor->error_message);
  cursor->error_message = sqlite3_mprintf("%s", message);
}

static void sqlaguna_set_vtab_error_from_cursor(SqlagunaCursor *cursor) {
  if (cursor->error_message != NULL) {
    sqlaguna_set_error(cursor->base.pVtab, cursor->error_message);
  }
}

static void sqlaguna_free_value(SqlagunaValue *value) {
  sqlite3_free(value->data);
  memset(value, 0, sizeof(*value));
}

static void sqlaguna_free_row(SqlagunaRow *row, int column_count) {
  int i;
  for (i = 0; i < column_count; i++) {
    sqlaguna_free_value(&row->columns[i]);
  }
}

static void sqlaguna_free_cache_entry(SqlagunaCacheEntry *entry) {
  int i;

  if (entry == NULL) {
    return;
  }

  for (i = 0; i < entry->row_count; i++) {
    sqlaguna_free_row(&entry->rows[i], entry->column_count);
  }
  sqlite3_free(entry->rows);
  sqlite3_free(entry->prompt);
  sqlite3_free(entry->generated_sql);
  sqlite3_free(entry);
}

static SqlagunaDbCache *sqlaguna_acquire_cache(sqlite3 *db) {
  SqlagunaDbCache *cache;

  for (cache = sqlaguna_caches; cache != NULL; cache = cache->next) {
    if (cache->db == db) {
      cache->refcount++;
      return cache;
    }
  }

  cache = sqlite3_malloc64(sizeof(*cache));
  if (cache == NULL) {
    return NULL;
  }

  memset(cache, 0, sizeof(*cache));
  cache->db = db;
  cache->refcount = 1;
  cache->next = sqlaguna_caches;
  sqlaguna_caches = cache;
  return cache;
}

static void sqlaguna_release_cache(SqlagunaDbCache *cache) {
  SqlagunaDbCache **link;
  SqlagunaCacheEntry *entry;
  SqlagunaCacheEntry *next;

  if (cache == NULL) {
    return;
  }

  cache->refcount--;
  if (cache->refcount > 0) {
    return;
  }

  link = &sqlaguna_caches;
  while (*link != NULL && *link != cache) {
    link = &(*link)->next;
  }
  if (*link == cache) {
    *link = cache->next;
  }

  entry = cache->entries;
  while (entry != NULL) {
    next = entry->next;
    sqlaguna_free_cache_entry(entry);
    entry = next;
  }

  sqlite3_free(cache);
}

static SqlagunaCacheEntry *sqlaguna_find_cache_entry(
    SqlagunaDbCache *cache,
    const char *prompt,
    int total_changes
) {
  SqlagunaCacheEntry **link;

  for (link = &cache->entries; *link != NULL; ) {
    if ((*link)->total_changes != total_changes) {
      SqlagunaCacheEntry *stale = *link;
      *link = stale->next;
      sqlaguna_free_cache_entry(stale);
      continue;
    }

    if (strcmp((*link)->prompt, prompt) == 0) {
      return *link;
    }

    link = &(*link)->next;
  }

  return NULL;
}

static int sqlaguna_copy_value(sqlite3_stmt *stmt, int column, SqlagunaValue *value) {
  int type = sqlite3_column_type(stmt, column);

  memset(value, 0, sizeof(*value));
  value->type = type;

  switch (type) {
    case SQLITE_INTEGER:
      value->int_value = sqlite3_column_int64(stmt, column);
      return SQLITE_OK;
    case SQLITE_FLOAT:
      value->double_value = sqlite3_column_double(stmt, column);
      return SQLITE_OK;
    case SQLITE_TEXT:
    case SQLITE_BLOB: {
      const void *data = sqlite3_column_blob(stmt, column);
      int bytes = sqlite3_column_bytes(stmt, column);
      if (bytes > 0) {
        value->data = sqlite3_malloc64((sqlite3_uint64)bytes);
        if (value->data == NULL) {
          return SQLITE_NOMEM;
        }
        memcpy(value->data, data, (size_t)bytes);
      }
      value->bytes = bytes;
      return SQLITE_OK;
    }
    case SQLITE_NULL:
    default:
      return SQLITE_OK;
  }
}

static int sqlaguna_append_row(
    SqlagunaCacheEntry *entry,
    sqlite3_stmt *stmt,
    int column_count
) {
  SqlagunaRow *new_rows;
  SqlagunaRow *row;
  int i;
  int new_capacity;
  int rc;

  if (entry->row_count == entry->row_capacity) {
    new_capacity = entry->row_capacity == 0 ? 8 : entry->row_capacity * 2;
    new_rows = sqlite3_realloc64(entry->rows, sizeof(*entry->rows) * (sqlite3_uint64)new_capacity);
    if (new_rows == NULL) {
      return SQLITE_NOMEM;
    }
    entry->rows = new_rows;
    memset(&entry->rows[entry->row_capacity], 0, sizeof(*entry->rows) * (size_t)(new_capacity - entry->row_capacity));
    entry->row_capacity = new_capacity;
  }

  row = &entry->rows[entry->row_count];
  memset(row, 0, sizeof(*row));
  for (i = 0; i < column_count; i++) {
    rc = sqlaguna_copy_value(stmt, i, &row->columns[i]);
    if (rc != SQLITE_OK) {
      sqlaguna_free_row(row, i + 1);
      return rc;
    }
  }

  entry->row_count++;
  return SQLITE_OK;
}

static char *sqlaguna_dup_sqlite_string(const unsigned char *value) {
  if (value == NULL) {
    return NULL;
  }
  return sqlite3_mprintf("%s", value);
}

static void sqlaguna_trim_in_place(char *text) {
  char *start;
  char *end;

  if (text == NULL) {
    return;
  }

  start = text;
  while (*start != '\0' && isspace((unsigned char)*start)) {
    start++;
  }

  if (start != text) {
    memmove(text, start, strlen(start) + 1);
  }

  end = text + strlen(text);
  while (end > text && isspace((unsigned char)end[-1])) {
    end--;
  }
  *end = '\0';
}

static char *sqlaguna_extract_sql(const char *raw_text) {
  const char *tag_start;
  const char *tag_end;
  const char *fence_start;
  const char *sql_start = NULL;
  const char *sql_end;
  const char *scan;

  if (raw_text == NULL) {
    return NULL;
  }

  tag_start = strstr(raw_text, SQLAGUNA_SQL_OPEN_TAG);
  if (tag_start != NULL) {
    tag_start += strlen(SQLAGUNA_SQL_OPEN_TAG);
    tag_end = strstr(tag_start, SQLAGUNA_SQL_CLOSE_TAG);
    if (tag_end != NULL && tag_end > tag_start) {
      char *tagged_sql = sqlite3_mprintf("%.*s", (int)(tag_end - tag_start), tag_start);
      sqlaguna_trim_in_place(tagged_sql);
      return tagged_sql;
    }
  }

  fence_start = strstr(raw_text, "```");
  if (fence_start != NULL) {
    const char *line_end = strchr(fence_start, '\n');
    if (line_end != NULL) {
      const char *fence_end = strstr(line_end + 1, "```");
      if (fence_end != NULL && fence_end > line_end + 1) {
        char *fenced_sql = sqlite3_mprintf("%.*s", (int)(fence_end - (line_end + 1)), line_end + 1);
        sqlaguna_trim_in_place(fenced_sql);
        return fenced_sql;
      }
    }
  }

  for (scan = raw_text; *scan != '\0'; scan++) {
    if (sqlite3_strnicmp(scan, "select", 6) == 0 || sqlite3_strnicmp(scan, "with", 4) == 0) {
      sql_start = scan;
      break;
    }
  }

  if (sql_start == NULL) {
    char *copy = sqlite3_mprintf("%s", raw_text);
    sqlaguna_trim_in_place(copy);
    return copy;
  }

  sql_end = raw_text + strlen(raw_text);
  while (sql_end > sql_start && isspace((unsigned char)sql_end[-1])) {
    sql_end--;
  }

  return sqlite3_mprintf("%.*s", (int)(sql_end - sql_start), sql_start);
}

static bool sqlaguna_is_select_like(const char *sql) {
  const char *p = sql;

  while (*p != '\0' && isspace((unsigned char)*p)) {
    p++;
  }

  return sqlite3_strnicmp(p, "select", 6) == 0 ||
         sqlite3_strnicmp(p, "with", 4) == 0;
}

static int sqlaguna_collect_schema(sqlite3 *db, char **schema_out) {
  sqlite3_stmt *stmt = NULL;
  sqlite3_str *schema = NULL;
  int rc;

  *schema_out = NULL;

  rc = sqlite3_prepare_v2(
      db,
      "SELECT type, name, sql "
      "FROM sqlite_schema "
      "WHERE sql IS NOT NULL AND type IN ('table', 'view') AND name NOT LIKE 'sqlite_%' "
      "ORDER BY type, name",
      -1,
      &stmt,
      NULL
  );
  if (rc != SQLITE_OK) {
    return rc;
  }

  schema = sqlite3_str_new(db);
  if (schema == NULL) {
    sqlite3_finalize(stmt);
    return SQLITE_NOMEM;
  }

  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const char *type = (const char *)sqlite3_column_text(stmt, 0);
    const char *name = (const char *)sqlite3_column_text(stmt, 1);
    const char *sql = (const char *)sqlite3_column_text(stmt, 2);
    sqlite3_str_appendf(schema, "-- %s %s\n%s;\n\n", type, name, sql);
  }

  sqlite3_finalize(stmt);
  if (rc != SQLITE_DONE) {
    sqlite3_str_reset(schema);
    return rc;
  }

  *schema_out = sqlite3_str_finish(schema);
  if (*schema_out == NULL) {
    return SQLITE_NOMEM;
  }

  if ((*schema_out)[0] == '\0') {
    sqlite3_free(*schema_out);
    *schema_out = sqlite3_mprintf("-- No user tables or views found.");
    if (*schema_out == NULL) {
      return SQLITE_NOMEM;
    }
  }

  return SQLITE_OK;
}

static int sqlaguna_capture_pool_output(
    const char *schema_text,
    const char *prompt,
    char **sql_out,
    char **error_out
) {
  int stdout_pipe[2] = {-1, -1};
  int stderr_pipe[2] = {-1, -1};
  pid_t pid;
  int status;
  char *stdout_data = NULL;
  char *stderr_data = NULL;
  size_t stdout_len = 0;
  size_t stderr_len = 0;
  int result = SQLITE_ERROR;

  *sql_out = NULL;
  *error_out = NULL;

  if (pipe(stdout_pipe) != 0 || pipe(stderr_pipe) != 0) {
    *error_out = sqlite3_mprintf("pipe() failed: %s", strerror(errno));
    goto cleanup;
  }

  pid = fork();
  if (pid < 0) {
    *error_out = sqlite3_mprintf("fork() failed: %s", strerror(errno));
    goto cleanup;
  }

  if (pid == 0) {
    char *templated_prompt = sqlite3_mprintf(
        "You are generating SQL for SQLite.\n"
        "Return exactly one read-only SELECT or WITH query.\n"
        "Do not include explanations.\n"
        "Use only tables and columns that exist in the schema below.\n"
        "Wrap the SQL in %s and %s.\n\n"
        "Database schema:\n%s\n\n"
        "User request:\n%s",
        SQLAGUNA_SQL_OPEN_TAG,
        SQLAGUNA_SQL_CLOSE_TAG,
        schema_text,
        prompt
    );
    char *const argv[] = {
        "pool",
        "exec",
        "--unsafe-auto-allow",
        "-a",
        "laguna-xs.2",
        "-p",
        templated_prompt,
        NULL,
    };

    if (templated_prompt == NULL) {
      dprintf(STDERR_FILENO, "sqlite3_mprintf() failed\n");
      _exit(127);
    }

    dup2(stdout_pipe[1], STDOUT_FILENO);
    dup2(stderr_pipe[1], STDERR_FILENO);
    close(stdout_pipe[0]);
    close(stdout_pipe[1]);
    close(stderr_pipe[0]);
    close(stderr_pipe[1]);
    execvp("pool", argv);
    dprintf(STDERR_FILENO, "execvp(pool) failed: %s\n", strerror(errno));
    _exit(127);
  }

  close(stdout_pipe[1]);
  stdout_pipe[1] = -1;
  close(stderr_pipe[1]);
  stderr_pipe[1] = -1;

  for (;;) {
    char buffer[4096];
    ssize_t nread = read(stdout_pipe[0], buffer, sizeof(buffer));
    if (nread < 0) {
      if (errno == EINTR) {
        continue;
      }
      *error_out = sqlite3_mprintf("read(stdout) failed: %s", strerror(errno));
      goto cleanup;
    }
    if (nread == 0) {
      break;
    }
    stdout_data = sqlite3_realloc64(stdout_data, stdout_len + (size_t)nread + 1);
    if (stdout_data == NULL) {
      *error_out = sqlite3_mprintf("out of memory");
      goto cleanup;
    }
    memcpy(stdout_data + stdout_len, buffer, (size_t)nread);
    stdout_len += (size_t)nread;
    stdout_data[stdout_len] = '\0';
  }

  for (;;) {
    char buffer[4096];
    ssize_t nread = read(stderr_pipe[0], buffer, sizeof(buffer));
    if (nread < 0) {
      if (errno == EINTR) {
        continue;
      }
      *error_out = sqlite3_mprintf("read(stderr) failed: %s", strerror(errno));
      goto cleanup;
    }
    if (nread == 0) {
      break;
    }
    stderr_data = sqlite3_realloc64(stderr_data, stderr_len + (size_t)nread + 1);
    if (stderr_data == NULL) {
      *error_out = sqlite3_mprintf("out of memory");
      goto cleanup;
    }
    memcpy(stderr_data + stderr_len, buffer, (size_t)nread);
    stderr_len += (size_t)nread;
    stderr_data[stderr_len] = '\0';
  }

  if (waitpid(pid, &status, 0) < 0) {
    *error_out = sqlite3_mprintf("waitpid() failed: %s", strerror(errno));
    goto cleanup;
  }

  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    *error_out = sqlite3_mprintf(
        "pool exec failed with status %d: %s",
        WIFEXITED(status) ? WEXITSTATUS(status) : -1,
        stderr_data != NULL ? stderr_data : "(no stderr)"
    );
    goto cleanup;
  }

  if (stdout_data == NULL) {
    *error_out = sqlite3_mprintf("pool exec returned no SQL");
    goto cleanup;
  }

  *sql_out = sqlaguna_extract_sql(stdout_data);
  if (*sql_out == NULL) {
    *error_out = sqlite3_mprintf("out of memory");
    goto cleanup;
  }

  sqlaguna_trim_in_place(*sql_out);
  if ((*sql_out)[0] == '\0') {
    *error_out = sqlite3_mprintf("pool exec returned empty SQL");
    goto cleanup;
  }
  result = SQLITE_OK;

cleanup:
  if (stdout_pipe[0] >= 0) {
    close(stdout_pipe[0]);
  }
  if (stdout_pipe[1] >= 0) {
    close(stdout_pipe[1]);
  }
  if (stderr_pipe[0] >= 0) {
    close(stderr_pipe[0]);
  }
  if (stderr_pipe[1] >= 0) {
    close(stderr_pipe[1]);
  }
  sqlite3_free(stdout_data);
  sqlite3_free(stderr_data);
  if (result != SQLITE_OK) {
    sqlite3_free(*sql_out);
    *sql_out = NULL;
  }
  return result;
}

static int sqlaguna_materialize_prompt(
    SqlagunaVtab *vtab,
    const char *prompt,
    SqlagunaCacheEntry **entry_out,
    char **error_out
) {
  const char *db_filename;
  sqlite3 *exec_db = NULL;
  sqlite3_stmt *stmt = NULL;
  char *schema_text = NULL;
  char *generated_sql = NULL;
  SqlagunaCacheEntry *entry = NULL;
  const char *tail = NULL;
  int rc;
  int total_changes;

  *entry_out = NULL;
  *error_out = NULL;

  total_changes = sqlite3_total_changes(vtab->db);
  entry = sqlaguna_find_cache_entry(vtab->cache, prompt, total_changes);
  if (entry != NULL) {
    *entry_out = entry;
    return SQLITE_OK;
  }

  db_filename = sqlite3_db_filename(vtab->db, "main");
  if (db_filename == NULL || db_filename[0] == '\0' || strcmp(db_filename, ":memory:") == 0) {
    *error_out = sqlite3_mprintf(
        "sqlaguna requires a file-backed main database so it can run AI-generated SQL on a separate connection"
    );
    return SQLITE_ERROR;
  }

  rc = sqlite3_open_v2(db_filename, &exec_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL);
  if (rc != SQLITE_OK) {
    *error_out = sqlite3_mprintf(
        "%s",
        exec_db != NULL ? sqlite3_errmsg(exec_db) : sqlite3_errstr(rc)
    );
    goto cleanup;
  }

  rc = sqlaguna_collect_schema(exec_db, &schema_text);
  if (rc != SQLITE_OK) {
    *error_out = sqlite3_mprintf("%s", sqlite3_errmsg(exec_db));
    goto cleanup;
  }

  rc = sqlaguna_capture_pool_output(schema_text, prompt, &generated_sql, error_out);
  if (rc != SQLITE_OK) {
    goto cleanup;
  }

  if (!sqlaguna_is_select_like(generated_sql)) {
    *error_out = sqlite3_mprintf("AI output must be a SELECT or WITH query");
    rc = SQLITE_ERROR;
    goto cleanup;
  }

  rc = sqlite3_prepare_v2(exec_db, generated_sql, -1, &stmt, &tail);
  if (rc != SQLITE_OK) {
    *error_out = sqlite3_mprintf("%s", sqlite3_errmsg(exec_db));
    goto cleanup;
  }

  if (!sqlite3_stmt_readonly(stmt)) {
    *error_out = sqlite3_mprintf("generated SQL must be read-only");
    rc = SQLITE_ERROR;
    goto cleanup;
  }

  entry = sqlite3_malloc64(sizeof(*entry));
  if (entry == NULL) {
    rc = SQLITE_NOMEM;
    goto cleanup;
  }
  memset(entry, 0, sizeof(*entry));
  entry->prompt = sqlite3_mprintf("%s", prompt);
  entry->generated_sql = sqlite3_mprintf("%s", generated_sql);
  entry->column_count = sqlite3_column_count(stmt);
  entry->total_changes = total_changes;

  if (entry->prompt == NULL || entry->generated_sql == NULL) {
    rc = SQLITE_NOMEM;
    goto cleanup;
  }

  if (entry->column_count <= 0) {
    *error_out = sqlite3_mprintf("generated SQL did not return a rowset");
    rc = SQLITE_ERROR;
    goto cleanup;
  }

  if (entry->column_count > SQLAGUNA_MAX_COLS) {
    *error_out = sqlite3_mprintf("generated SQL returned too many columns");
    rc = SQLITE_ERROR;
    goto cleanup;
  }

  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    rc = sqlaguna_append_row(entry, stmt, entry->column_count);
    if (rc != SQLITE_OK) {
      goto cleanup;
    }
  }

  if (rc != SQLITE_DONE) {
    *error_out = sqlite3_mprintf("%s", sqlite3_errmsg(exec_db));
    goto cleanup;
  }

  entry->next = vtab->cache->entries;
  vtab->cache->entries = entry;
  *entry_out = entry;
  rc = SQLITE_OK;
  entry = NULL;

cleanup:
  sqlite3_finalize(stmt);
  sqlite3_close(exec_db);
  sqlite3_free(schema_text);
  sqlite3_free(generated_sql);
  sqlaguna_free_cache_entry(entry);
  return rc;
}

static int sqlaguna_declare_schema(sqlite3 *db) {
  return sqlite3_declare_vtab(
      db,
      "CREATE TABLE x("
      "c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, "
      "c11, c12, c13, c14, c15, c16, c17, c18, c19, c20, "
      "c21, c22, c23, c24, c25, c26, c27, c28, c29, c30, "
      "c31, c32, "
      "prompt HIDDEN)"
  );
}

static int sqlaguna_connect(
    sqlite3 *db,
    void *pAux,
    int argc,
    const char *const *argv,
    sqlite3_vtab **ppVtab,
    char **pzErr
) {
  SqlagunaVtab *vtab;
  int rc;
  (void)pAux;
  (void)argc;
  (void)argv;
  (void)pzErr;

  vtab = sqlite3_malloc64(sizeof(*vtab));
  if (vtab == NULL) {
    return SQLITE_NOMEM;
  }
  memset(vtab, 0, sizeof(*vtab));
  vtab->db = db;
  vtab->cache = sqlaguna_acquire_cache(db);
  if (vtab->cache == NULL) {
    sqlite3_free(vtab);
    return SQLITE_NOMEM;
  }

  rc = sqlite3_vtab_config(db, SQLITE_VTAB_CONSTRAINT_SUPPORT, 1);
  if (rc != SQLITE_OK) {
    sqlaguna_release_cache(vtab->cache);
    sqlite3_free(vtab);
    return rc;
  }

  rc = sqlite3_vtab_config(db, SQLITE_VTAB_DIRECTONLY);
  if (rc != SQLITE_OK) {
    sqlaguna_release_cache(vtab->cache);
    sqlite3_free(vtab);
    return rc;
  }

  rc = sqlaguna_declare_schema(db);
  if (rc != SQLITE_OK) {
    sqlaguna_release_cache(vtab->cache);
    sqlite3_free(vtab);
    return rc;
  }

  *ppVtab = &vtab->base;
  return SQLITE_OK;
}

static int sqlaguna_disconnect(sqlite3_vtab *pVtab) {
  SqlagunaVtab *vtab = (SqlagunaVtab *)pVtab;
  sqlaguna_release_cache(vtab->cache);
  sqlite3_free(vtab);
  return SQLITE_OK;
}

static int sqlaguna_best_index(sqlite3_vtab *pVtab, sqlite3_index_info *info) {
  int i;
  bool has_prompt = false;
  int argv_index = 1;
  (void)pVtab;

  for (i = 0; i < info->nConstraint; i++) {
    const struct sqlite3_index_constraint *constraint = &info->aConstraint[i];
    if (!constraint->usable) {
      continue;
    }
    if (constraint->iColumn == SQLAGUNA_MAX_COLS && constraint->op == SQLITE_INDEX_CONSTRAINT_EQ) {
      info->aConstraintUsage[i].argvIndex = argv_index++;
      info->aConstraintUsage[i].omit = 1;
      has_prompt = true;
    }
  }

  if (!has_prompt) {
    sqlaguna_set_error(pVtab, "sqlaguna(prompt) requires a prompt argument");
    return SQLITE_CONSTRAINT;
  }

  info->estimatedCost = 1000000.0;
  info->estimatedRows = 1000;
  return SQLITE_OK;
}

static int sqlaguna_open(sqlite3_vtab *pVtab, sqlite3_vtab_cursor **ppCursor) {
  SqlagunaCursor *cursor;
  (void)pVtab;

  cursor = sqlite3_malloc64(sizeof(*cursor));
  if (cursor == NULL) {
    return SQLITE_NOMEM;
  }
  memset(cursor, 0, sizeof(*cursor));
  *ppCursor = &cursor->base;
  return SQLITE_OK;
}

static int sqlaguna_close(sqlite3_vtab_cursor *cur) {
  SqlagunaCursor *cursor = (SqlagunaCursor *)cur;
  sqlite3_free(cursor->prompt);
  sqlite3_free(cursor->error_message);
  sqlite3_free(cursor);
  return SQLITE_OK;
}

static int sqlaguna_next(sqlite3_vtab_cursor *cur) {
  SqlagunaCursor *cursor = (SqlagunaCursor *)cur;
  if (cursor->entry == NULL) {
    cursor->eof = true;
    return SQLITE_OK;
  }

  cursor->row_index++;
  cursor->rowid++;
  if (cursor->row_index >= cursor->entry->row_count) {
    cursor->eof = true;
  }

  return SQLITE_OK;
}

static int sqlaguna_filter(
    sqlite3_vtab_cursor *pCursor,
    int idxNum,
    const char *idxStr,
    int argc,
    sqlite3_value **argv
) {
  SqlagunaCursor *cursor = (SqlagunaCursor *)pCursor;
  SqlagunaVtab *vtab = (SqlagunaVtab *)pCursor->pVtab;
  SqlagunaCacheEntry *entry = NULL;
  char *materialize_error = NULL;
  int rc;
  (void)idxNum;
  (void)idxStr;

  cursor->entry = NULL;
  sqlite3_free(cursor->prompt);
  cursor->prompt = NULL;
  sqlite3_free(cursor->error_message);
  cursor->error_message = NULL;
  cursor->rowid = 0;
  cursor->row_index = 0;
  cursor->eof = false;

  if (argc != 1) {
    sqlaguna_cursor_set_error(cursor, "sqlaguna(prompt) requires exactly one argument");
    sqlaguna_set_vtab_error_from_cursor(cursor);
    return SQLITE_ERROR;
  }

  cursor->prompt = sqlaguna_dup_sqlite_string(sqlite3_value_text(argv[0]));
  if (cursor->prompt == NULL) {
    return SQLITE_NOMEM;
  }

  rc = sqlaguna_materialize_prompt(vtab, cursor->prompt, &entry, &materialize_error);
  if (rc != SQLITE_OK) {
    sqlaguna_cursor_set_error(cursor, materialize_error != NULL ? materialize_error : "sqlaguna materialization failed");
    sqlaguna_set_vtab_error_from_cursor(cursor);
    sqlite3_free(materialize_error);
    return rc;
  }

  cursor->entry = entry;
  if (entry->row_count > 0) {
    cursor->rowid = 1;
    return SQLITE_OK;
  }

  cursor->eof = true;
  return SQLITE_OK;
}

static int sqlaguna_eof(sqlite3_vtab_cursor *cur) {
  SqlagunaCursor *cursor = (SqlagunaCursor *)cur;
  return cursor->eof ? 1 : 0;
}

static int sqlaguna_column(sqlite3_vtab_cursor *cur, sqlite3_context *ctx, int column) {
  SqlagunaCursor *cursor = (SqlagunaCursor *)cur;

  if (column == SQLAGUNA_MAX_COLS) {
    sqlite3_result_text(ctx, cursor->prompt, -1, SQLITE_TRANSIENT);
    return SQLITE_OK;
  }

  if (cursor->entry == NULL || cursor->row_index >= cursor->entry->row_count || column >= cursor->entry->column_count) {
    sqlite3_result_null(ctx);
    return SQLITE_OK;
  }

  switch (cursor->entry->rows[cursor->row_index].columns[column].type) {
    case SQLITE_INTEGER:
      sqlite3_result_int64(ctx, cursor->entry->rows[cursor->row_index].columns[column].int_value);
      break;
    case SQLITE_FLOAT:
      sqlite3_result_double(ctx, cursor->entry->rows[cursor->row_index].columns[column].double_value);
      break;
    case SQLITE_TEXT:
      sqlite3_result_text(
          ctx,
          (const char *)cursor->entry->rows[cursor->row_index].columns[column].data,
          cursor->entry->rows[cursor->row_index].columns[column].bytes,
          SQLITE_TRANSIENT
      );
      break;
    case SQLITE_BLOB:
      sqlite3_result_blob(
          ctx,
          cursor->entry->rows[cursor->row_index].columns[column].data,
          cursor->entry->rows[cursor->row_index].columns[column].bytes,
          SQLITE_TRANSIENT
      );
      break;
    case SQLITE_NULL:
    default:
      sqlite3_result_null(ctx);
      break;
  }

  return SQLITE_OK;
}

static int sqlaguna_rowid(sqlite3_vtab_cursor *cur, sqlite3_int64 *pRowid) {
  SqlagunaCursor *cursor = (SqlagunaCursor *)cur;
  *pRowid = cursor->rowid;
  return SQLITE_OK;
}

static int sqlaguna_rename(sqlite3_vtab *pVtab, const char *zNew) {
  (void)pVtab;
  (void)zNew;
  return SQLITE_OK;
}

static sqlite3_module SqlagunaModule = {
    .iVersion = 3,
    .xCreate = NULL,
    .xConnect = sqlaguna_connect,
    .xBestIndex = sqlaguna_best_index,
    .xDisconnect = sqlaguna_disconnect,
    .xDestroy = NULL,
    .xOpen = sqlaguna_open,
    .xClose = sqlaguna_close,
    .xFilter = sqlaguna_filter,
    .xNext = sqlaguna_next,
    .xEof = sqlaguna_eof,
    .xColumn = sqlaguna_column,
    .xRowid = sqlaguna_rowid,
    .xUpdate = NULL,
    .xBegin = NULL,
    .xSync = NULL,
    .xCommit = NULL,
    .xRollback = NULL,
    .xFindFunction = NULL,
    .xRename = sqlaguna_rename,
    .xSavepoint = NULL,
    .xRelease = NULL,
    .xRollbackTo = NULL,
    .xShadowName = NULL,
    .xIntegrity = NULL,
};

#ifdef _WIN32
__declspec(dllexport)
#endif
int sqlite3_sqlaguna_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi) {
  int rc;
  (void)pzErrMsg;

  SQLITE_EXTENSION_INIT2(pApi);

  rc = sqlite3_create_module_v2(db, "sqlaguna", &SqlagunaModule, NULL, NULL);
  return rc;
}
