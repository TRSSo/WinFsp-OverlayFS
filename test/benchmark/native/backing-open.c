/* Diagnostic: compare equivalent read-only backing opens, not OverlayFS dispatch. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <sddl.h>
#include <string.h>
#include <wchar.h>

typedef NTSTATUS (NTAPI *OPEN_NATIVE)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                     PIO_STATUS_BLOCK, ULONG, ULONG);
typedef ULONG (NTAPI *TO_WIN32)(NTSTATUS);
typedef NTSTATUS (NTAPI *QUERY_INFO)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                      FILE_INFORMATION_CLASS);
static OPEN_NATIVE NtOpen;
static TO_WIN32 ToWin32;
static QUERY_INFO QueryInfo;
static DWORD SecurityAccess = READ_CONTROL;
static const DWORD Share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
enum { Paths = 32, Queries = 256, Rounds = 5 };

typedef enum { Win32, Absolute, Relative, ApiCount } API;
static const char *ApiNames[] = {"win32", "nt-absolute", "nt-relative"};
typedef struct {
  WCHAR Win32[1024], Native[1024], Relative[96];
} OPEN_PATH;
typedef struct {
  const char *Label;
  PCWSTR Format;
  BOOL Security;
  BOOL Missing;
} WORKLOAD;

static const WORKLOAD Workloads[] = {
  {"root-security", L"root%04u.txt", TRUE, FALSE},
  {"root-data", L"root%04u.txt", FALSE, FALSE},
  {"shallow-security", L"shallow\\f%04u.txt", TRUE, FALSE},
  {"shallow-data", L"shallow\\f%04u.txt", FALSE, FALSE},
  {"directory-link", L"attribute-probe\\links\\a%02u", TRUE, FALSE},
  {"dangling-link", L"attribute-probe\\links\\m%02u", TRUE, FALSE},
  {"missing", L"shallow\\absent%04u.txt", TRUE, TRUE},
};

static BOOL MakePath(OPEN_PATH *Path, PCWSTR Root, PCWSTR Format, unsigned Index) {
  return swprintf_s(Path->Relative, ARRAYSIZE(Path->Relative), Format, Index) >= 0 &&
         swprintf_s(Path->Win32, ARRAYSIZE(Path->Win32), L"\\\\?\\%ls\\%ls", Root, Path->Relative) >= 0 &&
         swprintf_s(Path->Native, ARRAYSIZE(Path->Native), L"\\??\\%ls\\%ls", Root, Path->Relative) >= 0;
}

static HANDLE Open(API Api, OPEN_PATH *Path, HANDLE Root, BOOL Security, DWORD *Error) {
  DWORD Access = Security ? READ_CONTROL : FILE_GENERIC_READ;
  HANDLE File;
  if (Api == Win32) {
    DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT;
    if (Security)
      Flags |= FILE_FLAG_OVERLAPPED | FILE_FLAG_BACKUP_SEMANTICS;
    File = CreateFileW(Path->Win32, Access, Share, NULL, OPEN_EXISTING, Flags, NULL);
    *Error = File == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    return File;
  }

  UNICODE_STRING Name = {0};
  Name.Buffer = Api == Absolute ? Path->Native : Path->Relative;
  Name.Length = Name.MaximumLength = (USHORT)(wcslen(Name.Buffer) * sizeof(WCHAR));
  OBJECT_ATTRIBUTES Object = {0};
  Object.Length = sizeof Object;
  Object.RootDirectory = Api == Relative ? Root : NULL;
  Object.ObjectName = &Name;
  Object.Attributes = 0x40; /* OBJ_CASE_INSENSITIVE */
  /* Match the observed CreateFileW modes: open the final object, not its
     target; synchronous non-directory data or overlapped security open. */
  ULONG Options = 0x00200000 | (Security ? 0x00004000 : 0x00000020 | 0x00000040);
  IO_STATUS_BLOCK Io = {0};
  if (Security)
    Access = SecurityAccess;
  NTSTATUS R = NtOpen(&File, Access, &Object, &Io, Share, Options);
  *Error = R < 0 ? ToWin32(R) : ERROR_SUCCESS;
  return R < 0 ? INVALID_HANDLE_VALUE : File;
}

static BOOL QueryAccess(HANDLE File, DWORD *Access) {
  IO_STATUS_BLOCK Io = {0};
  return QueryInfo(File, &Io, Access, sizeof *Access, (FILE_INFORMATION_CLASS)8) == 0 &&
         Io.Information == sizeof *Access;
}

static BOOL MatchHandles(HANDLE A, HANDLE B, BOOL Security, DWORD ExpectedAttr) {
  DWORD AccessA, AccessB;
  if (!QueryAccess(A, &AccessA) || !QueryAccess(B, &AccessB) || AccessA != AccessB)
    return FALSE;
  FILE_ATTRIBUTE_TAG_INFO TagA, TagB;
  BY_HANDLE_FILE_INFORMATION InfoA, InfoB;
  BOOL GotTagA = GetFileInformationByHandleEx(A, FileAttributeTagInfo, &TagA, sizeof TagA);
  BOOL GotTagB = GetFileInformationByHandleEx(B, FileAttributeTagInfo, &TagB, sizeof TagB);
  if (GotTagA != GotTagB ||
      (GotTagA && (TagA.FileAttributes != TagB.FileAttributes || TagA.ReparseTag != TagB.ReparseTag)) ||
      !GetFileInformationByHandle(A, &InfoA) || !GetFileInformationByHandle(B, &InfoB) ||
      InfoA.dwFileAttributes != InfoB.dwFileAttributes ||
      (InfoA.dwFileAttributes & ExpectedAttr) != ExpectedAttr ||
      InfoA.nFileSizeHigh != InfoB.nFileSizeHigh || InfoA.nFileSizeLow != InfoB.nFileSizeLow ||
      InfoA.nFileIndexHigh != InfoB.nFileIndexHigh || InfoA.nFileIndexLow != InfoB.nFileIndexLow)
    return FALSE;
  if (Security) {
    BYTE AclA[4096], AclB[4096];
    DWORD LenA, LenB;
    DWORD Mask = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    PWSTR TextA = NULL, TextB = NULL;
    BOOL Same = GetKernelObjectSecurity(A, Mask, AclA, sizeof AclA, &LenA) &&
                GetKernelObjectSecurity(B, Mask, AclB, sizeof AclB, &LenB) &&
                ConvertSecurityDescriptorToStringSecurityDescriptorW(AclA, SDDL_REVISION_1, Mask, &TextA, NULL) &&
                ConvertSecurityDescriptorToStringSecurityDescriptorW(AclB, SDDL_REVISION_1, Mask, &TextB, NULL) &&
                !wcscmp(TextA, TextB);
    LocalFree(TextA);
    LocalFree(TextB);
    return Same;
  }
  BYTE DataA[128], DataB[128];
  DWORD LenA, LenB;
  LARGE_INTEGER Start = {0};
  return SetFilePointerEx(A, Start, NULL, FILE_BEGIN) &&
         ReadFile(A, DataA, sizeof DataA, &LenA, NULL) &&
         ReadFile(B, DataB, sizeof DataB, &LenB, NULL) &&
         LenA == sizeof DataA && LenA == LenB && !memcmp(DataA, DataB, LenA);
}

static int Benchmark(PCWSTR RootName, HANDLE Root, const WORKLOAD *Work, LONGLONG Frequency) {
  OPEN_PATH Names[Paths];
  BOOL Comparable[ApiCount] = {TRUE, TRUE, TRUE};
  unsigned Count = strstr(Work->Label, "link") ? 8 : Paths;
  DWORD ExpectedAttr = Count == 8 ? FILE_ATTRIBUTE_REPARSE_POINT : 0;
  for (unsigned i = 0; i < Count; i++) {
    if (!MakePath(&Names[i], RootName, Work->Format, i))
      return 2;
    DWORD WinError;
    HANDLE Win = Open(Win32, &Names[i], Root, Work->Security, &WinError);
    if ((Work->Missing && WinError != ERROR_FILE_NOT_FOUND) ||
        (!Work->Missing && Win == INVALID_HANDLE_VALUE)) {
      fwprintf(stderr, L"Unexpected Win32 backing-open fixture: %ls error=%lu\n", Names[i].Win32, WinError);
      return 3;
    }
    if (Work->Security && Win != INVALID_HANDLE_VALUE) {
      DWORD Access;
      if (!QueryAccess(Win, &Access) || (Access & ~FILE_GENERIC_READ) || !(Access & READ_CONTROL)) {
        fprintf(stderr, "Unexpected access on the Win32 security handle: %s\n", Work->Label);
        CloseHandle(Win);
        return 6;
      }
      if (i == 0) {
        /* CreateFileW may request extra read-only rights for this mode.
           Match what its handle actually received before timing alternatives. */
        SecurityAccess = Access;
        fprintf(stderr, "BACKING-OPEN Win32 granted access %s=0x%08lx\n", Work->Label, SecurityAccess);
      } else if (Access != SecurityAccess) {
        CloseHandle(Win);
        return 7;
      }
    }
    for (API Api = Absolute; Api < ApiCount; Api++) {
      if (!Comparable[Api])
        continue;
      DWORD Error;
      HANDLE Native = Open(Api, &Names[i], Root, Work->Security, &Error);
      if (Error != WinError || (!Work->Missing &&
          (Native == INVALID_HANDLE_VALUE || !MatchHandles(Win, Native, Work->Security, ExpectedAttr)))) {
        Comparable[Api] = FALSE;
        printf("%s,%s,0,mismatch,0,0,%lu,%lu\n", Work->Label, ApiNames[Api], WinError, Error);
      }
      if (Native != INVALID_HANDLE_VALUE)
        CloseHandle(Native);
    }
    if (Win != INVALID_HANDLE_VALUE)
      CloseHandle(Win);
  }

  for (unsigned Round = 0; Round < Rounds; Round++) {
    for (unsigned Slot = 0; Slot < ApiCount; Slot++) {
      API Api = (API)((Round + Slot) % ApiCount);
      if (!Comparable[Api])
        continue;
      LONGLONG OpenTicks = 0, CloseTicks = 0;
      for (unsigned i = 0; i < Queries; i++) {
        DWORD Error;
        LARGE_INTEGER A, B, C;
        QueryPerformanceCounter(&A);
        HANDLE File = Open(Api, &Names[i % Count], Root, Work->Security, &Error);
        QueryPerformanceCounter(&B);
        if (Work->Missing ? Error != ERROR_FILE_NOT_FOUND : File == INVALID_HANDLE_VALUE)
          return 4;
        if (File != INVALID_HANDLE_VALUE && !CloseHandle(File))
          return 5;
        QueryPerformanceCounter(&C);
        OpenTicks += B.QuadPart - A.QuadPart;
        if (!Work->Missing)
          CloseTicks += C.QuadPart - B.QuadPart;
      }
      printf("%s,%s,%u,ok,%.3f,%.3f,0,0\n", Work->Label, ApiNames[Api], Round + 1,
             1e6 * OpenTicks / Frequency / Queries, 1e6 * CloseTicks / Frequency / Queries);
    }
  }
  return 0;
}

int wmain(int argc, wchar_t **argv) {
  if (argc != 2)
    return 1;
  HMODULE Nt = GetModuleHandleW(L"ntdll.dll");
  NtOpen = (OPEN_NATIVE)GetProcAddress(Nt, "NtOpenFile");
  ToWin32 = (TO_WIN32)GetProcAddress(Nt, "RtlNtStatusToDosError");
  QueryInfo = (QUERY_INFO)GetProcAddress(Nt, "NtQueryInformationFile");
  LARGE_INTEGER Frequency;
  if (!NtOpen || !ToWin32 || !QueryInfo || !QueryPerformanceFrequency(&Frequency))
    return 2;
  HANDLE Root = CreateFileW(argv[1], FILE_TRAVERSE | FILE_READ_ATTRIBUTES, Share, NULL,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Root == INVALID_HANDLE_VALUE)
    return 3;
  puts("workload,api,round,status,open_us,close_us,expected_error,actual_error");
  int Result = 0;
  for (unsigned i = 0; !Result && i < ARRAYSIZE(Workloads); i++)
    Result = Benchmark(argv[1], Root, &Workloads[i], Frequency.QuadPart);
  CloseHandle(Root);
  return Result;
}
