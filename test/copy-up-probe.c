/* Test-only barriers and injected backing I/O failures. */
#include <windows.h>
#include <wchar.h>

static HANDLE Ready, Resume;
static LONG Writes;
static BOOL FailSecondWrite;
static PCWSTR ExpectedMoveMarker;
static BOOL SawMoveMarker;
static PCWSTR SourceOpenPath, DestinationOpenPath;
static BOOL DenySourceOpen;
static const DWORD ProbeAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;

static HANDLE WINAPI TestCreateFile(PCWSTR Path, DWORD Access, DWORD Share,
                                    LPSECURITY_ATTRIBUTES Security, DWORD Disposition,
                                    DWORD Flags, HANDLE Template) {
  if (Disposition == OPEN_EXISTING && Access == ProbeAccess &&
      ((DenySourceOpen && SourceOpenPath && !wcscmp(Path, SourceOpenPath)) ||
       (DestinationOpenPath && !wcscmp(Path, DestinationOpenPath)))) {
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_HANDLE_VALUE;
  }
  return CreateFileW(Path, Access, Share, Security, Disposition, Flags, Template);
}

static BOOL WINAPI TestMoveFileEx(PCWSTR OldName, PCWSTR NewName, DWORD Flags) {
  if (!ExpectedMoveMarker)
    return MoveFileExW(OldName, NewName, Flags);
  SawMoveMarker = GetFileAttributesW(ExpectedMoveMarker) != INVALID_FILE_ATTRIBUTES;
  SetLastError(ERROR_SHARING_VIOLATION);
  return FALSE;
}

static BOOL WINAPI TestWriteFile(HANDLE File, LPCVOID Buffer, DWORD Length,
                                LPDWORD Written, LPOVERLAPPED Overlapped) {
  LONG Number = InterlockedIncrement(&Writes);
  if (FailSecondWrite && Number == 2) {
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  if (!WriteFile(File, Buffer, Length, Written, Overlapped))
    return FALSE;
  if (Number == 1) {
    SetEvent(Ready);
    if (WaitForSingleObject(Resume, 15000) != WAIT_OBJECT_0) {
      SetLastError(ERROR_TIMEOUT);
      return FALSE;
    }
  }
  return TRUE;
}

#define wmain OverlayProductionMain
#define WriteFile TestWriteFile
#define MoveFileExW TestMoveFileEx
#define CreateFileW TestCreateFile
#include "../ovlfs.c"
#undef CreateFileW
#undef MoveFileExW
#undef WriteFile
#undef wmain

static int TestRenameRollback(PCWSTR OldLeaf, PCWSTR NewLeaf) {
  PWSTR OldName = StrCat2(L"\\", OldLeaf);
  PWSTR NewName = StrCat2(L"\\", NewLeaf);
  if (!OldName || !NewName) {
    free(OldName);
    free(NewName);
    return 7;
  }
  OVL_DESC Desc = {0};
  Desc.RelName = OldName;
  Desc.UpperPath = StrCat2(g_UpperRoot, OldName);
  Desc.UpperExists = TRUE;
  Desc.LowerAttributes = GetLowerAttributes(OldName, &Desc.LowerPath);
  ExpectedMoveMarker = WhiteoutPathOf(OldName);
  NTSTATUS R = STATUS_NO_MEMORY;
  if (Desc.UpperPath && Desc.LowerPath && ExpectedMoveMarker)
    R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  free((PVOID)ExpectedMoveMarker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  free(Desc.RelName);
  free(NewName);
  if (!SawMoveMarker || R != W32Err(ERROR_SHARING_VIOLATION)) {
    fprintf(stderr, "Unexpected rename result: marker=%d status=0x%08lX\n", SawMoveMarker, (ULONG)R);
    return 8;
  }
  return 0;
}

static int TestRenameHandle(void) {
  static const WCHAR OldName[] = L"\\rename-handle-src";
  static const WCHAR NewName[] = L"\\rename-handle-dst";
  OVL_DESC Desc = {0};
  Desc.RelName = StrDup(OldName);
  Desc.UpperPath = StrCat2(g_UpperRoot, OldName);
  Desc.LowerAttributes = GetLowerAttributes(OldName, &Desc.LowerPath);
  Desc.IsDirectory = TRUE;
  Desc.GrantedAccess = ProbeAccess;
  PWSTR Marker = WhiteoutPathOf(OldName);
  PWSTR Destination = StrCat2(g_UpperRoot, NewName);
  if (!Desc.RelName || !Desc.UpperPath || !Desc.LowerPath || !Marker || !Destination)
    return 9;
  Desc.Handle = OpenUnderlying(Desc.LowerPath, TRUE, ProbeAccess, 0);
  if (Desc.Handle == INVALID_HANDLE_VALUE)
    return 10;

  HANDLE LowerHandle = Desc.Handle;
  SourceOpenPath = Desc.UpperPath;
  DestinationOpenPath = Destination;
  DenySourceOpen = TRUE;
  NTSTATUS R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  if (R != W32Err(ERROR_ACCESS_DENIED) || Desc.Handle != LowerHandle || Desc.UpperExists ||
      wcscmp(Desc.RelName, OldName) ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Upper open failure changed the published rename state: status=0x%08lX\n", (ULONG)R);
    return 11;
  }

  DenySourceOpen = FALSE;
  R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  BY_HANDLE_FILE_INFORMATION Info;
  if (!NT_SUCCESS(R) || !Desc.UpperExists || Desc.Handle == LowerHandle ||
      !GetFileInformationByHandle(Desc.Handle, &Info) ||
      !(Info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      GetFileAttributesW(Destination) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename did not carry the prepared handle to the destination: status=0x%08lX\n", (ULONG)R);
    return 12;
  }

  CloseHandle(Desc.Handle);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  free(Desc.RelName);
  free(Marker);
  free(Destination);
  return 0;
}

int wmain(int argc, wchar_t **argv) {
  if (argc != 7 && argc != 5 && argc != 3)
    return 2;
  g_LowerRoot = NormalizeRootDir(argv[1]);
  g_UpperRoot = NormalizeRootDir(argv[2]);
  if (!g_LowerRoot || !g_UpperRoot ||
      !QueryPersistentAcls(g_LowerRoot, &g_LowerHasAcls))
    return 3;
  if (argc == 3 || argc == 5) {
    InitializeCriticalSection(&g_CopyUpCs);
    int Result = argc == 3 ? TestRenameHandle() : TestRenameRollback(argv[3], argv[4]);
    DeleteCriticalSection(&g_CopyUpCs);
    free(g_LowerRoot);
    free(g_UpperRoot);
    return Result;
  }
  Ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, argv[4]);
  Resume = OpenEventW(SYNCHRONIZE, FALSE, argv[5]);
  if (!Ready || !Resume)
    return 4;
  FailSecondWrite = wcscmp(argv[6], L"error") == 0;
  PWSTR Src = StrCat3(g_LowerRoot, L"\\", argv[3]);
  PWSTR Dst = StrCat3(g_UpperRoot, L"\\", argv[3]);
  if (!Src || !Dst)
    return 5;
  NTSTATUS Status = CopyFileRaw(Src, GetFileAttributesW(Src), Dst);
  free(Src);
  free(Dst);
  free(g_LowerRoot);
  free(g_UpperRoot);
  CloseHandle(Ready);
  CloseHandle(Resume);
  if (FailSecondWrite ? Status != W32Err(ERROR_WRITE_FAULT) : !NT_SUCCESS(Status)) {
    fprintf(stderr, "Unexpected copy-up status: 0x%08lX\n", (ULONG)Status);
    return 6;
  }
  return 0;
}
