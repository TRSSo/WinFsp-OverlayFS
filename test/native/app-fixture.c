#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

__declspec(dllimport) DWORD FixtureDllToken(void);

static BOOL ReadExpected(PCWSTR Path, const char *Expected) {
    char Buffer[64];
    HANDLE File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD Count;
    size_t Length = strlen(Expected);
    BOOL Ok = ReadFile(File, Buffer, sizeof Buffer, &Count, NULL) &&
              Count == Length && !memcmp(Buffer, Expected, Length);
    CloseHandle(File);
    return Ok;
}

static BOOL WriteConfig(PCWSTR Path, const char *Value, DWORD Disposition) {
    HANDLE File = CreateFileW(Path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, Disposition, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD Length = (DWORD)strlen(Value), Count;
    BOOL Ok = WriteFile(File, Value, Length, &Count, NULL) && Count == Length &&
              FlushFileBuffers(File);
    DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(File);
    SetLastError(Error);
    return Ok;
}

static BOOL ConfigPathMissing(PCWSTR Path) {
    if (GetFileAttributesW(Path) != INVALID_FILE_ATTRIBUTES)
        return FALSE;
    DWORD Error = GetLastError();
    return Error == ERROR_FILE_NOT_FOUND || Error == ERROR_PATH_NOT_FOUND;
}

static BOOL SaveConfigByRename(PCWSTR Path, PCWSTR Temp, const char *Value) {
    if (!WriteConfig(Temp, Value, CREATE_NEW))
        return FALSE;
    if (MoveFileExW(Temp, Path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return TRUE;
    DWORD Error = GetLastError();
    DeleteFileW(Temp);
    SetLastError(Error);
    return FALSE;
}

static BOOL SaveConfigWithBackup(PCWSTR Path, PCWSTR Temp, PCWSTR Backup, const char *Value) {
    if (!WriteConfig(Temp, Value, CREATE_NEW))
        return FALSE;
    if (ReplaceFileW(Path, Temp, Backup, 0, NULL, NULL))
        return TRUE;
    DWORD Error = GetLastError();
    DeleteFileW(Temp);
    SetLastError(Error);
    return FALSE;
}

static BOOL TestInterruptedSave(PCWSTR Directory, const char *Mode, const char *ReadyName) {
    WCHAR Config[MAX_PATH], Temp[MAX_PATH];
    if (swprintf_s(Config, ARRAYSIZE(Config), L"%ls\\settings-interrupted.ini", Directory) < 0 ||
        swprintf_s(Temp, ARRAYSIZE(Temp), L"%ls\\settings-interrupted.tmp", Directory) < 0 ||
        !ReadExpected(Config, "factory"))
        return FALSE;
    if (!strcmp(Mode, "stage")) {
        HANDLE Ready = OpenEventA(EVENT_MODIFY_STATE, FALSE, ReadyName);
        if (!Ready)
            return FALSE;
        /* The temp file is flushed and closed, but the target is not replaced. */
        BOOL Ok = WriteConfig(Temp, "partial", CREATE_NEW) && SetEvent(Ready);
        CloseHandle(Ready);
        if (Ok)
            Sleep(INFINITE);
        return FALSE;
    }
    return !strcmp(Mode, "retry") && ReadExpected(Temp, "partial") && DeleteFileW(Temp) &&
           SaveConfigByRename(Config, Temp, "saved-after-restart") &&
           ReadExpected(Config, "saved-after-restart") && ConfigPathMissing(Temp);
}

static BOOL HoldFixtureDll(const char *Key) {
    char ReadyName[128], ReleaseName[128];
    if (sprintf_s(ReadyName, sizeof ReadyName, "%s-ready", Key) < 0 ||
        sprintf_s(ReleaseName, sizeof ReleaseName, "%s-release", Key) < 0)
        return FALSE;
    HANDLE Ready = OpenEventA(EVENT_MODIFY_STATE, FALSE, ReadyName);
    HANDLE Release = OpenEventA(SYNCHRONIZE, FALSE, ReleaseName);
    BOOL Ok = Ready && Release && SetEvent(Ready) &&
              WaitForSingleObject(Release, 30000) == WAIT_OBJECT_0 &&
              FixtureDllToken() == 0x64776172;
    if (Release)
        CloseHandle(Release);
    if (Ready)
        CloseHandle(Ready);
    return Ok;
}

int main(int argc, char **argv) {
    WCHAR Directory[MAX_PATH], DllPath[MAX_PATH], Loaded[MAX_PATH];
    WCHAR Resource[MAX_PATH], Config[MAX_PATH], Atomic[MAX_PATH], Temp[MAX_PATH];
    WCHAR Replace[MAX_PATH], ReplaceTemp[MAX_PATH], Backup[MAX_PATH];
    DWORD Length = GetModuleFileNameW(NULL, Directory, ARRAYSIZE(Directory));
    if ((argc != 3 && argc != 4) || !Length || Length >= ARRAYSIZE(Directory))
        return 1;
    PWSTR Slash = wcsrchr(Directory, L'\\');
    if (!Slash)
        return 2;
    *Slash = 0;
    if (swprintf_s(DllPath, ARRAYSIZE(DllPath), L"%ls\\ovl-fixture-sidecar.dll", Directory) < 0 ||
        swprintf_s(Resource, ARRAYSIZE(Resource), L"%ls\\assets\\message.txt", Directory) < 0 ||
        swprintf_s(Config, ARRAYSIZE(Config), L"%ls\\settings.ini", Directory) < 0 ||
        swprintf_s(Atomic, ARRAYSIZE(Atomic), L"%ls\\settings-atomic.ini", Directory) < 0 ||
        swprintf_s(Temp, ARRAYSIZE(Temp), L"%ls\\settings-atomic.tmp", Directory) < 0 ||
        swprintf_s(Replace, ARRAYSIZE(Replace), L"%ls\\settings-replaced.ini", Directory) < 0 ||
        swprintf_s(ReplaceTemp, ARRAYSIZE(ReplaceTemp), L"%ls\\settings-replaced.tmp", Directory) < 0 ||
        swprintf_s(Backup, ARRAYSIZE(Backup), L"%ls\\settings-replaced.bak", Directory) < 0)
        return 3;

    /* Import through the real PE loader, and prove where it found the DLL. */
    HMODULE Dll = GetModuleHandleW(L"ovl-fixture-sidecar.dll");
    Length = Dll ? GetModuleFileNameW(Dll, Loaded, ARRAYSIZE(Loaded)) : 0;
    BOOL Updated = argc == 3 && !strcmp(argv[2], "check-updated-dll");
    if (!Length || Length >= ARRAYSIZE(Loaded) || _wcsicmp(Loaded, DllPath) ||
        FixtureDllToken() != (Updated ? 0x64776173 : 0x64776172))
        return 4;
    if (!ReadExpected(Resource, "dwarfs asset"))
        return 5;
    if (Updated)
        return 0;
    if (argc == 4 && !strcmp(argv[2], "hold-dll"))
        return HoldFixtureDll(argv[3]) ? 0 : 14;
    if (argc == 4) {
        if (TestInterruptedSave(Directory, argv[2], argv[3]))
            return 0;
        fprintf(stderr, "Interrupted config save fixture failed: %s / Win32 %lu\n", argv[2], GetLastError());
        return 13;
    }
    if (!ReadExpected(Config, argv[1]))
        return 6;
    if (strcmp(argv[2], "-")) {
        if (!WriteConfig(Config, argv[2], TRUNCATE_EXISTING)) {
            fprintf(stderr, "Truncate config failed: Win32 %lu\n", GetLastError());
            return 7;
        }
        if (!ReadExpected(Config, argv[2])) {
            fprintf(stderr, "Truncated config did not read back the saved value\n");
            return 7;
        }
    }
    if (!ReadExpected(Atomic, argv[1]) || !ConfigPathMissing(Temp))
        return 8;
    if (strcmp(argv[2], "-") &&
        (!SaveConfigByRename(Atomic, Temp, argv[2]) || !ReadExpected(Atomic, argv[2]) ||
         !ConfigPathMissing(Temp))) {
        fprintf(stderr, "MoveFileExW config save failed: Win32 %lu\n", GetLastError());
        return 9;
    }
    if (!ReadExpected(Replace, argv[1]) || !ConfigPathMissing(ReplaceTemp))
        return 10;
    if (strcmp(argv[2], "-")) {
        if (!SaveConfigWithBackup(Replace, ReplaceTemp, Backup, argv[2]) ||
            !ReadExpected(Replace, argv[2]) || !ReadExpected(Backup, argv[1]) ||
            !ConfigPathMissing(ReplaceTemp)) {
            fprintf(stderr, "ReplaceFileW config save failed: Win32 %lu\n", GetLastError());
            return 11;
        }
    } else if (!strcmp(argv[1], "factory") ? !ConfigPathMissing(Backup) : !ReadExpected(Backup, "factory")) {
        return 12;
    }
    printf("Application fixture loaded adjacent DLL and resource, configuration=%s\n",
           strcmp(argv[2], "-") ? argv[2] : argv[1]);
    return 0;
}
