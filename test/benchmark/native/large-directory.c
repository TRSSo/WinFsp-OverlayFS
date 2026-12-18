#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <wchar.h>

enum { LowerCount = 100000, Shadowed = 6250, MergedCount = LowerCount + Shadowed };
static BYTE Seen[MergedCount];

static PCWSTR Suffix(unsigned Id, BOOL Mixed) {
  return Mixed && Id % 4 == 0 ? L"-abcd\u00e9fghijklmnopqrstuvwx\u03c9z.dat"
                             : L"-abcdefghijklmnopqrstuvwxyz.dat";
}

static int Seed(PCWSTR Directory, BOOL Upper, BOOL Mixed) {
  WCHAR Path[1024];
  unsigned Count = Upper ? 2 * Shadowed : LowerCount;
  for (unsigned I = 0; I < Count; ++I) {
    unsigned Id = Upper && I >= Shadowed ? LowerCount + I - Shadowed : I;
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\%ls-%06u%ls",
                   Directory, Upper ? L"ENTRY" : L"entry", Id, Suffix(Id, Mixed)) < 0)
      return 2;
    HANDLE H = CreateFileW(Path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (H == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "Large directory seed %u: Win32 %lu\n", I, GetLastError());
      return 3;
    }
    CloseHandle(H);
  }
  return 0;
}

static int Enumerate(PCWSTR Directory, BOOL Merged, BOOL Mixed, BOOL FuseFixture) {
  WCHAR Path[1024];
  if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\*", Directory) < 0)
    return 4;
  unsigned Limit = Merged ? MergedCount : LowerCount, Count = 0;
  WIN32_FIND_DATAW Entry;
  LARGE_INTEGER Frequency, Start, First, End;
  QueryPerformanceFrequency(&Frequency);
  QueryPerformanceCounter(&Start);
  HANDLE Search = FindFirstFileExW(Path, FindExInfoBasic, &Entry, FindExSearchNameMatch, NULL, 0);
  if (Search == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Large directory open: Win32 %lu\n", GetLastError());
    return 5;
  }
  BOOL More = TRUE, NamesOk = TRUE;
  while (More) {
    const WCHAR *Name = Entry.cFileName;
    if (wcscmp(Name, L".") && wcscmp(Name, L"..")) {
      if (!Count)
        QueryPerformanceCounter(&First);
      unsigned Id = 0;
      if (_wcsnicmp(Name, L"entry-", 6)) {
        NamesOk = FALSE;
        break;
      }
      for (unsigned I = 6; I < 12; ++I) {
        unsigned Digit = (unsigned)(Name[I] - L'0');
        if (Digit > 9) {
          NamesOk = FALSE;
          break;
        }
        Id = Id * 10 + Digit;
      }
      PCWSTR Prefix = Merged && (Id < Shadowed || Id >= LowerCount) ? L"ENTRY-" : L"entry-";
      if (!NamesOk || Id >= Limit || Seen[Id] || wcsncmp(Name, Prefix, 6) ||
          wcscmp(Name + 12, Suffix(Id, Mixed)) ||
          (FuseFixture && (Entry.nFileSizeHigh || Entry.nFileSizeLow != 31u + Id % 127u))) {
        NamesOk = FALSE;
        break;
      }
      Seen[Id] = 1;
      ++Count;
    }
    More = FindNextFileW(Search, &Entry);
  }
  DWORD Error = More ? ERROR_INVALID_DATA : GetLastError();
  QueryPerformanceCounter(&End);
  FindClose(Search);
  if (!NamesOk || Error != ERROR_NO_MORE_FILES || Count != Limit) {
    fwprintf(stderr, L"Large directory mismatch: got=%u expected=%u Win32=%lu last=%ls\n",
             Count, Limit, Error, Entry.cFileName);
    return 6;
  }
  printf("entries,first_ms,full_ms\n%u,%.3f,%.3f\n", Count,
         1000.0 * (First.QuadPart - Start.QuadPart) / Frequency.QuadPart,
         1000.0 * (End.QuadPart - Start.QuadPart) / Frequency.QuadPart);
  return 0;
}

/* Use a single '?' inside a known name, so the wildcard and the literal
   have exactly the same visible match. Validate completion and misses too. */
static int QueryPatterns(PCWSTR Directory) {
  static const struct {
    PCWSTR Label, Tail, Expected;
  } Cases[] = {
    {L"exact-hit", L"entry-099999-abcdefghijklmnopqrstuvwxyz.dat", L"entry-099999-abcdefghijklmnopqrstuvwxyz.dat"},
    {L"wildcard-hit", L"entry-099999-?bcdefghijklmnopqrstuvwxyz.dat", L"entry-099999-abcdefghijklmnopqrstuvwxyz.dat"},
    {L"exact-miss", L"entry-999999-abcdefghijklmnopqrstuvwxyz.dat", NULL},
    {L"wildcard-miss", L"entry-999999-?bcdefghijklmnopqrstuvwxyz.dat", NULL},
  };
  WCHAR Path[1024];
  LARGE_INTEGER Frequency;
  QueryPerformanceFrequency(&Frequency);
  puts("pattern,search_ms");
  for (unsigned I = 0; I < ARRAYSIZE(Cases); ++I) {
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\%ls", Directory, Cases[I].Tail) < 0)
      return 7;
    WIN32_FIND_DATAW Entry;
    LARGE_INTEGER Start, End;
    QueryPerformanceCounter(&Start);
    HANDLE Search = FindFirstFileExW(Path, FindExInfoBasic, &Entry,
                                    FindExSearchNameMatch, NULL, 0);
    DWORD Error = Search == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    QueryPerformanceCounter(&End);
    if (Search == INVALID_HANDLE_VALUE) {
      if (Cases[I].Expected || (Error != ERROR_FILE_NOT_FOUND && Error != ERROR_NO_MORE_FILES)) {
        fwprintf(stderr, L"Directory search %ls did not open: Win32=%lu expected=%ls\n",
                 Cases[I].Label, Error, Cases[I].Expected ? Cases[I].Expected : L"(no match)");
        return 8;
      }
    } else {
      BOOL NameOk = Cases[I].Expected && !wcscmp(Entry.cFileName, Cases[I].Expected);
      if (!NameOk)
        fwprintf(stderr, L"Directory search %ls first=%ls expected=%ls\n",
                 Cases[I].Label, Entry.cFileName, Cases[I].Expected ? Cases[I].Expected : L"(no match)");
      BOOL More = FindNextFileW(Search, &Entry);
      DWORD NextError = More ? ERROR_SUCCESS : GetLastError();
      if (More || NextError != ERROR_NO_MORE_FILES)
        fwprintf(stderr, L"Directory search %ls next=%ls Win32=%lu\n",
                 Cases[I].Label, More ? Entry.cFileName : L"(no match)", NextError);
      FindClose(Search);
      if (!NameOk || More || NextError != ERROR_NO_MORE_FILES)
        return 8;
    }
    printf("%ls,%.3f\n", Cases[I].Label,
           1000.0 * (End.QuadPart - Start.QuadPart) / Frequency.QuadPart);
  }
  return 0;
}

/* Untimed controls: compare the exact NT query used by OverlayFS with the
   Win32 caller path, against both spellings, on each backing and overlay. */
typedef NTSTATUS (NTAPI *QUERY_EXACT_FN)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
    PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN,
    PUNICODE_STRING, BOOLEAN);

static int ProbeExactSpelling(PCWSTR Directory) {
  static WCHAR Names[][64] = {
    L"entry-099999-abcdefghijklmnopqrstuvwxyz.dat",
    L"ENTRY-099999-ABCDEFGHIJKLMNOPQRSTUVWXYZ.DAT",
  };
  QUERY_EXACT_FN Query = (QUERY_EXACT_FN)GetProcAddress(
      GetModuleHandleW(L"ntdll.dll"), "NtQueryDirectoryFile");
  if (!Query)
    return 9;
  for (unsigned I = 0; I < ARRAYSIZE(Names); ++I) {
    for (unsigned K = 0; K < 2; ++K) {
      HANDLE H = CreateFileW(Directory, FILE_LIST_DIRECTORY | SYNCHRONIZE,
          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
      if (H == INVALID_HANDLE_VALUE) {
        printf("native-open win32=%lu\n", GetLastError());
        return 9;
      }
      DWORD Header = K ? FIELD_OFFSET(FILE_FULL_DIR_INFO, FileName)
                       : FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName);
      UINT64 Buffer[128] = {0};
      USHORT Bytes = (USHORT)(wcslen(Names[I]) * sizeof(WCHAR));
      UNICODE_STRING Exact = {Bytes, (USHORT)(Bytes + sizeof(WCHAR)), Names[I]};
      IO_STATUS_BLOCK Io = {0};
      unsigned Class = K ? 2 : 37;
      NTSTATUS Status = Query(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
          (FILE_INFORMATION_CLASS)Class, TRUE, &Exact, TRUE);
      CloseHandle(H);
      if (Status >= 0 && Io.Information >= Header) {
        DWORD Length = ((FILE_FULL_DIR_INFO *)Buffer)->FileNameLength;
        if (!Length || Length % sizeof(WCHAR) || Length > Io.Information - Header ||
            Length > sizeof Buffer - Header)
          return 9;
        printf("native class=%u pattern=%ls name=%.*ls\n", Class, Names[I],
            (int)(Length / sizeof(WCHAR)), (WCHAR *)((BYTE *)Buffer + Header));
      } else {
        printf("native class=%u pattern=%ls status=0x%08lX\n", Class, Names[I], (ULONG)Status);
      }
    }
    WCHAR Path[1024];
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\%ls", Directory, Names[I]) < 0)
      return 9;
    WIN32_FIND_DATAW Entry;
    HANDLE H = FindFirstFileExW(Path, FindExInfoBasic, &Entry, FindExSearchNameMatch, NULL, 0);
    if (H == INVALID_HANDLE_VALUE)
      printf("win32 pattern=%ls error=%lu\n", Names[I], GetLastError());
    else {
      printf("win32 pattern=%ls name=%ls\n", Names[I], Entry.cFileName);
      FindClose(H);
    }
  }
  return 0;
}

int wmain(int argc, WCHAR **argv) {
  if (argc != 3)
    return 1;
  if (!wcscmp(argv[1], L"exact-spelling"))
    return ProbeExactSpelling(argv[2]);
  if (!wcscmp(argv[1], L"patterns"))
    return QueryPatterns(argv[2]);
  if (!wcscmp(argv[1], L"seed"))
    return Seed(argv[2], FALSE, FALSE);
  if (!wcscmp(argv[1], L"seed-upper"))
    return Seed(argv[2], TRUE, FALSE);
  if (!wcscmp(argv[1], L"single"))
    return Enumerate(argv[2], FALSE, FALSE, FALSE);
  if (!wcscmp(argv[1], L"seed-mixed"))
    return Seed(argv[2], FALSE, TRUE);
  if (!wcscmp(argv[1], L"single-mixed"))
    return Enumerate(argv[2], FALSE, TRUE, FALSE);
  if (!wcscmp(argv[1], L"fuse-fixture"))
    return Enumerate(argv[2], FALSE, FALSE, TRUE);
  if (!wcscmp(argv[1], L"merged"))
    return Enumerate(argv[2], TRUE, FALSE, FALSE);
  return 1;
}
