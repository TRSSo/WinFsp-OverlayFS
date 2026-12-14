#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include <string.h>

static int read_equals(const WCHAR *path, const char *expected)
{
    char buffer[32];
    FILE *file = _wfopen(path, L"rb");
    if (!file)
        return 0;
    size_t len = fread(buffer, 1, sizeof buffer, file);
    int ok = !ferror(file) && len == strlen(expected) &&
             memcmp(buffer, expected, len) == 0;
    fclose(file);
    return ok;
}

static int write_text(const WCHAR *path, const char *text)
{
    FILE *file = _wfopen(path, L"wb");
    if (!file)
        return 0;
    size_t len = strlen(text);
    int ok = fwrite(text, 1, len, file) == len;
    return fclose(file) == 0 && ok;
}

int wmain(int argc, WCHAR **argv)
{
    WCHAR cwd[32768], fs[128];
    char cwd_utf8[32768], fs_utf8[512];
    if (argc != 3)
        return 2;
    FILE *log = _wfopen(argv[2], L"wb");
    if (!log)
        return 3;

    DWORD count = GetCurrentDirectoryW(ARRAYSIZE(cwd), cwd);
    HANDLE file = CreateFileW(L"config.txt", FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    int volume_ok = file != INVALID_HANDLE_VALUE &&
        GetVolumeInformationByHandleW(file, NULL, 0, NULL, NULL, NULL, fs, ARRAYSIZE(fs));
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
    if (!count || count >= ARRAYSIZE(cwd) || !volume_ok ||
        !WideCharToMultiByte(CP_UTF8, 0, cwd, -1, cwd_utf8, sizeof cwd_utf8, NULL, NULL) ||
        !WideCharToMultiByte(CP_UTF8, 0, fs, -1, fs_utf8, sizeof fs_utf8, NULL, NULL)) {
        fprintf(log, "could not query mounted working directory (%lu)\n", GetLastError());
        fclose(log);
        return 4;
    }
    fprintf(log, "root=%s\nfilesystem=%s\n", cwd_utf8, fs_utf8);

    int ok = _wcsicmp(fs, L"NTFS") != 0;
    if (ok && wcscmp(argv[1], L"persist") == 0) {
        ok = read_equals(L"config.txt", "changed") &&
             read_equals(L"upper-only.txt", "new") &&
             GetFileAttributesW(L"remove-me.txt") == INVALID_FILE_ATTRIBUTES;
    } else if (ok) {
        ok = read_equals(L"config.txt", "seed") &&
             read_equals(L"remove-me.txt", "lower") &&
             GetFileAttributesW(L"upper-only.txt") == INVALID_FILE_ATTRIBUTES;
        if (ok && wcscmp(argv[1], L"write") == 0) {
            ok = write_text(L"config.txt", "changed") &&
                 read_equals(L"config.txt", "changed") &&
                 DeleteFileW(L"remove-me.txt") &&
                 GetFileAttributesW(L"remove-me.txt") == INVALID_FILE_ATTRIBUTES &&
                 write_text(L"upper-only.txt", "new");
        } else if (ok && wcscmp(argv[1], L"readonly") == 0) {
            HANDLE denied = CreateFileW(L"upper-only.txt", GENERIC_WRITE, FILE_SHARE_READ,
                NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            ok = denied == INVALID_HANDLE_VALUE;
            if (!ok)
                CloseHandle(denied);
        } else if (ok && wcscmp(argv[1], L"fresh") != 0) {
            ok = 0;
        }
    }
    fprintf(log, "phase=%ls,result=%s,last_win32_error=%lu\n",
        argv[1], ok ? "ok" : "failed", GetLastError());
    fclose(log);
    return ok ? 0 : 5;
}
