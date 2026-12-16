/* Benchmark only: compare attribute APIs without changing OverlayFS lookup. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <wchar.h>

typedef BOOL (WINAPI *StatByNameFn)(PCWSTR, FILE_INFO_BY_NAME_CLASS, PVOID, ULONG);
typedef ULONG (NTAPI *StatusToErrorFn)(NTSTATUS);
typedef struct {
  LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
  ULONG FileAttributes;
} BASIC_ATTRIBUTES;
typedef NTSTATUS (NTAPI *NtQueryAttrsFn)(POBJECT_ATTRIBUTES, BASIC_ATTRIBUTES *);

static StatByNameFn StatByName;
static StatusToErrorFn StatusToError;
static NtQueryAttrsFn NtQueryAttrs;

typedef struct {
  WCHAR Win32[1024], Native[1024];
  UNICODE_STRING ObjectName;
} PATH_PAIR;

typedef struct { DWORD Error, Attributes; } RESULT;
typedef enum { Attr, AttrEx, Stat, NtAttr, ApiCount } API;
static const char *ApiNames[] = {"attributes", "attributes-ex", "stat-by-name", "nt-attributes"};

static BOOL MakePath(PATH_PAIR *Path, PCWSTR Root, PCWSTR Relative) {
  /* The harness passes absolute local drive paths; build both spellings once. */
  if (!Root[0] || Root[1] != L':' || Root[2] != L'\\' ||
      swprintf_s(Path->Win32, ARRAYSIZE(Path->Win32), L"\\\\?\\%ls\\%ls", Root, Relative) < 0 ||
      swprintf_s(Path->Native, ARRAYSIZE(Path->Native), L"\\??\\%ls\\%ls", Root, Relative) < 0)
    return FALSE;
  Path->ObjectName.Buffer = Path->Native;
  Path->ObjectName.Length = (USHORT)(wcslen(Path->Native) * sizeof(WCHAR));
  Path->ObjectName.MaximumLength = Path->ObjectName.Length + sizeof(WCHAR);
  return TRUE;
}

static RESULT Query(API Api, PATH_PAIR *Path) {
  DWORD Attributes = INVALID_FILE_ATTRIBUTES;
  switch (Api) {
  case Attr:
    Attributes = GetFileAttributesW(Path->Win32);
    break;
  case AttrEx: {
    WIN32_FILE_ATTRIBUTE_DATA Info;
    if (GetFileAttributesExW(Path->Win32, GetFileExInfoStandard, &Info))
      Attributes = Info.dwFileAttributes;
    break;
  }
  case Stat: {
    FILE_STAT_INFORMATION Info;
    if (!StatByName)
      return (RESULT){ ERROR_PROC_NOT_FOUND, Attributes };
    if (StatByName(Path->Win32, FileStatByNameInfo, &Info, sizeof Info))
      Attributes = Info.FileAttributes;
    break;
  }
  case NtAttr: {
    if (!NtQueryAttrs || !StatusToError)
      return (RESULT){ ERROR_PROC_NOT_FOUND, Attributes };
    OBJECT_ATTRIBUTES Object = {0};
    Object.Length = sizeof Object;
    Object.ObjectName = &Path->ObjectName;
    Object.Attributes = 0x40; /* OBJ_CASE_INSENSITIVE, on these benchmark volumes */
    BASIC_ATTRIBUTES Info;
    NTSTATUS Status = NtQueryAttrs(&Object, &Info);
    if (Status < 0)
      return (RESULT){ StatusToError(Status), Attributes };
    return (RESULT){ ERROR_SUCCESS, Info.FileAttributes };
  }
  default:
    return (RESULT){ ERROR_INVALID_PARAMETER, Attributes };
  }
  return (RESULT){ Attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS, Attributes };
}

typedef struct {
  const char *Name;
  PCWSTR Format;
  DWORD Required;
  DWORD Error;
} WORKLOAD;

enum { Paths = 8, Queries = 1024, Rounds = 5 };
static const WORKLOAD Workloads[] = {
  {"directory",     L"deep\\a\\b\\c\\d%02u", FILE_ATTRIBUTE_DIRECTORY, ERROR_SUCCESS},
  {"file",          L"deep\\a\\b\\c\\d%02u\\f%04u.txt", 0, ERROR_SUCCESS},
  {"missing-leaf",  L"deep\\a\\b\\c\\d%02u\\missing.txt", 0, ERROR_FILE_NOT_FOUND},
  {"missing-parent",L"deep\\a\\b\\c\\absent%02u\\leaf.txt", 0, ERROR_PATH_NOT_FOUND},
  {"directory-link",L"attribute-probe\\links\\a%02u", FILE_ATTRIBUTE_REPARSE_POINT, ERROR_SUCCESS},
  {"dangling-link", L"attribute-probe\\links\\m%02u", FILE_ATTRIBUTE_REPARSE_POINT, ERROR_SUCCESS},
};

static BOOL Same(RESULT A, RESULT B) {
  return A.Error == B.Error && A.Attributes == B.Attributes;
}

static int Benchmark(PCWSTR Root, const WORKLOAD *Work, LONGLONG Frequency) {
  PATH_PAIR Names[Paths];
  RESULT Expected[Paths];
  BOOL Comparable[ApiCount];
  for (unsigned i = 0; i < Paths; ++i) {
    WCHAR Relative[96];
    swprintf_s(Relative, ARRAYSIZE(Relative), Work->Format, i, i * 64);
    if (!MakePath(&Names[i], Root, Relative))
      return 2;
    Expected[i] = Query(Attr, &Names[i]);
    DWORD Error = Expected[i].Error;
    BOOL Matches = Work->Error ? (Error == ERROR_FILE_NOT_FOUND || Error == ERROR_PATH_NOT_FOUND)
                              : (!Error && (Expected[i].Attributes & Work->Required) == Work->Required);
    if (!Matches) {
      fwprintf(stderr, L"Unexpected fixture outcome for %ls: error=%lu attributes=0x%08lx\n",
               Names[i].Win32, Expected[i].Error, Expected[i].Attributes);
      return 3;
    }
  }
  for (API a = Attr; a < ApiCount; ++a) {
    Comparable[a] = TRUE;
    for (unsigned i = 0; i < Paths; ++i) {
      RESULT Actual = Query(a, &Names[i]);
      if (!Same(Expected[i], Actual)) {
        printf("%s,%s,0,%s,0,%lu,%lu,%lu,%lu\n", Work->Name, ApiNames[a],
               !i && (Actual.Error == ERROR_PROC_NOT_FOUND || Actual.Error == ERROR_NOT_SUPPORTED ||
                      Actual.Error == ERROR_INVALID_FUNCTION || Actual.Error == ERROR_INVALID_PARAMETER)
                 ? "unavailable" : "different",
               Expected[i].Error, Expected[i].Attributes, Actual.Error, Actual.Attributes);
        Comparable[a] = FALSE;
        break;
      }
    }
  }
  for (unsigned round = 0; round <= Rounds; ++round) {
    for (unsigned slot = 0; slot < ApiCount; ++slot) {
      API Api = (API)((round + slot) % ApiCount);
      if (!Comparable[Api])
        continue;
      LARGE_INTEGER t0, t1;
      QueryPerformanceCounter(&t0);
      for (unsigned i = 0; i < Queries; ++i) {
        unsigned k = i % Paths;
        if (!Same(Expected[k], Query(Api, &Names[k]))) {
          fprintf(stderr, "Result changed during %s/%s\n", Work->Name, ApiNames[Api]);
          return 4;
        }
      }
      QueryPerformanceCounter(&t1);
      if (round)
        printf("%s,%s,%u,ok,%.3f,%lu,%lu,%lu,%lu\n", Work->Name, ApiNames[Api], round,
               (t1.QuadPart - t0.QuadPart) * 1000000.0 / Frequency / Queries,
               Expected[0].Error, Expected[0].Attributes, Expected[0].Error, Expected[0].Attributes);
    }
  }
  return 0;
}

int wmain(int argc, WCHAR **argv) {
  LARGE_INTEGER Frequency;
  if (argc != 2 || !QueryPerformanceFrequency(&Frequency))
    return 2;
  HMODULE Kernel = GetModuleHandleW(L"kernel32.dll");
  HMODULE Ntdll = GetModuleHandleW(L"ntdll.dll");
  StatByName = (StatByNameFn)GetProcAddress(Kernel, "GetFileInformationByName");
  NtQueryAttrs = (NtQueryAttrsFn)GetProcAddress(Ntdll, "NtQueryAttributesFile");
  StatusToError = (StatusToErrorFn)GetProcAddress(Ntdll, "RtlNtStatusToDosError");
  puts("workload,api,round,status,mean_us,expected_error,expected_attributes,error,attributes");
  for (unsigned i = 0; i < ARRAYSIZE(Workloads); ++i) {
    int Result = Benchmark(argv[1], &Workloads[i], Frequency.QuadPart);
    if (Result)
      return Result;
  }
  return 0;
}
