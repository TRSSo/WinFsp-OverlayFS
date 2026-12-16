/* Benchmark-only observation of directory-handle lifetime across root changes. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef struct {
  LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
  ULONG Attributes;
} BASIC_ATTRIBUTES;
typedef NTSTATUS (NTAPI *QueryAttributesFn)(POBJECT_ATTRIBUTES, BASIC_ATTRIBUTES *);

static HANDLE OpenRoot(PCWSTR Path) {
  return CreateFileW(Path, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static NTSTATUS QueryEntry(QueryAttributesFn Query, HANDLE Root, ULONG *Attributes) {
  WCHAR Entry[] = L"entry";
  UNICODE_STRING Name;
  Name.Buffer = Entry;
  Name.Length = Name.MaximumLength = sizeof Entry - sizeof(WCHAR);
  OBJECT_ATTRIBUTES Object = {0};
  Object.Length = sizeof Object;
  Object.RootDirectory = Root;
  Object.ObjectName = &Name;
  Object.Attributes = 0x40; /* OBJ_CASE_INSENSITIVE */
  BASIC_ATTRIBUTES Info;
  NTSTATUS Status = Query(&Object, &Info);
  *Attributes = Status == 0 ? Info.Attributes : INVALID_FILE_ATTRIBUTES;
  return Status;
}

static BOOL IsType(ULONG Attr, BOOL Directory) {
  return Attr != INVALID_FILE_ATTRIBUTES &&
         !!(Attr & FILE_ATTRIBUTE_DIRECTORY) == Directory;
}

static int TestRoot(QueryAttributesFn Query, PCWSTR Root, BOOL Remount) {
  WCHAR Full[1024];
  if (swprintf_s(Full, ARRAYSIZE(Full), L"%ls\\entry", Root) < 0)
    return 2;
  HANDLE Old = OpenRoot(Root);
  if (Old == INVALID_HANDLE_VALUE)
    return 3;
  ULONG Before;
  NTSTATUS Status = QueryEntry(Query, Old, &Before);
  if (Status != 0 || !IsType(Before, TRUE) || !IsType(GetFileAttributesW(Full), TRUE)) {
    fprintf(stderr, "Root probe precondition failed: status=%08lx attr=%08lx\n",
            (ULONG)Status, Before);
    CloseHandle(Old);
    return 4;
  }
  FILE_ID_INFO OldId = {0}, NewId = {0};
  BOOL HasOldId = GetFileInformationByHandleEx(Old, FileIdInfo, &OldId, sizeof OldId);
  puts("READY");
  fflush(stdout);
  int Result = 5;
  if (getchar() != EOF) {
    DWORD Named = GetFileAttributesW(Full);
    HANDLE Fresh = OpenRoot(Root);
    if (Fresh != INVALID_HANDLE_VALUE) {
      ULONG HeldAttr, FreshAttr;
      NTSTATUS HeldStatus = QueryEntry(Query, Old, &HeldAttr);
      NTSTATUS FreshStatus = QueryEntry(Query, Fresh, &FreshAttr);
      BOOL HasFreshId = GetFileInformationByHandleEx(Fresh, FileIdInfo, &NewId, sizeof NewId);
      const char *Id = !HasOldId || !HasFreshId ? "unavailable" :
                       !memcmp(&OldId, &NewId, sizeof OldId) ? "same" : "different";
      const char *Held = HeldStatus != 0 ? "error" :
                         IsType(HeldAttr, TRUE) ? "old-directory" :
                         IsType(HeldAttr, FALSE) ? "file" : "unexpected";
      printf("held=%s status=0x%08lx named=0x%08lx fresh=0x%08lx fresh_status=0x%08lx root_id=%s\n",
             Held, (ULONG)HeldStatus, Named, FreshAttr, (ULONG)FreshStatus, Id);
      if (IsType(Named, FALSE) && FreshStatus == 0 && FreshAttr == Named &&
          (Remount || IsType(HeldAttr, TRUE)))
        Result = 0;
      CloseHandle(Fresh);
    }
  }
  CloseHandle(Old);
  return Result;
}

int wmain(int argc, wchar_t **argv) {
  if (argc != 3)
    return 1;
  QueryAttributesFn Query = (QueryAttributesFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                             "NtQueryAttributesFile");
  return Query ? TestRoot(Query, argv[1], !wcscmp(argv[2], L"remount")) : 6;
}
