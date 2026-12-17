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

static HANDLE OpenResource(PCWSTR Path, PHASES *Ticks) {
  LARGE_INTEGER A, B;
  QueryPerformanceCounter(&A);
  HANDLE File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD Error = File == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  QueryPerformanceCounter(&B);
  Ticks->Open += B.QuadPart - A.QuadPart;
  if (File == INVALID_HANDLE_VALUE)
    fwprintf(stderr, L"Resource open failed: %ls (%lu)\n", Path, Error);
  return File;
}

static BOOL ReadResource(HANDLE File, unsigned Index, PHASES *Ticks) {
  BYTE Content[AssetBytes];
  DWORD Count = 0;
  LARGE_INTEGER A, B;
  QueryPerformanceCounter(&A);
  BOOL Read = ReadFile(File, Content, sizeof Content, &Count, NULL);
  QueryPerformanceCounter(&B);
  Ticks->Read += B.QuadPart - A.QuadPart;
  return Read && Count == sizeof Content && Content[0] == (BYTE)Index &&
         Content[AssetBytes - 1] == (BYTE)(255 - Index);
}

static BOOL CloseResource(HANDLE File, PHASES *Ticks) {
  LARGE_INTEGER A, B;
  QueryPerformanceCounter(&A);
  BOOL Closed = CloseHandle(File);
  QueryPerformanceCounter(&B);
  Ticks->Close += B.QuadPart - A.QuadPart;
  return Closed;
}

static unsigned __stdcall ReadAssets(void *Argument) {
  RESOURCE_TASK *Task = Argument;
  WCHAR Path[1024];
  if (Task->Start && WaitForSingleObject(Task->Start, INFINITE) != WAIT_OBJECT_0)
    return 1;
  for (unsigned i = Task->First; i < AssetCount; i += Task->Step) {
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\assets\\themes\\t%02u\\locale-en\\data%03u.bin",
                   Task->Directory, i / 16, i) < 0)
      return 2;
    HANDLE File = OpenResource(Path, &Task->Ticks);
    if (File == INVALID_HANDLE_VALUE)
      return 3;
    BOOL Good = ReadResource(File, i, &Task->Ticks);
    if (!CloseResource(File, &Task->Ticks) || !Good)
      return 4;
  }
  return 0;
}

/* Fixed-size records have an implicit index; all three layouts serve the
   same assets in the same order. Keep the containers equally deep. */
static BOOL LoadBundles(PCWSTR Directory, unsigned BundleCount, PHASES *Ticks) {
  WCHAR Path[1024];
  const unsigned PerBundle = AssetCount / BundleCount;
  PCWSTR Leaf = BundleCount == 1 ? L"all.pack" : L"theme.pack";
  for (unsigned Bundle = 0; Bundle < BundleCount; ++Bundle) {
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\assets\\themes\\t%02u\\locale-en\\%ls",
                   Directory, Bundle, Leaf) < 0)
      return FALSE;
    HANDLE File = OpenResource(Path, Ticks);
    if (File == INVALID_HANDLE_VALUE)
      return FALSE;
    LARGE_INTEGER Size;
    BOOL Good = GetFileSizeEx(File, &Size) && Size.QuadPart == PerBundle * AssetBytes;
    for (unsigned i = 0; Good && i < PerBundle; ++i)
      Good = ReadResource(File, Bundle * PerBundle + i, Ticks);
    if (!CloseResource(File, Ticks) || !Good)
      return FALSE;
  }
  return TRUE;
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
  unsigned Bundles = !wcscmp(argv[1], L"packed") ? 1 :
                     !wcscmp(argv[1], L"shards") ? 8 : 0;
  if (!Workers && !Bundles && wcscmp(argv[1], L"dll-only"))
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
               (!Workers || LoadResources(Directory, Workers, &Ticks)) &&
               (!Bundles || LoadBundles(Directory, Bundles, &Ticks)) && QueryPerformanceCounter(&End);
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
