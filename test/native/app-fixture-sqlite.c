#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <winsqlite/winsqlite3.h>

static int RunSql(sqlite3 *Db, const char *Sql) {
    int Result = sqlite3_exec(Db, Sql, NULL, NULL, NULL);
    if (Result != SQLITE_OK)
        fprintf(stderr, "SQLite error %d: %s (%s)\n", Result, sqlite3_errmsg(Db), Sql);
    return Result;
}

static BOOL QueryText(sqlite3 *Db, const char *Sql, const char *Expected) {
    sqlite3_stmt *Stmt = NULL;
    int Result = sqlite3_prepare_v2(Db, Sql, -1, &Stmt, NULL);
    if (Result == SQLITE_OK)
        Result = sqlite3_step(Stmt);
    const unsigned char *Text = Result == SQLITE_ROW ? sqlite3_column_text(Stmt, 0) : NULL;
    BOOL Ok = Text && !strcmp((const char *)Text, Expected);
    if (!Ok)
        fprintf(stderr, "SQLite %s expected %s, got %s (rc=%d: %s)\n",
                Sql, Expected, Text ? (const char *)Text : "(no row)", Result, sqlite3_errmsg(Db));
    sqlite3_finalize(Stmt);
    return Ok;
}

static BOOL DbPath(char *Utf8, int Capacity) {
    WCHAR Path[MAX_PATH];
    DWORD Count = GetModuleFileNameW(NULL, Path, ARRAYSIZE(Path));
    if (!Count || Count >= ARRAYSIZE(Path))
        return FALSE;
    PWSTR Slash = wcsrchr(Path, L'\\');
    if (!Slash || wcscpy_s(Slash + 1, ARRAYSIZE(Path) - (Slash + 1 - Path), L"saved.sqlite3"))
        return FALSE;
    return WideCharToMultiByte(CP_UTF8, 0, Path, -1, Utf8, Capacity, NULL, NULL) != 0;
}

int main(int argc, char **argv) {
    if (argc < 2)
        return 1;
    char Path[MAX_PATH * 4];
    if (!DbPath(Path, sizeof Path))
        return 2;
    BOOL Seed = !strcmp(argv[1], "seed");
    sqlite3 *Db = NULL;
    int OpenFlags = Seed ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY;
    int Result = sqlite3_open_v2(Path, &Db, OpenFlags, NULL);
    BOOL Ok = FALSE;
    if (Result != SQLITE_OK) {
        fprintf(stderr, "SQLite open failed %d: %s\n", Result, Db ? sqlite3_errmsg(Db) : "no handle");
    } else if (Seed) {
        Ok = RunSql(Db, "CREATE TABLE settings(value TEXT NOT NULL); INSERT INTO settings VALUES('factory');")
             == SQLITE_OK;
    } else if (argc == 3 && !strcmp(argv[1], "read")) {
        Ok = QueryText(Db, "SELECT group_concat(value, ',') FROM (SELECT value FROM settings ORDER BY rowid);", argv[2]) &&
             QueryText(Db, "PRAGMA integrity_check;", "ok");
    }
    sqlite3_close(Db);
    return Ok ? 0 : 3;
}
