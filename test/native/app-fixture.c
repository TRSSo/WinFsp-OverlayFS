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

static BOOL ReplaceConfig(PCWSTR Path, const char *Value) {
    HANDLE File = CreateFileW(Path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE)
        return FALSE;
    DWORD Length = (DWORD)strlen(Value), Count;
    BOOL Ok = WriteFile(File, Value, Length, &Count, NULL) && Count == Length &&
              FlushFileBuffers(File);
    CloseHandle(File);
    return Ok;
}

int main(int argc, char **argv) {
    WCHAR Directory[MAX_PATH], DllPath[MAX_PATH], Loaded[MAX_PATH];
    WCHAR Resource[MAX_PATH], Config[MAX_PATH];
    DWORD Length = GetModuleFileNameW(NULL, Directory, ARRAYSIZE(Directory));
    if (argc != 3 || !Length || Length >= ARRAYSIZE(Directory))
        return 1;
    PWSTR Slash = wcsrchr(Directory, L'\\');
    if (!Slash)
        return 2;
    *Slash = 0;
    if (swprintf_s(DllPath, ARRAYSIZE(DllPath), L"%ls\\ovl-fixture-sidecar.dll", Directory) < 0 ||
        swprintf_s(Resource, ARRAYSIZE(Resource), L"%ls\\assets\\message.txt", Directory) < 0 ||
        swprintf_s(Config, ARRAYSIZE(Config), L"%ls\\settings.ini", Directory) < 0)
        return 3;

    /* Import through the real PE loader, and prove where it found the DLL. */
    HMODULE Dll = GetModuleHandleW(L"ovl-fixture-sidecar.dll");
    Length = Dll ? GetModuleFileNameW(Dll, Loaded, ARRAYSIZE(Loaded)) : 0;
    if (!Length || Length >= ARRAYSIZE(Loaded) || _wcsicmp(Loaded, DllPath) ||
        FixtureDllToken() != 0x64776172)
        return 4;
    if (!ReadExpected(Resource, "dwarfs asset"))
        return 5;
    if (!ReadExpected(Config, argv[1]))
        return 6;
    if (strcmp(argv[2], "-") && (!ReplaceConfig(Config, argv[2]) || !ReadExpected(Config, argv[2])))
        return 7;
    printf("Application fixture loaded adjacent DLL and resource, configuration=%s\n",
           strcmp(argv[2], "-") ? argv[2] : argv[1]);
    return 0;
}
