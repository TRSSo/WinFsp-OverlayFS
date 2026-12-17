#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

enum { FILE_COUNT = 2048, DEEP_COUNT = 512, COPY_COUNT = 64, STREAM_BLOCKS = 16,
       STREAM_BLOCK_BYTES = 1024 * 1024 };
static BYTE StreamBuffer[STREAM_BLOCK_BYTES];
static const DWORD Share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

static PCWSTR DepthRoot(PCWSTR Mode) {
  if (!wcscmp(Mode, L"depth2")) return L"files";
  if (!wcscmp(Mode, L"depth3")) return L"depth3\\a";
  if (!wcscmp(Mode, L"depth4")) return L"depth4\\a\\b";
  return NULL;
}

static BOOL ReadSmallFiles(PCWSTR Mode, unsigned Round) {
  BOOL Startup = !wcscmp(Mode, L"startup");
  BOOL Missing = !wcscmp(Mode, L"missing");
  BOOL Deep = Missing || !wcscmp(Mode, L"deep");
  BOOL DeepCopy = !wcscmp(Mode, L"copy-deep");
  BOOL Copy = DeepCopy || !wcscmp(Mode, L"copy-up");
  BOOL Upper = !wcscmp(Mode, L"upper-only") || !wcscmp(Mode, L"upper-shadow");
  PCWSTR Depth = DepthRoot(Mode);
  BOOL RootLevel = !wcscmp(Mode, L"depth0"), OneParent = !wcscmp(Mode, L"depth1");
  unsigned Count = Startup ? 32 : (Deep || Upper || Depth || RootLevel || OneParent) ? DEEP_COUNT : Copy ? COPY_COUNT : FILE_COUNT;
  for (unsigned i = 0; i < Count; ++i) {
    unsigned Index = Startup ? i * (FILE_COUNT / Count) : i;
    WCHAR Path[96];
    if (RootLevel)
      swprintf_s(Path, ARRAYSIZE(Path), L"root%04u.txt", Index);
    else if (OneParent)
      swprintf_s(Path, ARRAYSIZE(Path), L"shallow\\f%04u.txt", Index);
    else if (Deep)
      swprintf_s(Path, ARRAYSIZE(Path), L"deep\\a\\b\\c\\d%02u\\%lc%04u.txt",
                 Index / 64, Missing ? L'm' : L'f', Index);
    else if (Copy)
      swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\r%02u\\f%04u.txt",
                 DeepCopy ? L"copy-deep\\a\\b\\c\\d\\e" : L"copy", Round, Index);
    else if (Depth)
      swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\d%02u\\f%04u.txt", Depth, Index / 64, Index);
    else if (Upper)
      swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\d%02u\\f%04u.txt", Mode, Index / 64, Index);
    else
      swprintf_s(Path, ARRAYSIZE(Path), L"files\\d%02u\\f%04u.txt", Index / 64, Index);

    HANDLE File = CreateFileW(Path, GENERIC_READ | (Copy ? GENERIC_WRITE : 0),
                             Share, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE) {
      DWORD Error = GetLastError();
      if (Missing && Error == ERROR_FILE_NOT_FOUND)
        continue;
      fwprintf(stderr, L"Cannot open %ls: %lu\n", Path, Error);
      return FALSE;
    }
    BYTE Buffer[64];
    DWORD Done = 0;
    BOOL Ok = !Missing && ReadFile(File, Buffer, sizeof Buffer, &Done, NULL) &&
              Done == sizeof Buffer && Buffer[0] == (BYTE)(Upper ? Index ^ 0x80 : Index) &&
              Buffer[63] == (BYTE)(Index / 64);
    if (Ok && Copy) {
      const BYTE Marker = 0xA5;
      Ok = WriteFile(File, &Marker, 1, &Done, NULL) && Done == 1;
    }
    if (!CloseHandle(File) || !Ok) {
      fwprintf(stderr, L"Unexpected contents or result in %ls\n", Path);
      return FALSE;
    }
  }
  return TRUE;
}

/* Match the 64 KiB and 1 MiB fixtures in mount.ps1. A write-open
   copies up first; test the upper file size before modifying its last byte. */
static BOOL CopyBoundaryFiles(unsigned Round) {
  static const DWORD Sizes[] = {0, 64 * 1024 - 1, 64 * 1024, 64 * 1024 + 1,
                                STREAM_BLOCK_BYTES - 1, STREAM_BLOCK_BYTES, STREAM_BLOCK_BYTES + 1};
  for (unsigned Group = 0; Group < ARRAYSIZE(Sizes); ++Group) {
    for (unsigned i = 0; i < 4; ++i) {
      WCHAR Path[64];
      swprintf_s(Path, ARRAYSIZE(Path), L"copy-boundary\\r%02u\\s%u-%u.bin", Round, Group, i);
      HANDLE File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, Share, NULL,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
      if (File == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"Cannot open %ls: %lu\n", Path, GetLastError());
        return FALSE;
      }
      LARGE_INTEGER Size;
      LARGE_INTEGER Position;
      Position.QuadPart = Sizes[Group] ? Sizes[Group] - 1 : 0;
      const BYTE Marker = 0xA5;
      DWORD Written = 0;
      BOOL Ok = GetFileSizeEx(File, &Size) && Size.QuadPart == Sizes[Group] &&
                SetFilePointerEx(File, Position, NULL, FILE_BEGIN) &&
                WriteFile(File, &Marker, 1, &Written, NULL) && Written == 1;
      if (!CloseHandle(File) || !Ok) {
        fwprintf(stderr, L"Invalid copy-up size or write result in %ls\n", Path);
        return FALSE;
      }
    }
  }
  return TRUE;
}

static BOOL EnumerateFiles(void) {
  for (unsigned Folder = 0; Folder < 32; ++Folder) {
    WCHAR Pattern[32];
    WIN32_FIND_DATAW Data;
    ULONGLONG Seen = 0;
    swprintf_s(Pattern, ARRAYSIZE(Pattern), L"files\\d%02u\\*.txt", Folder);
    HANDLE Find = FindFirstFileExW(Pattern, FindExInfoBasic, &Data,
                                  FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (Find == INVALID_HANDLE_VALUE)
      return FALSE;
    do {
      WCHAR *End;
      unsigned long Index = wcstoul(Data.cFileName + 1, &End, 10);
      WCHAR Expected[16];
      swprintf_s(Expected, ARRAYSIZE(Expected), L"f%04lu.txt", Index);
      if (End != Data.cFileName + 5 || _wcsicmp(Data.cFileName, Expected) ||
          Index / 64 != Folder || Data.nFileSizeHigh || Data.nFileSizeLow != 128 ||
          (Data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
          (Seen & (1ULL << (Index % 64)))) {
        FindClose(Find);
        return FALSE;
      }
      Seen |= 1ULL << (Index % 64);
    } while (FindNextFileW(Find, &Data));
    DWORD Error = GetLastError();
    FindClose(Find);
    if (Error != ERROR_NO_MORE_FILES || Seen != ~0ULL)
      return FALSE;
  }
  return TRUE;
}

/* Exercise a single large snapshot, including continuation and filtering. */
static BOOL EnumerateLarge(BOOL Merged) {
  enum { Base = 8192, Added = 1024 };
  BYTE Seen[Base + Added] = {0};
  WIN32_FIND_DATAW Data;
  PCWSTR Pattern = Merged ? L"enum-merged\\*" : L"enum-upper\\*";
  HANDLE Find = FindFirstFileExW(Pattern, FindExInfoBasic, &Data,
                                FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
  if (Find == INVALID_HANDLE_VALUE)
    return FALSE;
  unsigned Count = 0;
  do {
    PCWSTR Name = Data.cFileName;
    if (!wcscmp(Name, L".") || !wcscmp(Name, L".."))
      continue;
    if (wcslen(Name) != 10 || _wcsicmp(Name + 6, L".bin") ||
        (Name[0] != L'f' && Name[0] != L'u')) {
      FindClose(Find);
      return FALSE;
    }
    unsigned Index = 0;
    for (unsigned j = 1; j < 6; ++j) {
      if (Name[j] < L'0' || Name[j] > L'9') {
        FindClose(Find);
        return FALSE;
      }
      Index = Index * 10 + Name[j] - L'0';
    }
    BOOL Extra = Name[0] == L'u';
    if ((Extra && (!Merged || Index >= Added)) ||
        (!Extra && (Index >= Base || (Merged && Index % 8 == 1)))) {
      FindClose(Find);
      return FALSE;
    }
    DWORD Expected = !Merged || Extra || !(Index % 2) ? 256 : 128;
    unsigned Slot = Extra ? Base + Index : Index;
    if (Seen[Slot] || Data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ||
        Data.nFileSizeHigh || Data.nFileSizeLow != Expected) {
      FindClose(Find);
      return FALSE;
    }
    Seen[Slot] = 1;
    ++Count;
  } while (FindNextFileW(Find, &Data));
  DWORD Error = GetLastError();
  FindClose(Find);
  return Error == ERROR_NO_MORE_FILES && Count == Base;
}

static BOOL ReadSequential(void) {
  HANDLE File = CreateFileW(L"sequential.bin", GENERIC_READ, Share, NULL, OPEN_EXISTING,
                            FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL Ok = TRUE;
  for (unsigned i = 0; i < STREAM_BLOCKS && Ok; ++i) {
    DWORD Done = 0;
    Ok = ReadFile(File, StreamBuffer, sizeof StreamBuffer, &Done, NULL) &&
         Done == sizeof StreamBuffer && StreamBuffer[0] == (BYTE)i &&
         StreamBuffer[STREAM_BLOCK_BYTES - 1] == (BYTE)(255 - i);
  }
  return CloseHandle(File) && Ok;
}

int wmain(int argc, WCHAR **argv) {
  if (argc < 2 || argc > 3)
    return 2;
  PCWSTR Mode = argv[1];
  BOOL Boundary = !wcscmp(Mode, L"copy-boundary");
  BOOL Copy = Boundary || !wcscmp(Mode, L"copy-up") || !wcscmp(Mode, L"copy-deep");
  if (argc != (Copy ? 3 : 2))
    return 2;
  unsigned Round = 0;
  if (Copy) {
    WCHAR *End;
    unsigned long Number = wcstoul(argv[2], &End, 10);
    if (End == argv[2] || *End || Number > 5)
      return 2;
    Round = (unsigned)Number;
  }
  BOOL Stream = !wcscmp(Mode, L"sequential");
  BOOL Enum = !wcscmp(Mode, L"enumerate");
  BOOL DirUpper = !wcscmp(Mode, L"enum-upper");
  BOOL DirMerged = !wcscmp(Mode, L"enum-merged");
  BOOL Startup = !wcscmp(Mode, L"startup");
  if (!(Stream || Enum || DirUpper || DirMerged || Startup || Copy || !wcscmp(Mode, L"batch") ||
        DepthRoot(Mode) || !wcscmp(Mode, L"depth0") || !wcscmp(Mode, L"depth1") || !wcscmp(Mode, L"deep") || !wcscmp(Mode, L"missing") ||
        !wcscmp(Mode, L"upper-only") || !wcscmp(Mode, L"upper-shadow")))
    return 2;
  LARGE_INTEGER Frequency, Start, End;
  if (!QueryPerformanceFrequency(&Frequency) || !QueryPerformanceCounter(&Start))
    return 3;
  BOOL Ok = (DirUpper || DirMerged) ? EnumerateLarge(DirMerged) :
            Boundary ? CopyBoundaryFiles(Round) :
            Stream ? ReadSequential() : Enum ? EnumerateFiles() : ReadSmallFiles(Mode, Round);
  if (!QueryPerformanceCounter(&End))
    return 6;
  if (!Ok) {
    fwprintf(stderr, L"Workload validation failed: %ls\n", Mode);
    return 5;
  }
  if (!Startup)
    printf("%lld\n", (End.QuadPart - Start.QuadPart) * 1000000 / Frequency.QuadPart);
  return 0;
}
