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

static BOOL TestWal(sqlite3 *Writer, const char *Path) {
    static const char Select[] = "SELECT group_concat(value, ',') FROM (SELECT value FROM settings ORDER BY rowid);";
    sqlite3 *Peer = NULL;
    BOOL Ok = FALSE;
    if (!QueryText(Writer, "PRAGMA journal_mode=WAL;", "wal") ||
        sqlite3_open_v2(Path, &Peer, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        if (Peer)
            fprintf(stderr, "SQLite WAL peer: %s\n", sqlite3_errmsg(Peer));
        goto Done;
    }
    if (RunSql(Writer, "PRAGMA wal_autocheckpoint=0; BEGIN IMMEDIATE; INSERT INTO settings VALUES('saved');") != SQLITE_OK ||
        !QueryText(Peer, Select, "factory"))
        goto Done;
    int Busy = sqlite3_exec(Peer, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    if (Busy != SQLITE_BUSY) {
        fprintf(stderr, "SQLite competing writer expected BUSY, got %d\n", Busy);
        goto Done;
    }
    if (RunSql(Writer, "COMMIT;") != SQLITE_OK || !QueryText(Peer, Select, "factory,saved"))
        goto Done;
    sqlite3_close(Peer);
    Peer = NULL;
    int Result = sqlite3_wal_checkpoint_v2(Writer, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
    if (Result != SQLITE_OK) {
        fprintf(stderr, "SQLite WAL truncate checkpoint failed %d: %s\n", Result, sqlite3_errmsg(Writer));
        goto Done;
    }
    Ok = QueryText(Writer, "PRAGMA integrity_check;", "ok");
    if (Ok)
        puts("SQLite WAL isolated uncommitted rows, blocked competing writer, and checkpointed");
Done:
    sqlite3_close(Peer);
    return Ok;
}

/* Named events live outside the mounted filesystem. The parent runs a
   distinct SQLite process only after this process holds the WAL write lock. */
static BOOL HoldWriter(sqlite3 *Db, const char *ReadyName, const char *ReleaseName, BOOL Crash) {
    HANDLE Ready = OpenEventA(EVENT_MODIFY_STATE, FALSE, ReadyName);
    HANDLE Release = OpenEventA(SYNCHRONIZE, FALSE, ReleaseName);
    const char *Sql = Crash ?
        "PRAGMA synchronous=FULL; PRAGMA wal_autocheckpoint=0; BEGIN IMMEDIATE; "
        "INSERT INTO settings VALUES('crash-committed'); COMMIT; BEGIN IMMEDIATE; "
        "INSERT INTO settings VALUES('not-committed');" :
        "BEGIN IMMEDIATE; INSERT INTO settings VALUES('cross-process');";
    BOOL Ok = Ready && Release && QueryText(Db, "PRAGMA journal_mode;", "wal") &&
              RunSql(Db, Sql) == SQLITE_OK && SetEvent(Ready) &&
              WaitForSingleObject(Release, 20000) == WAIT_OBJECT_0 &&
              RunSql(Db, Crash ? "ROLLBACK;" : "COMMIT;") == SQLITE_OK;
    if (Release)
        CloseHandle(Release);
    if (Ready)
        CloseHandle(Ready);
    return Ok;
}

static BOOL ProbeCompetingProcess(sqlite3 *Db) {
    if (!QueryText(Db, "SELECT group_concat(value, ',') FROM (SELECT value FROM settings ORDER BY rowid);", "factory,saved"))
        return FALSE;
    int Result = sqlite3_exec(Db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    if (Result == SQLITE_BUSY)
        return TRUE;
    fprintf(stderr, "SQLite writer in a second process expected BUSY, got %d\n", Result);
    return FALSE;
}

int main(int argc, char **argv) {
    if (argc < 2)
        return 1;
    char Path[MAX_PATH * 4];
    if (!DbPath(Path, sizeof Path))
        return 2;
    BOOL Seed = !strcmp(argv[1], "seed");
    BOOL Wal = !strcmp(argv[1], "wal");
    BOOL Crash = argc == 4 && !strcmp(argv[1], "crash");
    BOOL Hold = argc == 4 && !strcmp(argv[1], "hold");
    BOOL Recover = !strcmp(argv[1], "recover");
    BOOL Peer = !strcmp(argv[1], "peer");
    sqlite3 *Db = NULL;
    int OpenFlags = Seed ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE :
                    (Wal || Hold || Peer || Crash || Recover) ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    int Result = sqlite3_open_v2(Path, &Db, OpenFlags, NULL);
    BOOL Ok = FALSE;
    if (Result != SQLITE_OK) {
        fprintf(stderr, "SQLite open failed %d: %s\n", Result, Db ? sqlite3_errmsg(Db) : "no handle");
    } else if (Seed) {
        Ok = RunSql(Db, "CREATE TABLE settings(value TEXT NOT NULL); INSERT INTO settings VALUES('factory');")
             == SQLITE_OK;
    } else if (Wal) {
        Ok = TestWal(Db, Path);
    } else if (Hold || Crash) {
        Ok = HoldWriter(Db, argv[2], argv[3], Crash);
    } else if (Peer) {
        Ok = ProbeCompetingProcess(Db);
    } else if (Recover) {
        Ok = QueryText(Db, "SELECT group_concat(value, ',') FROM (SELECT value FROM settings ORDER BY rowid);",
                       "factory,saved,cross-process,crash-committed") &&
             sqlite3_wal_checkpoint_v2(Db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL) == SQLITE_OK &&
             QueryText(Db, "PRAGMA integrity_check;", "ok");
    } else if (argc == 3 && !strcmp(argv[1], "read")) {
        Ok = QueryText(Db, "SELECT group_concat(value, ',') FROM (SELECT value FROM settings ORDER BY rowid);", argv[2]) &&
             QueryText(Db, "PRAGMA integrity_check;", "ok");
    }
    sqlite3_close(Db);
    return Ok ? 0 : 3;
}
