/* Benchmark only: compare held-handle metadata without changing OverlayFS. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef NTSTATUS (NTAPI *QueryInfoFn)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                     FILE_INFORMATION_CLASS);
static QueryInfoFn NtQuery;

typedef struct {
  FILE_BASIC_INFO Basic;
  struct { LARGE_INTEGER Allocation, Eof; ULONG Links; BOOLEAN DeletePending, Directory; } Standard;
  LARGE_INTEGER Index;
  ULONG Ea, Access;
  LARGE_INTEGER Position;
  ULONG Mode, Alignment, NameBytes;
  WCHAR Name[1024];
} ALL_INFO;
C_ASSERT(FIELD_OFFSET(ALL_INFO, Name) == 100);

typedef struct {
  UINT64 Size, Allocation, Id, Created, Accessed, Written, Changed;
  DWORD Attributes, Tag, Ea;
} SNAPSHOT;

typedef enum { Legacy, All, Stat, ApiCount } API;
static const char *ApiNames[] = {"existing", "file-all", "file-stat"};
enum { Samples = 5, Iterations = 256 };

static NTSTATUS Query(HANDLE File, int Class, PVOID Data, ULONG Size, ULONG_PTR *Written) {
  IO_STATUS_BLOCK Io = {0};
  NTSTATUS Status = NtQuery(File, &Io, Data, Size, (FILE_INFORMATION_CLASS)Class);
  *Written = Io.Information;
  return Status;
}

static DWORD QueryEa(HANDLE File) {
  DWORD Size = 0;
  ULONG_PTR Written;
  NTSTATUS Status = Query(File, 7, &Size, sizeof Size, &Written);
  return Status == 0 && Written >= sizeof Size && Size > sizeof(ULONG) ? Size - sizeof(ULONG) : 0;
}

static BOOL QueryTag(HANDLE File, SNAPSHOT *S, ULONG *Error) {
  FILE_ATTRIBUTE_TAG_INFO Tag;
  if (!GetFileInformationByHandleEx(File, FileAttributeTagInfo, &Tag, sizeof Tag)) {
    *Error = GetLastError();
    return FALSE;
  }
  S->Tag = Tag.ReparseTag;
  return TRUE;
}

static UINT64 FileTime64(FILETIME T) {
  return ((UINT64)T.dwHighDateTime << 32) | T.dwLowDateTime;
}

static void SetSize(SNAPSHOT *S, UINT64 Size, LONGLONG NativeAllocation) {
  S->Size = Size;
  S->Allocation = (Size + 4095) & ~(UINT64)4095;
  if (!(S->Attributes & FILE_ATTRIBUTE_DIRECTORY) &&
      NativeAllocation >= 0 && (UINT64)NativeAllocation >= Size)
    S->Allocation = NativeAllocation;
}

static BOOL ReadMetadata(API Api, HANDLE File, SNAPSHOT *S, ULONG *Error) {
  *Error = 0;
  ZeroMemory(S, sizeof *S);
  if (Api == Legacy) {
    BY_HANDLE_FILE_INFORMATION ByHandle;
    if (!GetFileInformationByHandle(File, &ByHandle)) {
      *Error = GetLastError();
      return FALSE;
    }
    S->Attributes = ByHandle.dwFileAttributes;
    if ((S->Attributes & FILE_ATTRIBUTE_REPARSE_POINT) && !QueryTag(File, S, Error))
      return FALSE;
    S->Id = ((UINT64)ByHandle.nFileIndexHigh << 32) | ByHandle.nFileIndexLow;
    S->Created = FileTime64(ByHandle.ftCreationTime);
    S->Accessed = FileTime64(ByHandle.ftLastAccessTime);
    S->Written = FileTime64(ByHandle.ftLastWriteTime);
    FILE_BASIC_INFO Basic;
    S->Changed = GetFileInformationByHandleEx(File, FileBasicInfo, &Basic, sizeof Basic) ?
        (UINT64)Basic.ChangeTime.QuadPart : S->Written;
    if (!(S->Attributes & FILE_ATTRIBUTE_REPARSE_POINT))
      S->Ea = QueryEa(File);
    FILE_STANDARD_INFO Standard;
    LONGLONG Alloc = -1;
    if (!(S->Attributes & FILE_ATTRIBUTE_DIRECTORY) &&
        GetFileInformationByHandleEx(File, FileStandardInfo, &Standard, sizeof Standard))
      Alloc = Standard.AllocationSize.QuadPart;
    SetSize(S, ((UINT64)ByHandle.nFileSizeHigh << 32) | ByHandle.nFileSizeLow, Alloc);
  } else if (Api == All) {
    ALL_INFO Info;
    ULONG_PTR Written;
    NTSTATUS Status = Query(File, 18, &Info, sizeof Info, &Written);
    if (Status != 0 || Written < FIELD_OFFSET(ALL_INFO, Name)) {
      *Error = Status ? (ULONG)Status : ERROR_INVALID_DATA;
      return FALSE;
    }
    S->Attributes = Info.Basic.FileAttributes;
    S->Id = Info.Index.QuadPart;
    S->Created = Info.Basic.CreationTime.QuadPart;
    S->Accessed = Info.Basic.LastAccessTime.QuadPart;
    S->Written = Info.Basic.LastWriteTime.QuadPart;
    S->Changed = Info.Basic.ChangeTime.QuadPart;
    if (S->Attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      if (!QueryTag(File, S, Error))
        return FALSE;
    } else if (Info.Ea > sizeof(ULONG))
      S->Ea = Info.Ea - sizeof(ULONG);
    SetSize(S, Info.Standard.Eof.QuadPart, Info.Standard.Allocation.QuadPart);
  } else {
    FILE_STAT_INFORMATION Info;
    ULONG_PTR Written;
    NTSTATUS Status = Query(File, 68, &Info, sizeof Info, &Written);
    if (Status != 0 || Written < sizeof Info) {
      *Error = Status ? (ULONG)Status : ERROR_INVALID_DATA;
      return FALSE;
    }
    S->Attributes = Info.FileAttributes;
    S->Id = Info.FileId.QuadPart;
    S->Created = Info.CreationTime.QuadPart;
    S->Accessed = Info.LastAccessTime.QuadPart;
    S->Written = Info.LastWriteTime.QuadPart;
    S->Changed = Info.ChangeTime.QuadPart;
    if (S->Attributes & FILE_ATTRIBUTE_REPARSE_POINT)
      S->Tag = Info.ReparseTag;
    else
      S->Ea = QueryEa(File);
    SetSize(S, Info.EndOfFile.QuadPart, Info.AllocationSize.QuadPart);
  }
  return TRUE;
}

static unsigned Differences(const SNAPSHOT *A, const SNAPSHOT *B) {
  return ((A->Size != B->Size) << 0) | ((A->Allocation != B->Allocation) << 1) |
    ((A->Id != B->Id) << 2) | ((A->Created != B->Created) << 3) |
    ((A->Accessed != B->Accessed) << 4) | ((A->Written != B->Written) << 5) |
    ((A->Changed != B->Changed) << 6) | ((A->Attributes != B->Attributes) << 7) |
    ((A->Tag != B->Tag) << 8) | ((A->Ea != B->Ea) << 9);
}

static BOOL Benchmark(HANDLE File, const char *Label, LONGLONG Frequency) {
  SNAPSHOT Expected, Actual;
  BOOL Comparable[ApiCount] = {TRUE, FALSE, FALSE};
  ULONG Error;
  if (!ReadMetadata(Legacy, File, &Expected, &Error)) {
    if (!strcmp(Label, "no-access") || !strcmp(Label, "attributes-only")) {
      printf("%s,existing,0,unavailable,0,0x%08lx,0,0\n", Label, Error);
      return TRUE;
    }
    fprintf(stderr, "%s: existing query failed 0x%08lx\n", Label, Error);
    return FALSE;
  }
  if (!strcmp(Label, "file-ea") && !Expected.Ea) {
    fprintf(stderr, "File EA fixture has no visible EA data\n");
    return FALSE;
  }
  for (API a = All; a < ApiCount; ++a) {
    BOOL Ok = ReadMetadata(a, File, &Actual, &Error);
    unsigned Diff = Ok ? Differences(&Expected, &Actual) : 0;
    Comparable[a] = Ok && !Diff;
    if (!Comparable[a])
      printf("%s,%s,0,%s,0,0x%08lx,0x%03x,%lu\n", Label, ApiNames[a],
             Ok ? "different" : "unavailable", Error, Diff, Expected.Ea);
  }
  for (unsigned Round = 0; Round <= Samples; ++Round) {
    for (unsigned Slot = 0; Slot < ApiCount; ++Slot) {
      API Api = (API)((Round + Slot) % ApiCount);
      if (!Comparable[Api])
        continue;
      LARGE_INTEGER Start, End;
      QueryPerformanceCounter(&Start);
      for (unsigned i = 0; i < Iterations; ++i) {
        if (!ReadMetadata(Api, File, &Actual, &Error) || Differences(&Expected, &Actual)) {
          fprintf(stderr, "%s/%s changed during sampling\n", Label, ApiNames[Api]);
          return FALSE;
        }
      }
      QueryPerformanceCounter(&End);
      if (Round)
        printf("%s,%s,%u,ok,%.3f,0,0,%lu\n", Label, ApiNames[Api], Round,
               (End.QuadPart - Start.QuadPart) * 1000000.0 / Frequency / Iterations, Expected.Ea);
    }
  }
  return TRUE;
}

typedef struct { const char *Label; PCWSTR Name; DWORD Access, Flags; } WORKLOAD;
static const WORKLOAD Work[] = {
  {"read", L"meta-query\\value.bin", GENERIC_READ, 0},
  {"attributes-only", L"meta-query\\value.bin", FILE_READ_ATTRIBUTES, FILE_FLAG_OVERLAPPED},
  {"no-access", L"meta-query\\value.bin", 0, FILE_FLAG_OVERLAPPED},
  {"directory", L"meta-query", FILE_LIST_DIRECTORY, FILE_FLAG_BACKUP_SEMANTICS},
  {"directory-link", L"attribute-probe\\links\\a00", GENERIC_READ,
   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT},
  {"dangling-link", L"attribute-probe\\links\\m00", GENERIC_READ, FILE_FLAG_OPEN_REPARSE_POINT},
  {"file-ea", L"meta-query\\ea.bin", GENERIC_READ, 0},
  {"stream", L"meta-query\\value.bin:probe", GENERIC_READ, 0},
};

static BOOL SeedMetadata(PCWSTR Root) {
  typedef NTSTATUS (NTAPI *SetEaFn)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
  SetEaFn SetEa = (SetEaFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetEaFile");
  WCHAR Path[1024];
  if (!SetEa || swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\meta-query\\ea.bin", Root) < 0)
    return FALSE;
  HANDLE File = CreateFileW(Path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  typedef struct { ULONG Next; BYTE Flags, NameLength; USHORT ValueLength; char NameAndValue[10]; } PROBE_EA;
  PROBE_EA Ea = {0, 0, 5, 4, "probe\0data"};
  IO_STATUS_BLOCK Io = {0};
  NTSTATUS Status = SetEa(File, &Io, &Ea, FIELD_OFFSET(PROBE_EA, NameAndValue) + 10);
  CloseHandle(File);
  return Status == 0;
}

int wmain(int argc, WCHAR **argv) {
  if (argc == 3 && !wcscmp(argv[2], L"seed"))
    return SeedMetadata(argv[1]) ? 0 : 5;
  BOOL Writable = argc == 3 && !wcscmp(argv[2], L"writable");
  LARGE_INTEGER Frequency;
  NtQuery = (QueryInfoFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile");
  if (argc < 2 || argc > 3 || !NtQuery || !QueryPerformanceFrequency(&Frequency))
    return 2;
  puts("workload,api,round,status,mean_us,error,diff_mask,existing_ea_bytes");
  for (unsigned i = 0; i < ARRAYSIZE(Work) - (Writable ? 0 : 2); ++i) {
    WCHAR Path[1024];
    if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\%ls", argv[1], Work[i].Name) < 0)
      return 3;
    HANDLE H = CreateFileW(Path, Work[i].Access,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, Work[i].Flags, NULL);
    if (H == INVALID_HANDLE_VALUE) {
      DWORD Error = GetLastError();
      if (Error == ERROR_ACCESS_DENIED && (!strcmp(Work[i].Label, "no-access") ||
                                          !strcmp(Work[i].Label, "attributes-only"))) {
        printf("%s,existing,0,open-denied,0,0x%08lx,0,0\n", Work[i].Label, Error);
        continue;
      }
      fprintf(stderr, "%s: opening fixture failed %lu\n", Work[i].Label, Error);
      return 3;
    }
    BOOL Ok = Benchmark(H, Work[i].Label, Frequency.QuadPart);
    CloseHandle(H);
    if (!Ok)
      return 4;
  }
  return 0;
}
