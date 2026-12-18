#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <wchar.h>

typedef NTSTATUS (NTAPI *INFO_FN)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
enum { CaseSensitiveInformation = 71 };

static HANDLE OpenDirectory(PCWSTR Path, DWORD Access) {
  return CreateFileW(Path, Access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static NTSTATUS DirectoryFlags(INFO_FN Fn, HANDLE H, ULONG *Flags) {
  IO_STATUS_BLOCK Io = {0};
  return Fn(H, &Io, Flags, sizeof *Flags, (FILE_INFORMATION_CLASS)CaseSensitiveInformation);
}

static int Inspect(INFO_FN Query, PCWSTR Path, ULONG Expected) {
  HANDLE H = OpenDirectory(Path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  if (H == INVALID_HANDLE_VALUE)
    return 2;
  WCHAR FsName[32];
  DWORD VolumeFlags;
  if (!GetVolumeInformationByHandleW(H, NULL, 0, NULL, NULL, &VolumeFlags, FsName, ARRAYSIZE(FsName)) ||
      _wcsicmp(FsName, L"NTFS")) {
    CloseHandle(H);
    return 10;
  }
  printf("CASE-VOLUME case_sensitive_search=%u\n", !!(VolumeFlags & FILE_CASE_SENSITIVE_SEARCH));
  ULONG Flags = ~0u;
  NTSTATUS Status = DirectoryFlags(Query, H, &Flags);
  CloseHandle(H);
  printf("CASE-INFO expected=%lu flags=0x%08lX status=0x%08lX\n", Expected, Flags, (ULONG)Status);
  if (Status != 0 || Flags != Expected)
    return 3;

  /* This is the access mask on the existing bulk enumeration handle. */
  H = OpenDirectory(Path, FILE_LIST_DIRECTORY | SYNCHRONIZE);
  if (H == INVALID_HANDLE_VALUE)
    return 4;
  Flags = ~0u;
  Status = DirectoryFlags(Query, H, &Flags);
  CloseHandle(H);
  printf("CASE-INFO list-only expected=%lu flags=0x%08lX status=0x%08lX\n",
         Expected, Flags, (ULONG)Status);
  return Status == 0 && Flags != Expected ? 5 : 0;
}

static int OpenFresh(PCWSTR Directory, PCWSTR Name) {
  WCHAR Path[1024];
  if (swprintf_s(Path, ARRAYSIZE(Path), L"%ls\\%ls", Directory, Name) < 0)
    return ERROR_BUFFER_OVERFLOW;
  HANDLE H = CreateFileW(Path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return (int)GetLastError();
  CloseHandle(H);
  return ERROR_SUCCESS;
}

static int Seed(PCWSTR Dir, BOOL Sensitive) {
  PCWSTR Pairs[][2] = {{L"name.txt", L"NAME.TXT"}, {L"\u00e9tage.txt", L"\u00c9tage.txt"}};
  for (unsigned I = 0; I < ARRAYSIZE(Pairs); ++I) {
    int First = OpenFresh(Dir, Pairs[I][0]), Second = OpenFresh(Dir, Pairs[I][1]);
    printf("CASE-PAIR sensitive=%d pair=%u first=%d second=%d\n", Sensitive, I, First, Second);
    if (First != ERROR_SUCCESS ||
        Second != (Sensitive ? ERROR_SUCCESS : ERROR_FILE_EXISTS))
      return 6;
  }
  return 0;
}

static int Transition(INFO_FN Query, INFO_FN Set, PCWSTR Path) {
  HANDLE Read = OpenDirectory(Path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  if (Read == INVALID_HANDLE_VALUE)
    return 7;
  HANDLE Write = OpenDirectory(Path, FILE_WRITE_ATTRIBUTES | FILE_ADD_FILE |
                                FILE_ADD_SUBDIRECTORY | FILE_DELETE_CHILD | SYNCHRONIZE);
  if (Write == INVALID_HANDLE_VALUE) {
    CloseHandle(Read);
    return 8;
  }
  ULONG Before = ~0u, After = ~0u, Enable = 1;
  NTSTATUS B = DirectoryFlags(Query, Read, &Before);
  NTSTATUS Change = DirectoryFlags(Set, Write, &Enable);
  NTSTATUS A = DirectoryFlags(Query, Read, &After);
  CloseHandle(Write);
  CloseHandle(Read);
  printf("CASE-TRANSITION before=%lu after=%lu query_before=0x%08lX change=0x%08lX query_after=0x%08lX\n",
         Before, After, (ULONG)B, (ULONG)Change, (ULONG)A);
  if (B != 0 || A != 0 || Before != 0 || After != (Change == 0 ? 1u : 0u))
    return 9;
  return 0;
}

int wmain(int argc, WCHAR **argv) {
  HMODULE Ntdll = GetModuleHandleW(L"ntdll.dll");
  INFO_FN Query = (INFO_FN)GetProcAddress(Ntdll, "NtQueryInformationFile");
  INFO_FN Set = (INFO_FN)GetProcAddress(Ntdll, "NtSetInformationFile");
  if (argc != 3 || !Query || !Set)
    return 1;
  if (!wcscmp(argv[1], L"ordinary") || !wcscmp(argv[1], L"sensitive")) {
    BOOL Sensitive = !wcscmp(argv[1], L"sensitive");
    int Result = Inspect(Query, argv[2], Sensitive);
    return Result ? Result : Seed(argv[2], Sensitive);
  }
  if (!wcscmp(argv[1], L"transition"))
    return Transition(Query, Set, argv[2]);
  return 1;
}
