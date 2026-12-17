/* A small side-by-side DLL and client, built from the same fixture source. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifdef APP_LAUNCH_DLL
__declspec(dllexport) DWORD WINAPI FixturePluginVersion(void) {
  return 0x4F564C31;
}
#else
#include <stdio.h>
#include <wchar.h>

typedef DWORD (WINAPI *PLUGIN_VERSION)(void);
enum { AssetCount = 128, AssetBytes = 4096 };

static BOOL ReadAssets(PCWSTR Directory) {
  BYTE Content[AssetBytes];
  WCHAR Path[1024];
  for (unsigned i = 0; i < AssetCount; ++i) {
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\assets\\themes\\t%02u\\locale-en\\data%03u.bin",
                   Directory, i / 16, i) < 0)
      return FALSE;
    HANDLE File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE) {
      fwprintf(stderr, L"Resource open failed: %ls (%lu)\n", Path, GetLastError());
      return FALSE;
    }
    DWORD Count = 0;
    BOOL Good = ReadFile(File, Content, sizeof Content, &Count, NULL) &&
                Count == sizeof Content && Content[0] == (BYTE)i &&
                Content[AssetBytes - 1] == (BYTE)(255 - i);
    if (!CloseHandle(File) || !Good)
      return FALSE;
  }
  return TRUE;
}

int wmain(int argc, WCHAR **argv) {
  BOOL Full = argc == 2 && wcscmp(argv[1], L"full") == 0;
  if (!Full && (argc != 2 || wcscmp(argv[1], L"dll-only") != 0))
    return 1;
  LARGE_INTEGER Frequency, Start, LibraryReady, End;
  if (!QueryPerformanceFrequency(&Frequency) || !QueryPerformanceCounter(&Start))
    return 2;

  WCHAR Directory[1024], Path[1024];
  DWORD Count = GetModuleFileNameW(NULL, Directory, ARRAYSIZE(Directory));
  if (!Count || Count >= ARRAYSIZE(Directory))
    return 3;
  PWSTR Separator = wcsrchr(Directory, L'\\');
  if (!Separator)
    return 3;
  *Separator = 0;
  if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\fixture-plugin.dll", Directory) < 0)
    return 3;
  HMODULE Library = LoadLibraryExW(Path, NULL,
                                   LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!Library) {
    fwprintf(stderr, L"Side-by-side DLL load failed: %lu\n", GetLastError());
    return 4;
  }
  PLUGIN_VERSION Version = (PLUGIN_VERSION)GetProcAddress(Library, "FixturePluginVersion");
  BOOL Valid = Version && Version() == 0x4F564C31 &&
               QueryPerformanceCounter(&LibraryReady) &&
               (!Full || ReadAssets(Directory)) && QueryPerformanceCounter(&End);
  FreeLibrary(Library);
  if (!Valid)
    return 5;
  printf("%lld,%lld\n", (LibraryReady.QuadPart - Start.QuadPart) * 1000000 / Frequency.QuadPart,
         (End.QuadPart - LibraryReady.QuadPart) * 1000000 / Frequency.QuadPart);
  return 0;
}
#endif
