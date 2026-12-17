/* A small side-by-side DLL and client, built from the same fixture source. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifdef APP_LAUNCH_DLL
__declspec(dllexport) DWORD WINAPI FixturePluginVersion(void) {
  return 0x4F564C31;
}
#else
#include <stdio.h>
#include <process.h>
#include <wchar.h>

typedef DWORD (WINAPI *PLUGIN_VERSION)(void);
enum { AssetCount = 128, AssetBytes = 4096, MaxWorkers = 4 };
typedef struct {
  LONGLONG Open, Read, Close;
} PHASES;
typedef struct {
  PCWSTR Directory;
  HANDLE Start;
  unsigned First, Step;
  PHASES Ticks;
} RESOURCE_TASK;

static unsigned __stdcall ReadAssets(void *Argument) {
  RESOURCE_TASK *Task = Argument;
  BYTE Content[AssetBytes];
  WCHAR Path[1024];
  if (Task->Start && WaitForSingleObject(Task->Start, INFINITE) != WAIT_OBJECT_0)
    return 1;
  for (unsigned i = Task->First; i < AssetCount; i += Task->Step) {
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\assets\\themes\\t%02u\\locale-en\\data%03u.bin",
                   Task->Directory, i / 16, i) < 0)
      return 2;
    LARGE_INTEGER A, B, C, D;
    QueryPerformanceCounter(&A);
    HANDLE File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    QueryPerformanceCounter(&B);
    if (File == INVALID_HANDLE_VALUE) {
      fwprintf(stderr, L"Resource open failed: %ls (%lu)\n", Path, GetLastError());
      return 3;
    }
    DWORD Count = 0;
    BOOL Good = ReadFile(File, Content, sizeof Content, &Count, NULL);
    QueryPerformanceCounter(&C);
    BOOL Closed = CloseHandle(File);
    QueryPerformanceCounter(&D);
    if (!Good || !Closed || Count != sizeof Content || Content[0] != (BYTE)i ||
        Content[AssetBytes - 1] != (BYTE)(255 - i))
      return 4;
    Task->Ticks.Open += B.QuadPart - A.QuadPart;
    Task->Ticks.Read += C.QuadPart - B.QuadPart;
    Task->Ticks.Close += D.QuadPart - C.QuadPart;
  }
  return 0;
}

static BOOL LoadResources(PCWSTR Directory, unsigned Count, PHASES *Ticks) {
  RESOURCE_TASK Tasks[MaxWorkers] = {0};
  HANDLE Threads[MaxWorkers] = {0};
  HANDLE Start = Count > 1 ? CreateEventW(NULL, TRUE, FALSE, NULL) : NULL;
  if (Count > 1 && !Start)
    return FALSE;
  unsigned Created = 0;
  BOOL Good = TRUE;
  for (unsigned i = 0; i < Count; ++i) {
    Tasks[i].Directory = Directory;
    Tasks[i].Start = Start;
    Tasks[i].First = i;
    Tasks[i].Step = Count;
    if (Count == 1) {
      Good = ReadAssets(&Tasks[i]) == 0;
      Created = 1;
    } else {
      Threads[i] = (HANDLE)_beginthreadex(NULL, 0, ReadAssets, &Tasks[i], 0, NULL);
      if (!Threads[i]) {
        Good = FALSE;
        break;
      }
      ++Created;
    }
  }
  if (Start)
    SetEvent(Start);
  for (unsigned i = 0; i < Created; ++i) {
    if (Threads[i]) {
      DWORD Code = 1;
      if (WaitForSingleObject(Threads[i], INFINITE) != WAIT_OBJECT_0 ||
          !GetExitCodeThread(Threads[i], &Code) || Code != 0)
        Good = FALSE;
      CloseHandle(Threads[i]);
    }
    Ticks->Open += Tasks[i].Ticks.Open;
    Ticks->Read += Tasks[i].Ticks.Read;
    Ticks->Close += Tasks[i].Ticks.Close;
  }
  if (Start)
    CloseHandle(Start);
  return Good;
}

int wmain(int argc, WCHAR **argv) {
  if (argc != 2)
    return 1;
  unsigned Workers = !wcscmp(argv[1], L"full") ? 1 :
                     !wcscmp(argv[1], L"parallel") ? MaxWorkers : 0;
  if (!Workers && wcscmp(argv[1], L"dll-only"))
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
  PHASES Ticks = {0};
  BOOL Valid = Version && Version() == 0x4F564C31 &&
               QueryPerformanceCounter(&LibraryReady) &&
               (!Workers || LoadResources(Directory, Workers, &Ticks)) && QueryPerformanceCounter(&End);
  FreeLibrary(Library);
  if (!Valid)
    return 5;
  printf("%lld,%lld,%lld,%lld,%lld\n", (LibraryReady.QuadPart - Start.QuadPart) * 1000000 / Frequency.QuadPart,
         (End.QuadPart - LibraryReady.QuadPart) * 1000000 / Frequency.QuadPart,
         Ticks.Open * 1000000 / Frequency.QuadPart, Ticks.Read * 1000000 / Frequency.QuadPart,
         Ticks.Close * 1000000 / Frequency.QuadPart);
  return 0;
}
#endif
