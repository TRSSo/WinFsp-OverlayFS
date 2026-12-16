/* Test-only barriers and injected backing I/O failures. */
#include <windows.h>
#include <winioctl.h>
#include <aclapi.h>
#include <sddl.h>
#include <wchar.h>
#include <stdlib.h>

static HANDLE Ready, Resume;
static LONG Writes;
static BOOL FailSecondWrite, PauseDirectoryPublish, PauseDirectoryCreation;

static BOOL PauseDirectoryWorker(void) {
  SetEvent(Ready);
  if (WaitForSingleObject(Resume, 15000) == WAIT_OBJECT_0)
    return TRUE;
  SetLastError(ERROR_TIMEOUT);
  return FALSE;
}
static PCWSTR ExpectedMoveMarker;
static BOOL SawMoveMarker;
static PCWSTR SourceOpenPath, DestinationOpenPath;
static BOOL DenySourceOpen;
static const DWORD ProbeAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
static BOOL FailFindNext, ProbeDelete, DenyDirectoryIds;
static PCWSTR UnreadableAttributes, LookupPath;
static DWORD LookupError;
static HANDLE FailedBasicInfoHandle;
static BOOL FailCopySourceTime;
static PCWSTR DirectoryCollisionPath;
static BOOL DirectoryCollisionFile;

static BOOL WINAPI TestCreateDirectory(PCWSTR Path, LPSECURITY_ATTRIBUTES Sa) {
  if (DirectoryCollisionPath && !wcscmp(Path, DirectoryCollisionPath)) {
    if (DirectoryCollisionFile) {
      HANDLE File = CreateFileW(Path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, NULL);
      if (File != INVALID_HANDLE_VALUE)
        CloseHandle(File);
    } else if (CreateDirectoryW(Path, NULL)) {
      SetFileAttributesW(Path, FILE_ATTRIBUTE_HIDDEN);
    }
  }
  return CreateDirectoryW(Path, Sa);
}

static BOOL WINAPI TestGetFileTime(HANDLE File, LPFILETIME Created,
                                   LPFILETIME Accessed, LPFILETIME Written) {
  if (FailCopySourceTime) {
    SetLastError(ERROR_READ_FAULT);
    return FALSE;
  }
  return GetFileTime(File, Created, Accessed, Written);
}
/* Cover the legacy timestamp-only call in the baseline as well. */
static BOOL WINAPI TestSetFileTime(HANDLE File, const FILETIME *Created,
                                   const FILETIME *Accessed, const FILETIME *Written) {
  if (File == FailedBasicInfoHandle) {
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  return SetFileTime(File, Created, Accessed, Written);
}
static SIZE_T FailAllocationOfSize;
static BOOL FailNewFileInfo;

static void *TestCalloc(SIZE_T Count, SIZE_T Size) {
  if (Count == 1 && Size == FailAllocationOfSize)
    return NULL;
  return calloc(Count, Size);
}

static BOOL WINAPI TestGetFileInformation(HANDLE Handle, LPBY_HANDLE_FILE_INFORMATION Info) {
  if (FailNewFileInfo) {
    FailNewFileInfo = FALSE;
    SetLastError(ERROR_READ_FAULT);
    return FALSE;
  }
  return GetFileInformationByHandle(Handle, Info);
}

static BOOL FailLinkPublication, SawSafeLinkRecovery;

static BOOL TestLinkRecovery(HANDLE Stage);
static PCWSTR BlockedMarker, BlockedDelete, ExpectedDeleteMarker;
static BOOL SawDeleteMarker, KeepStagedMarkers;
static BOOL RecoverAfterDeleteMove, RecoveredDeleteStage;
static BOOL RecoverMovedDeleteStage(PCWSTR Staged);

static BOOL WINAPI TestSetFileInfo(HANDLE File, FILE_INFO_BY_HANDLE_CLASS Class,
                                   LPVOID Info, DWORD Size) {
  if (Class == FileRenameInfo && PauseDirectoryPublish && !PauseDirectoryWorker())
    return FALSE;
  if (Class == FileRenameInfo && DirectoryCollisionPath &&
      Size >= FIELD_OFFSET(FILE_RENAME_INFO, FileName)) {
    FILE_RENAME_INFO *Rename = Info;
    SIZE_T Bytes = wcslen(DirectoryCollisionPath) * sizeof(WCHAR);
    if (Rename->FileNameLength == Bytes &&
        Bytes <= Size - FIELD_OFFSET(FILE_RENAME_INFO, FileName) &&
        !memcmp(Rename->FileName, DirectoryCollisionPath, Bytes))
      TestCreateDirectory(DirectoryCollisionPath, NULL);
  }
  if (Class == FileRenameInfo && ExpectedMoveMarker) {
    SawMoveMarker = GetFileAttributesW(ExpectedMoveMarker) != INVALID_FILE_ATTRIBUTES;
    SetLastError(ERROR_SHARING_VIOLATION);
    return FALSE;
  }
  if (Class == FileRenameInfo && FailLinkPublication) {
    SawSafeLinkRecovery = TestLinkRecovery(File);
    SetLastError(ERROR_SHARING_VIOLATION);
    return FALSE;
  }
  if (Class == FileBasicInfo && File == FailedBasicInfoHandle) {
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  return SetFileInformationByHandle(File, Class, Info, Size);
}

static BOOL ShouldFailDelete(PCWSTR Path) {
  if (!BlockedDelete || wcscmp(Path, BlockedDelete))
    return FALSE;
  SawDeleteMarker = GetFileAttributesW(ExpectedDeleteMarker) != INVALID_FILE_ATTRIBUTES;
  SetLastError(ERROR_SHARING_VIOLATION);
  return TRUE;
}

static BOOL WINAPI TestDeleteFile(PCWSTR Path) {
  if (KeepStagedMarkers && wcsstr(Path, L".dir\\")) {
    SetLastError(ERROR_SHARING_VIOLATION);
    return FALSE;
  }
  return !ShouldFailDelete(Path) && DeleteFileW(Path);
}

static BOOL WINAPI TestRemoveDirectory(PCWSTR Path) {
  return !ShouldFailDelete(Path) && RemoveDirectoryW(Path);
}

static HANDLE WINAPI TestFindFirstFileEx(PCWSTR Path, FINDEX_INFO_LEVELS Level, LPVOID Data,
                                        FINDEX_SEARCH_OPS Search, LPVOID Filter, DWORD Flags) {
  if (LookupPath && !wcscmp(Path, LookupPath)) {
    SetLastError(LookupError);
    return INVALID_HANDLE_VALUE;
  }
  HANDLE H = FindFirstFileExW(Path, Level, Data, Search, Filter, Flags);
  /* Directory order differs by backing FS. Simulate having scanned only ".". */
  if (H != INVALID_HANDLE_VALUE && ProbeDelete && FailFindNext) {
    WIN32_FIND_DATAW *Entry = Data;
    Entry->cFileName[0] = L'.';
    Entry->cFileName[1] = L'\0';
  }
  return H;
}

static PCWSTR MissingAttributesOnce;

static DWORD WINAPI TestGetFileAttributes(PCWSTR Path) {
  if (MissingAttributesOnce && !wcscmp(Path, MissingAttributesOnce)) {
    MissingAttributesOnce = NULL;
    SetLastError(ERROR_FILE_NOT_FOUND);
    return INVALID_FILE_ATTRIBUTES;
  }
  if (UnreadableAttributes && !wcscmp(Path, UnreadableAttributes)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_FILE_ATTRIBUTES;
  }
  return GetFileAttributesW(Path);
}

static BOOL WINAPI TestDirectoryInfoByHandle(HANDLE H, FILE_INFO_BY_HANDLE_CLASS Class,
                                               LPVOID Info, DWORD Length) {
  if (DenyDirectoryIds && Class == FileIdBothDirectoryRestartInfo) {
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
  }
  if ((Class == FileFullDirectoryInfo || Class == FileIdBothDirectoryInfo) && FailFindNext && !ProbeDelete) {
    FailFindNext = FALSE;
    SetLastError(ERROR_READ_FAULT);
    return FALSE;
  }
  return GetFileInformationByHandleEx(H, Class, Info, Length);
}

static BOOL WINAPI TestFindNextFile(HANDLE Find, LPWIN32_FIND_DATAW Data) {
  if (FailFindNext) {
    FailFindNext = FALSE;
    SetLastError(ERROR_READ_FAULT);
    return FALSE;
  }
  return FindNextFileW(Find, Data);
}

static PCWSTR FailedStreamPath;

static HANDLE WINAPI TestCreateFile(PCWSTR Path, DWORD Access, DWORD Share,
                                    LPSECURITY_ATTRIBUTES Security, DWORD Disposition,
                                    DWORD Flags, HANDLE Template) {
  if (Disposition == OPEN_EXISTING && FailedStreamPath && !wcscmp(Path, FailedStreamPath)) {
    SetLastError(ERROR_READ_FAULT);
    return INVALID_HANDLE_VALUE;
  }
  if (Disposition == CREATE_NEW && BlockedMarker && !wcscmp(Path, BlockedMarker)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_HANDLE_VALUE;
  }
  if (Disposition == OPEN_EXISTING && Access == ProbeAccess &&
      ((DenySourceOpen && SourceOpenPath && !wcscmp(Path, SourceOpenPath)) ||
       (DestinationOpenPath && !wcscmp(Path, DestinationOpenPath)))) {
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_HANDLE_VALUE;
  }
  return CreateFileW(Path, Access, Share, Security, Disposition, Flags, Template);
}

static BOOL WINAPI TestMoveFileEx(PCWSTR OldName, PCWSTR NewName, DWORD Flags) {
  if (ShouldFailDelete(OldName))
    return FALSE;
  BOOL Moved = MoveFileExW(OldName, NewName, Flags);
  if (Moved && RecoverAfterDeleteMove)
    RecoveredDeleteStage = RecoverMovedDeleteStage(NewName);
  return Moved;
}

static HANDLE AppendProbeFile, InterleavedWriter;

static BOOL WINAPI TestWriteFile(HANDLE File, LPCVOID Buffer, DWORD Length,
                                LPDWORD Written, LPOVERLAPPED Overlapped) {
  if (File == AppendProbeFile) {
    /* Complete a second handle's write after OverlayFS chose its offset. */
    AppendProbeFile = NULL;
    LARGE_INTEGER Zero = {0};
    DWORD Count;
    if (!SetFilePointerEx(InterleavedWriter, Zero, NULL, FILE_END) ||
        !WriteFile(InterleavedWriter, "other", 5, &Count, NULL))
      return FALSE;
    if (Count != 5) {
      SetLastError(ERROR_WRITE_FAULT);
      return FALSE;
    }
  }
  if (!Ready || PauseDirectoryPublish || PauseDirectoryCreation)
    return WriteFile(File, Buffer, Length, Written, Overlapped);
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

static BOOL FailStagedDacl, SawStagedDacl;

static BOOL WINAPI TestSetKernelSecurity(HANDLE Handle, SECURITY_INFORMATION Info,
                                         PSECURITY_DESCRIPTOR Sd) {
  if (FailStagedDacl) {
    SawStagedDacl = TRUE;
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  return SetKernelObjectSecurity(Handle, Info, Sd);
}

static DWORD SparseQueryError, SparseFailAt, SparseQueries;

static BOOL WINAPI TestDeviceIoControl(HANDLE Handle, DWORD Code, LPVOID Input, DWORD InputSize,
                                       LPVOID Output, DWORD OutputSize, LPDWORD Bytes,
                                       LPOVERLAPPED Overlapped) {
  if (SparseFailAt && Code == FSCTL_QUERY_ALLOCATED_RANGES &&
      ++SparseQueries == SparseFailAt) {
    *Bytes = 0;
    SetLastError(SparseQueryError);
    return FALSE;
  }
  return DeviceIoControl(Handle, Code, Input, InputSize, Output, OutputSize, Bytes, Overlapped);
}

#define DeviceIoControl TestDeviceIoControl
#define wmain OverlayProductionMain
#define WriteFile TestWriteFile
#define MoveFileExW TestMoveFileEx
#define CreateFileW TestCreateFile
#define CreateDirectoryW TestCreateDirectory
#define GetFileTime TestGetFileTime
#define SetFileTime TestSetFileTime
#define SetFileInformationByHandle TestSetFileInfo
#define SetKernelObjectSecurity TestSetKernelSecurity
#define GetFileInformationByHandle TestGetFileInformation
#define GetFileInformationByHandleEx TestDirectoryInfoByHandle
#define calloc TestCalloc
#define DeleteFileW TestDeleteFile
#define RemoveDirectoryW TestRemoveDirectory
#define FindNextFileW TestFindNextFile
#define FindFirstFileExW TestFindFirstFileEx
#define GetFileAttributesW TestGetFileAttributes
#include "../ovlfs.c"
#undef DeviceIoControl
#undef GetFileAttributesW
#undef FindFirstFileExW
#undef FindNextFileW
#undef RemoveDirectoryW
#undef DeleteFileW
#undef calloc
#undef GetFileInformationByHandleEx
#undef GetFileInformationByHandle
#undef SetKernelObjectSecurity
#undef SetFileInformationByHandle
#undef SetFileTime
#undef GetFileTime
#undef CreateDirectoryW
#undef CreateFileW
#undef MoveFileExW
#undef WriteFile
#undef wmain

static OVL_NT_CREATE RealNtCreate;

static NTSTATUS NTAPI PauseAfterStageCreate(PHANDLE Handle, ACCESS_MASK Access,
                                           POBJECT_ATTRIBUTES Object, PIO_STATUS_BLOCK Io,
                                           PLARGE_INTEGER Size, ULONG Attr, ULONG Share,
                                           ULONG Disp, ULONG Options, PVOID Ea, ULONG EaLength) {
  NTSTATUS R = RealNtCreate(Handle, Access, Object, Io, Size, Attr, Share,
                            Disp, Options, Ea, EaLength);
  if (NT_SUCCESS(R) && Disp == FILE_CREATE && (Options & FILE_DIRECTORY_FILE) &&
      !PauseDirectoryWorker()) {
    CloseHandle(*Handle);
    return W32Err(ERROR_TIMEOUT);
  }
  return R;
}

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
  Desc.Handle = Desc.UpperPath ? OpenUnderlying(Desc.UpperPath, FALSE, DELETE | SYNCHRONIZE, 0) :
                               INVALID_HANDLE_VALUE;
  Desc.LowerAttributes = GetLowerAttributes(OldName, &Desc.LowerPath);
  ExpectedMoveMarker = WhiteoutPathOf(OldName);
  NTSTATUS R = STATUS_NO_MEMORY;
  if (Desc.Handle != INVALID_HANDLE_VALUE && Desc.LowerPath && ExpectedMoveMarker)
    R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  if (Desc.Handle != INVALID_HANDLE_VALUE) CloseHandle(Desc.Handle);
  free((PVOID)ExpectedMoveMarker);
  ExpectedMoveMarker = NULL;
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
  PWSTR Displaced = Desc.UpperPath ? StrCat2(Desc.UpperPath, L"-displaced") : NULL;
  PWSTR CopiedChild = Desc.UpperPath ? StrCat2(Desc.UpperPath, L"\\child.txt") : NULL;
  if (!Desc.RelName || !Desc.UpperPath || !Desc.LowerPath || !Marker || !Destination ||
      !Displaced || !CopiedChild)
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
      !Desc.PendingRenameDirectory || wcscmp(Desc.RelName, OldName) ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Upper open failure changed the published rename state: status=0x%08lX\n", (ULONG)R);
    return 11;
  }

  DenySourceOpen = FALSE;
  /* The failed open left its own upper copy, but the name can be reused. */
  HANDLE Witness = Desc.PendingRenameDirectory;
  if (!MoveFileExW(Desc.UpperPath, Displaced, 0) || !CreateDirectoryW(Desc.UpperPath, NULL)) {
    fprintf(stderr, "Could not replace the prepared directory: last=%lu\n", GetLastError());
    return 205;
  }
  R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  if (R != STATUS_FILE_DELETED || Desc.PendingRenameDirectory != Witness ||
      Desc.UpperExists || Desc.Handle != LowerHandle || wcscmp(Desc.RelName, OldName) ||
      GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(CopiedChild) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename retry adopted the replacement directory: status=0x%08lX\n", (ULONG)R);
    return 206;
  }

  if (!RemoveDirectoryW(Desc.UpperPath) || !MoveFileExW(Displaced, Desc.UpperPath, 0)) {
    fprintf(stderr, "Could not restore the prepared directory: last=%lu\n", GetLastError());
    return 207;
  }
  R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  BY_HANDLE_FILE_INFORMATION Info;
  if (!NT_SUCCESS(R) || !Desc.UpperExists || Desc.Handle == LowerHandle || Desc.PendingRenameDirectory ||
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
  free(Displaced);
  free(CopiedChild);
  return 0;
}

/* Retry must reproduce the full ordered list, not identical padding or
   transient backing metadata across two independent directory reads. */
static BOOL SameDirectoryNames(const BYTE *Before, const BYTE *After, ULONG Bytes, BOOL WithoutIds) {
  const ULONG Header = FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf);
  for (ULONG Offset = 0; Offset + sizeof(UINT16) <= Bytes;) {
    const FSP_FSCTL_DIR_INFO *A = (PVOID)(Before + Offset);
    const FSP_FSCTL_DIR_INFO *B = (PVOID)(After + Offset);
    if (A->Size != B->Size)
      return FALSE;
    if (!A->Size)
      return Offset + sizeof(UINT16) == Bytes;
    if (A->Size < Header || A->Size > Bytes - Offset ||
        (WithoutIds && B->FileInfo.IndexNumber) ||
        memcmp(A->FileNameBuf, B->FileNameBuf, A->Size - Header))
      return FALSE;
    Offset += FSP_FSCTL_DEFAULT_ALIGN_UP(A->Size);
  }
  return FALSE;
}

static int TestDirectoryReadFailure(BOOL Upper) {
  OVL_DESC Desc = {0};
  Desc.UpperExists = Upper;
  Desc.UpperPath = g_UpperRoot;
  Desc.LowerPath = g_LowerRoot;
  Desc.LowerAttributes = Upper ? INVALID_FILE_ATTRIBUTES : FILE_ATTRIBUTE_DIRECTORY;
  WCHAR Marker[] = L".";
  static UINT8 Before[65536], After[65536];
  ULONG Size = 0, Bytes = 0;
  NTSTATUS R = OvlReadDirectory(NULL, &Desc, NULL, Marker, Before, sizeof Before, &Size);
  if (!NT_SUCCESS(R) || Size <= sizeof(UINT16))
    return 13;

  FailFindNext = TRUE;
  R = OvlReadDirectory(NULL, &Desc, NULL, NULL, After, sizeof After, &Bytes);
  if (R != W32Err(ERROR_READ_FAULT) || Bytes != 0 || FailFindNext) {
    fprintf(stderr, "Directory read lost the backing error: upper=%d status=0x%08lX bytes=%lu\n",
            Upper, (ULONG)R, Bytes);
    return 14;
  }

  R = OvlReadDirectory(NULL, &Desc, NULL, Marker, After, sizeof After, &Bytes);
  FspFileSystemDeleteDirectoryBuffer(&Desc.DirBuffer);
  if (!NT_SUCCESS(R) || Bytes != Size || !SameDirectoryNames(Before, After, Bytes, FALSE)) {
    fprintf(stderr, "Directory retry reused a partial snapshot: upper=%d status=0x%08lX bytes=%lu expected=%lu\n",
            Upper, (ULONG)R, Bytes, Size);
    return 15;
  }
  DenyDirectoryIds = TRUE;
  Bytes = 0;
  R = OvlReadDirectory(NULL, &Desc, NULL, Marker, After, sizeof After, &Bytes);
  DenyDirectoryIds = FALSE;
  FspFileSystemDeleteDirectoryBuffer(&Desc.DirBuffer);
  if (!NT_SUCCESS(R) || Bytes != Size || !SameDirectoryNames(Before, After, Bytes, TRUE)) {
    fprintf(stderr, "Directory fallback did not preserve the listing without IDs: status=0x%08lX bytes=%lu\n",
            (ULONG)R, Bytes);
    return 15;
  }
  return 0;
}

static int TestDeleteScan(void) {
  OVL_DESC Desc = {0};
  Desc.RelName = L"\\delete-check";
  Desc.UpperPath = StrCat2(g_UpperRoot, L"\\delete-upper-check");
  Desc.LowerAttributes = GetLowerAttributes(Desc.RelName, &Desc.LowerPath);
  Desc.IsDirectory = TRUE;
  PWSTR Marker = WhiteoutPathOf(Desc.RelName);
  PWSTR ChildMarker = WhiteoutPathOf(L"\\delete-check\\child.txt");
  if (!Desc.UpperPath || !Desc.LowerPath || !Marker || !ChildMarker)
    return 16;

  ProbeDelete = TRUE;
  for (int Upper = 0; Upper <= 1; ++Upper) {
    Desc.UpperExists = Upper;
    FailFindNext = TRUE;
    NTSTATUS R = OvlCanDelete(NULL, &Desc, Desc.RelName);
    if (R != W32Err(ERROR_READ_FAULT) || FailFindNext) {
      fprintf(stderr, "Delete scan lost the backing error: upper=%d status=0x%08lX\n", Upper, (ULONG)R);
      return 17;
    }
  }
  Desc.UpperExists = FALSE;
  FailFindNext = TRUE;
  OvlCleanup(NULL, &Desc, Desc.RelName, FspCleanupDelete);
  if (FailFindNext || GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    return 18;

  UnreadableAttributes = ChildMarker;
  NTSTATUS R = OvlCanDelete(NULL, &Desc, Desc.RelName);
  UnreadableAttributes = NULL;
  if (R != W32Err(ERROR_ACCESS_DENIED) ||
      OvlCanDelete(NULL, &Desc, Desc.RelName) != STATUS_DIRECTORY_NOT_EMPTY)
    return 19;

  free(ChildMarker);
  free(Marker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  return 0;
}

static int TestAllocationCleanup(BOOL ReadOnly, BOOL Nonempty) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\allocation-cleanup-probe.bin");
  if (!Path)
    return 24;
  const DWORD WriteAccess = FILE_WRITE_DATA | FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  const DWORD ReadAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  HANDLE Writer = CreateFileW(Path, WriteAccess, OVL_SHARE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    return 25;
  const char Payload[] = "keep the data";
  const DWORD Length = Nonempty ? sizeof Payload : 0;
  DWORD Count = 0;
  /* Keep the native writer open through Cleanup to model a delayed Close. */
  if (Nonempty && (!WriteFile(Writer, Payload, Length, &Count, NULL) || Count != Length))
    return 26;
  FILE_ALLOCATION_INFO Allocation;
  Allocation.AllocationSize.QuadPart = 65536;
  FILE_STANDARD_INFO Before, After;
  if (!SetFileInformationByHandle(Writer, FileAllocationInfo, &Allocation, sizeof Allocation) ||
      !GetFileInformationByHandleEx(Writer, FileStandardInfo, &Before, sizeof Before) ||
      Before.AllocationSize.QuadPart != 65536 || Before.EndOfFile.QuadPart != Length)
    return 27;
  OVL_DESC Desc = {0};
  Desc.UpperExists = TRUE;
  Desc.GrantedAccess = ReadOnly ? ReadAccess : WriteAccess;
  Desc.Handle = ReadOnly ? OpenUnderlying(Path, FALSE, ReadAccess, 0) : Writer;
  if (Desc.Handle == INVALID_HANDLE_VALUE)
    return 28;
  OvlCleanup(NULL, &Desc, NULL, 0);
  if (!GetFileInformationByHandleEx(Writer, FileStandardInfo, &After, sizeof After) ||
      After.AllocationSize.QuadPart != Before.AllocationSize.QuadPart)
    return 29;
  OvlCleanup(NULL, &Desc, NULL, FspCleanupSetAllocationSize);
  if (!GetFileInformationByHandleEx(Writer, FileStandardInfo, &After, sizeof After))
    return 30;
  if (After.EndOfFile.QuadPart != Length || After.AllocationSize.QuadPart < Length ||
      (Nonempty ? After.AllocationSize.QuadPart >= 65536 : After.AllocationSize.QuadPart != 0)) {
    fprintf(stderr, "Allocation survived last cleanup or data length changed: readonly=%d alloc=%lld eof=%lld\n",
            ReadOnly, After.AllocationSize.QuadPart, After.EndOfFile.QuadPart);
    return 31;
  }
  if (Nonempty) {
    LARGE_INTEGER Zero = {0};
    char Data[sizeof Payload];
    if (!SetFilePointerEx(Writer, Zero, NULL, FILE_BEGIN) ||
        !ReadFile(Writer, Data, Length, &Count, NULL) || Count != Length || memcmp(Data, Payload, Length))
      return 32;
  }
  if (ReadOnly)
    CloseHandle(Desc.Handle);
  CloseHandle(Writer);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 33;
}

static OVL_QUERY_DIRECTORY RealNamedQuery;
static NTSTATUS NamedQueryFailure;
static BOOLEAN ForceNamedLegacy;

static NTSTATUS NTAPI TestNamedQuery(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context,
    PIO_STATUS_BLOCK Io, PVOID Buffer, ULONG Size, FILE_INFORMATION_CLASS Class,
    BOOLEAN Single, PUNICODE_STRING Name, BOOLEAN Restart) {
  if (ForceNamedLegacy)
    return STATUS_NOT_SUPPORTED;
  if (NamedQueryFailure) {
    NTSTATUS Result = NamedQueryFailure;
    NamedQueryFailure = 0;
    return Result;
  }
  return RealNamedQuery(File, Event, Apc, Context, Io, Buffer, Size, Class, Single, Name, Restart);
}

static int TestNamedLookup(void) {
  OVL_DESC Parent = {0};
  Parent.RelName = L"\\lookup-check";
  PWSTR Upper = StrCat2(g_UpperRoot, L"\\lookup-check\\shared.txt");
  if (!Upper)
    return 20;
  UINT64 Storage[(sizeof(FSP_FSCTL_DIR_INFO) + MAX_PATH * sizeof(WCHAR) + 7) / 8];
  FSP_FSCTL_DIR_INFO *Info = (PVOID)Storage;
  NTSTATUS R = OvlGetDirInfoByName(NULL, &Parent, L"shared.txt", Info);
  if (!NT_SUCCESS(R) || Info->FileInfo.FileSize != 10)
    return 21;

  const DWORD Errors[] = {ERROR_ACCESS_DENIED, ERROR_READ_FAULT,
                          ERROR_FILE_NOT_FOUND, ERROR_PATH_NOT_FOUND};
  RealNamedQuery = g_QueryDirectory;
  g_QueryDirectory = TestNamedQuery;
  NamedQueryFailure = STATUS_NOT_SUPPORTED;
  R = OvlGetDirInfoByName(NULL, &Parent, L"shared.txt", Info);
  if (!NT_SUCCESS(R) || Info->FileInfo.FileSize != 10 || Info->FileInfo.IndexNumber)
    return 22;
  for (BOOL Legacy = FALSE; Legacy <= TRUE; ++Legacy) {
    ForceNamedLegacy = Legacy;
    LookupPath = Legacy ? Upper : NULL;
    for (SIZE_T I = 0; I < ARRAYSIZE(Errors); ++I) {
      LookupError = Errors[I];
      NamedQueryFailure = Legacy ? 0 : W32Err(LookupError);
      R = OvlGetDirInfoByName(NULL, &Parent, L"shared.txt", Info);
      if (MissingPath(LookupError) ? (!NT_SUCCESS(R) || Info->FileInfo.FileSize != 5)
                                   : (R != W32Err(LookupError))) {
        fprintf(stderr, "Unexpected named lookup: legacy=%d error=%lu status=0x%08lX\n",
                Legacy, LookupError, (ULONG)R);
        return 22;
      }
    }
  }
  LookupPath = NULL;
  ForceNamedLegacy = FALSE;
  g_QueryDirectory = RealNamedQuery;
  free(Upper);
  R = OvlGetDirInfoByName(NULL, &Parent, L"absent.txt", Info);
  return R == STATUS_OBJECT_NAME_NOT_FOUND ? 0 : 23;
}

static int TestRenameLookupError(void) {
  static const WCHAR OldName[] = L"\\rename-lookup-src.txt";
  static const WCHAR NewName[] = L"\\rename-lookup-dst.txt";
  OVL_DESC Desc = {0};
  Desc.RelName = StrDup(OldName);
  Desc.UpperPath = StrCat2(g_UpperRoot, OldName);
  Desc.UpperExists = TRUE;
  Desc.LowerAttributes = INVALID_FILE_ATTRIBUTES;
  PWSTR UpperDestination = StrCat2(g_UpperRoot, NewName);
  PWSTR LowerDestination = StrCat2(g_LowerRoot, NewName);
  if (!Desc.RelName || !Desc.UpperPath || !UpperDestination || !LowerDestination)
    return 34;
  PCWSTR Paths[] = {UpperDestination, LowerDestination};
  for (SIZE_T I = 0; I < ARRAYSIZE(Paths); ++I) {
    UnreadableAttributes = Paths[I];
    NTSTATUS R = OvlRename(NULL, &Desc, OldName, NewName, TRUE);
    UnreadableAttributes = NULL;
    if (R != W32Err(ERROR_ACCESS_DENIED) || wcscmp(Desc.RelName, OldName) ||
        GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(UpperDestination) != INVALID_FILE_ATTRIBUTES) {
      fprintf(stderr, "Rename ignored destination lookup error: layer=%zu status=0x%08lX\n",
              I, (ULONG)R);
      return 35;
    }
  }

  Desc.Handle = OpenUnderlying(Desc.UpperPath, FALSE, DELETE | SYNCHRONIZE, 0);
  if (Desc.Handle == INVALID_HANDLE_VALUE)
    return 36;
  NTSTATUS R = OvlRename(NULL, &Desc, OldName, NewName, TRUE);
  CloseHandle(Desc.Handle);
  if (!NT_SUCCESS(R) || wcscmp(Desc.RelName, NewName))
    return 36;
  free(Desc.RelName);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  free(UpperDestination);
  free(LowerDestination);
  return 0;
}

static int TestRenameLateLowerDirectory(void) {
  static WCHAR Old[] = L"\\rename-late-source", New[] = L"\\rename-late-target";
  PWSTR OldUpper = StrCat2(g_UpperRoot, Old);
  PWSTR NewUpper = StrCat2(g_UpperRoot, New);
  PWSTR NewLower = StrCat2(g_LowerRoot, New);
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!OldUpper || !NewUpper || !NewLower)
    goto Done;
  DWORD Attr = GetFileAttributesW(NewLower);
  if (Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_DIRECTORY))
    goto Done;
  R = OvlOpen(NULL, Old, FILE_DIRECTORY_FILE, ProbeAccess | DELETE, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    goto Done;

  Step = 2;
  for (int Replace = 0; Replace <= 1; ++Replace) {
    /* Simulate an absent first observation followed by the real lower directory. */
    MissingAttributesOnce = NewLower;
    R = OvlRename(NULL, Context, Old, New, !!Replace);
    BOOLEAN Hidden;
    if (MissingAttributesOnce || R != (Replace ? STATUS_ACCESS_DENIED : STATUS_OBJECT_NAME_COLLISION) ||
        wcscmp(((OVL_DESC *)Context)->RelName, Old) ||
        GetFileAttributesW(OldUpper) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(NewUpper) != INVALID_FILE_ATTRIBUTES ||
        !NT_SUCCESS(QueryWhiteout(Old, &Hidden)) || Hidden ||
        !NT_SUCCESS(QueryWhiteout(New, &Hidden)) || Hidden)
      goto Done;
  }

  Step = 3;
  R = MakeWhiteout(New);
  if (!NT_SUCCESS(R))
    goto Done;
  R = OvlRename(NULL, Context, Old, New, FALSE);
  BOOLEAN Hidden;
  if (!NT_SUCCESS(R) || wcscmp(((OVL_DESC *)Context)->RelName, New) ||
      GetFileAttributesW(OldUpper) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(NewUpper) == INVALID_FILE_ATTRIBUTES ||
      !NT_SUCCESS(QueryWhiteout(New, &Hidden)) || !Hidden)
    goto Done;
  Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Late lower directory rename: step=%d status=%08lX Win32=%lu\n",
            Step, (ULONG)R, GetLastError());
  MissingAttributesOnce = NULL;
  if (Context) OvlClose(NULL, Context);
  free(NewLower);
  free(NewUpper);
  free(OldUpper);
  return Step;
}

static int TestCreateLookupError(void) {
  static const WCHAR Name[] = L"\\create-lookup.txt";
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  PWSTR Lower = StrCat2(g_LowerRoot, Name);
  if (!Upper || !Lower)
    return 37;

  PCWSTR Paths[] = {Upper, Lower};
  for (SIZE_T I = 0; I < ARRAYSIZE(Paths); ++I) {
    PVOID Context = NULL;
    FSP_FSCTL_OPEN_FILE_INFO Info = {0};
    UnreadableAttributes = Paths[I];
    NTSTATUS R = OvlCreate(NULL, Name, FILE_NON_DIRECTORY_FILE, ProbeAccess,
                          FILE_ATTRIBUTE_NORMAL, NULL, 0, &Context, &Info.FileInfo);
    UnreadableAttributes = NULL;
    if (Context)
      OvlClose(NULL, Context);
    if (R != W32Err(ERROR_ACCESS_DENIED) || Context ||
        GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES) {
      fprintf(stderr, "Create ignored lookup error: layer=%zu status=0x%08lX\n", I, (ULONG)R);
      return 38;
    }
  }

  free(Upper);
  free(Lower);
  return 0;
}

static int TestOpenLookupError(void) {
  static const WCHAR Dir[] = L"\\open-lookup";
  static const WCHAR Child[] = L"\\open-lookup\\new.txt";
  PWSTR Upper = StrCat2(g_UpperRoot, Dir);
  PWSTR Lower = StrCat2(g_LowerRoot, Dir);
  if (!Upper || !Lower)
    return 39;

  PVOID Context = NULL;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  UnreadableAttributes = Lower;
  NTSTATUS R = OvlOpen(NULL, Dir, FILE_DIRECTORY_FILE, ProbeAccess, &Context, &Info.FileInfo);
  UnreadableAttributes = NULL;
  if (Context)
    OvlClose(NULL, Context);
  if (R != W32Err(ERROR_ACCESS_DENIED) || Context) {
    fprintf(stderr, "Open lost the lower attribute error: status=0x%08lX\n", (ULONG)R);
    return 40;
  }

  PCWSTR Paths[] = {Upper, Lower};
  for (SIZE_T I = 0; I < ARRAYSIZE(Paths); ++I) {
    UnreadableAttributes = Paths[I];
    R = EnsureUpperParents(Child);
    UnreadableAttributes = NULL;
    if (R != W32Err(ERROR_ACCESS_DENIED) ||
        GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES) {
      fprintf(stderr, "Parent copy-up ignored a lookup error: layer=%zu status=0x%08lX\n",
              I, (ULONG)R);
      return 41;
    }
  }

  free(Upper);
  free(Lower);
  return 0;
}

static int TestDeletePublication(BOOL Directory, BOOL Link) {
  static WCHAR FileName[] = L"\\delete-publication.txt";
  static WCHAR DirName[] = L"\\delete-publication-dir";
  static WCHAR FileLink[] = L"\\delete-upper-file-link";
  static WCHAR DirLink[] = L"\\delete-upper-dir-link";
  PWSTR Name = Link ? (Directory ? DirLink : FileLink) : (Directory ? DirName : FileName);
  OVL_DESC Desc = {0};
  Desc.RelName = Name;
  Desc.UpperPath = StrCat2(g_UpperRoot, Name);
  Desc.LowerAttributes = GetLowerAttributes(Name, &Desc.LowerPath);
  Desc.UpperExists = TRUE;
  Desc.IsDirectory = Directory;
  Desc.IsLink = Link;
  PWSTR Marker = WhiteoutPathOf(Name);
  if (!Desc.UpperPath || !Desc.LowerPath || !Marker)
    return 42;

  DWORD Attributes = 0;
  if (!Directory) {
    if (!Link && !SetFileAttributesW(Desc.UpperPath, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
      return 42;
    Attributes = GetFileAttributesW(Desc.UpperPath);
    Desc.Handle = OpenUnderlying(Desc.UpperPath, FALSE,
                                 DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 FILE_OPEN_REPARSE_POINT);
    if (Attributes == INVALID_FILE_ATTRIBUTES || Desc.Handle == INVALID_HANDLE_VALUE)
      return 42;
  }

  BlockedMarker = Marker;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  BlockedMarker = NULL;
  if (GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Marker creation failure removed the upper entry: directory=%d link=%d\n",
            Directory, Link);
    return 43;
  }

  BlockedDelete = Desc.UpperPath;
  ExpectedDeleteMarker = Marker;
  for (int Existing = 0; Existing <= 1; ++Existing) {
    if (Existing && !NT_SUCCESS(MakeWhiteout(Name)))
      return 44;
    SawDeleteMarker = FALSE;
    OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
    DWORD After = GetFileAttributesW(Desc.UpperPath);
    if (!SawDeleteMarker || After == INVALID_FILE_ATTRIBUTES ||
        (Attributes && After != Attributes) ||
        (GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES) != Existing) {
      fprintf(stderr, "Unexpected marker after a failed backing delete: existing=%d\n", Existing);
      return 45;
    }
  }
  BlockedDelete = NULL;
  ExpectedDeleteMarker = NULL;
  if (!DeleteFileW(Marker))
    return 46;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  if (Desc.Handle)
    CloseHandle(Desc.Handle);
  if (GetFileAttributesW(Desc.UpperPath) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Desc.LowerPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    return 47;

  free(Marker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  return 0;
}

static BOOL RecoverMovedDeleteStage(PCWSTR Staged) {
  PWSTR Child = StrCat2(Staged, L"\\" WHITEOUT_DIR L"\\child.txt");
  if (!Child)
    return FALSE;
  BOOL Committed = GetFileAttributesW(ExpectedDeleteMarker) != INVALID_FILE_ATTRIBUTES &&
      GetFileAttributesW(Child) != INVALID_FILE_ATTRIBUTES;
  free(Child);
  if (!Committed)
    return FALSE;
  CleanCopyStages();
  return GetFileAttributesW(Staged) == INVALID_FILE_ATTRIBUTES &&
      GetLastError() == ERROR_FILE_NOT_FOUND &&
      GetFileAttributesW(ExpectedDeleteMarker) != INVALID_FILE_ATTRIBUTES;
}

static int TestStagedDirectoryDelete(BOOL Recover) {
  static WCHAR Normal[] = L"\\delete-staged", RecoverName[] = L"\\delete-staged-recovered";
  PWSTR Name = Recover ? RecoverName : Normal;
  PWSTR Child = StrCat2(Name, L"\\child.txt");
  if (!Child)
    return 48;
  OVL_DESC Desc = {0};
  Desc.RelName = Name;
  Desc.UpperPath = StrCat2(g_UpperRoot, Name);
  Desc.LowerAttributes = GetLowerAttributes(Name, &Desc.LowerPath);
  Desc.UpperExists = TRUE;
  Desc.IsDirectory = TRUE;
  PWSTR Marker = WhiteoutPathOf(Name);
  PWSTR ChildMarker = WhiteoutPathOf(Child);
  NTSTATUS ChildStatus = MakeWhiteout(Child);
  free(Child);
  if (!Desc.UpperPath || !Desc.LowerPath || !Marker || !ChildMarker ||
      !NT_SUCCESS(ChildStatus))
    return 48;

  BlockedDelete = Desc.UpperPath;
  ExpectedDeleteMarker = Marker;
  SawDeleteMarker = FALSE;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  BlockedDelete = NULL;
  ExpectedDeleteMarker = NULL;
  if (!SawDeleteMarker || GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(ChildMarker) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Failed directory removal lost its child marker\n");
    return 49;
  }

  ExpectedDeleteMarker = Marker;
  RecoveredDeleteStage = FALSE;
  RecoverAfterDeleteMove = Recover;
  KeepStagedMarkers = !Recover;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  KeepStagedMarkers = RecoverAfterDeleteMove = FALSE;
  ExpectedDeleteMarker = NULL;
  if (Recover && !RecoveredDeleteStage) {
    fprintf(stderr, "Startup cleanup did not finish the already detached directory\n");
    return 50;
  }
  if (GetFileAttributesW(Desc.UpperPath) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Desc.LowerPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    return 50;
  free(Marker);
  free(ChildMarker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  return 0;
}

static int TestDeleteUnknownLower(BOOL Directory) {
  static WCHAR FileName[] = L"\\delete-uncertain.txt";
  static WCHAR DirName[] = L"\\delete-uncertain-dir";
  PWSTR Name = Directory ? DirName : FileName;
  PWSTR Lower = StrCat2(g_LowerRoot, Name);
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Lower || !Upper)
    return 51;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  UnreadableAttributes = Lower;
  NTSTATUS R = OvlOpen(NULL, Name, Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE,
                       ProbeAccess | DELETE, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    return 52;

  NTSTATUS Check = OvlCanDelete(NULL, Context, Name);
  OvlCleanup(NULL, Context, Name, FspCleanupDelete);
  UnreadableAttributes = NULL;
  if (GetFileAttributesW(Upper) == INVALID_FILE_ATTRIBUTES || Check != W32Err(ERROR_ACCESS_DENIED)) {
    fprintf(stderr, "Delete did not preserve indeterminate lower state: directory=%d status=0x%08lX\n",
            Directory, (ULONG)Check);
    return 53;
  }

  Check = OvlCanDelete(NULL, Context, Name);
  if (Check != (Directory ? STATUS_DIRECTORY_NOT_EMPTY : STATUS_SUCCESS))
    return 54;
  OvlCleanup(NULL, Context, Name, FspCleanupDelete);
  OvlClose(NULL, Context);
  BOOLEAN Hidden;
  if ((GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES) != Directory ||
      GetFileAttributesW(Lower) == INVALID_FILE_ATTRIBUTES ||
      !NT_SUCCESS(QueryWhiteout(Name, &Hidden)) || Hidden != !Directory)
    return 55;

  free(Upper);
  free(Lower);
  return 0;
}

static int TestRenameUnknownLower(BOOL Directory) {
  static WCHAR OldFile[] = L"\\rename-uncertain.txt", NewFile[] = L"\\rename-checked.txt";
  static WCHAR OldDir[] = L"\\rename-uncertain-dir", NewDir[] = L"\\rename-checked-dir";
  PWSTR Old = Directory ? OldDir : OldFile;
  PWSTR New = Directory ? NewDir : NewFile;
  PWSTR Lower = StrCat2(g_LowerRoot, Old);
  PWSTR Upper = StrCat2(g_UpperRoot, Old);
  PWSTR Destination = StrCat2(g_UpperRoot, New);
  if (!Lower || !Upper || !Destination)
    return 56;

  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  UnreadableAttributes = Lower;
  NTSTATUS R = OvlOpen(NULL, Old, Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE,
                       ProbeAccess | (Directory ? 0 : DELETE), &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    return 57;
  R = OvlRename(NULL, Context, Old, New, FALSE);
  UnreadableAttributes = NULL;
  BOOLEAN Hidden;
  if (R != W32Err(ERROR_ACCESS_DENIED) || GetFileAttributesW(Upper) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES ||
      !NT_SUCCESS(QueryWhiteout(Old, &Hidden)) || Hidden) {
    fprintf(stderr, "Rename ignored unknown lower source: directory=%d status=0x%08lX\n", Directory, (ULONG)R);
    return 58;
  }

  R = OvlRename(NULL, Context, Old, New, FALSE);
  OvlClose(NULL, Context);
  if (!NT_SUCCESS(R) || !NT_SUCCESS(QueryWhiteout(Old, &Hidden)) || !Hidden ||
      GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename retry failed: directory=%d status=0x%08lX\n", Directory, (ULONG)R);
    return 59;
  }
  free(Lower);
  free(Upper);
  free(Destination);
  return 0;
}

static int TestReplacementLowerLookup(void) {
  static WCHAR Old[] = L"\\replace-check-src.txt", New[] = L"\\replace-check-dst.txt";
  PWSTR OldUpper = StrCat2(g_UpperRoot, Old);
  PWSTR NewUpper = StrCat2(g_UpperRoot, New);
  PWSTR Lower = StrCat2(g_LowerRoot, New);
  if (!OldUpper || !NewUpper || !Lower)
    return 60;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  NTSTATUS R = OvlOpen(NULL, Old, FILE_NON_DIRECTORY_FILE, ProbeAccess | DELETE, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    return 61;

  UnreadableAttributes = Lower;
  R = OvlRename(NULL, Context, Old, New, TRUE);
  UnreadableAttributes = NULL;
  OVL_DESC *Desc = Context;
  if (R != W32Err(ERROR_ACCESS_DENIED) || wcscmp(Desc->RelName, Old) ||
      GetFileAttributesW(OldUpper) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(NewUpper) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename replaced a destination with unreadable lower metadata: status=0x%08lX\n", (ULONG)R);
    return 62;
  }

  R = OvlRename(NULL, Context, Old, New, TRUE);
  if (!NT_SUCCESS(R) || wcscmp(Desc->RelName, New) ||
      Desc->LowerAttributes == INVALID_FILE_ATTRIBUTES ||
      !Desc->LowerPath || wcscmp(Desc->LowerPath, Lower))
    return 63;
  OvlClose(NULL, Context);
  free(OldUpper);
  free(NewUpper);
  free(Lower);
  return 0;
}

static int TestOverwriteAllocation(BOOL RealLimit) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\overwrite-allocation-probe");
  if (!Path)
    return 64;
  HANDLE Writer = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                              NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    return 65;
  const char Payload[] = "do not truncate on failed reservation";
  DWORD Count;
  if (!WriteFile(Writer, Payload, sizeof Payload, &Count, NULL) || Count != sizeof Payload)
    return 66;
  OVL_DESC Desc = {0};
  Desc.UpperExists = TRUE;
  Desc.UpperPath = Path;
  Desc.Handle = Writer;
  Desc.GrantedAccess = FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE;
  FSP_FSCTL_FILE_INFO Info = {0};
  if (RealLimit) {
    const UINT64 Requested = 268435456ull + 4096;
    UNICODE_STRING Name = {0};
    Name.Buffer = L"";
    OBJECT_ATTRIBUTES Obj;
    InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, Writer, NULL);
    IO_STATUS_BLOCK Io = {0};
    LARGE_INTEGER Allocation, DirectSize, OverlaySize, Zero = {0};
    Allocation.QuadPart = (LONGLONG)Requested;
    HANDLE Native;
    NTSTATUS Direct = g_NtCreate(&Native, Desc.GrantedAccess, &Obj, &Io, &Allocation,
        FILE_ATTRIBUTE_NORMAL, OVL_SHARE, FILE_OVERWRITE,
        FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT,
        NULL, 0);
    if (NT_SUCCESS(Direct))
      CloseHandle(Native);
    if (Direct != STATUS_DISK_FULL || !GetFileSizeEx(Writer, &DirectSize) ||
        !SetFilePointerEx(Writer, Zero, NULL, FILE_BEGIN) ||
        !WriteFile(Writer, Payload, sizeof Payload, &Count, NULL) || Count != sizeof Payload ||
        !SetEndOfFile(Writer))
      return 67;
    NTSTATUS R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_NORMAL, FALSE, Requested, &Info);
    if (R != Direct || Desc.Handle != Writer || !GetFileSizeEx(Writer, &OverlaySize) ||
        OverlaySize.QuadPart != DirectSize.QuadPart) {
      fprintf(stderr, "Backing allocation mismatch: direct=0x%08lX overlay=0x%08lX\n",
              (ULONG)Direct, (ULONG)R);
      return 67;
    }
    printf("Allocation limit: native and overlay return 0x%08lX, EOF=%lld\n",
           (ULONG)Direct, DirectSize.QuadPart);
  }

  NTSTATUS R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, FALSE, 65536, &Info);
  if (!NT_SUCCESS(R) || Info.FileSize != 0 || Info.AllocationSize < 65536 ||
      !(Info.FileAttributes & FILE_ATTRIBUTE_HIDDEN)) {
    fprintf(stderr, "Backing overwrite lost its reservation: status=0x%08lX size=%llu allocation=%llu\n",
            (ULONG)R, Info.FileSize, Info.AllocationSize);
    return 68;
  }
  /* Native supersede cannot omit an existing hidden/system attribute. */
  R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, TRUE, 0, &Info);
  if (!NT_SUCCESS(R) ||
      (Info.FileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE)) !=
          (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE)) {
    fprintf(stderr, "Backing supersede failed: status=0x%08lX attributes=0x%lx\n",
            (ULONG)R, Info.FileAttributes);
    return 68;
  }
  CloseHandle(Desc.Handle);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 69;
}

static int TestCopyDirectoryMetadata(void) {
  const WCHAR Name[] = L"\\copy-directory-time";
  PWSTR Dst = StrCat2(g_UpperRoot, Name);
  if (!Dst)
    return 93;

  FailCopySourceTime = TRUE;
  NTSTATUS R = EnsureUpperDir(Name);
  FailCopySourceTime = FALSE;
  if (R != W32Err(ERROR_READ_FAULT) || GetFileAttributesW(Dst) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Read failure published a copied directory: status=0x%08lX\n", (ULONG)R);
    return 94;
  }

  DirectoryCollisionPath = Dst;
  DirectoryCollisionFile = TRUE;
  R = EnsureUpperDir(Name);
  DirectoryCollisionPath = NULL;
  if (R != STATUS_OBJECT_PATH_NOT_FOUND || !DeleteFileW(Dst)) {
    fprintf(stderr, "Directory copy-up accepted a colliding upper file: status=0x%08lX\n", (ULONG)R);
    return 95;
  }

  DirectoryCollisionPath = Dst;
  DirectoryCollisionFile = FALSE;
  R = EnsureUpperDir(Name);
  DirectoryCollisionPath = NULL;
  DWORD Attr = GetFileAttributesW(Dst);
  if (!NT_SUCCESS(R) || Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_HIDDEN) ||
      !RemoveDirectoryW(Dst)) {
    fprintf(stderr, "Directory copy-up changed the winning directory: status=0x%08lX\n", (ULONG)R);
    return 96;
  }
  free(Dst);
  return NT_SUCCESS(EnsureUpperDir(Name)) ? 0 : 97;
}

static int TestCopySourceTimeError(void) {
  const WCHAR Name[] = L"\\copy-source-time.txt";
  PWSTR Src = StrCat2(g_LowerRoot, Name);
  PWSTR Dst = StrCat2(g_UpperRoot, Name);
  if (!Src || !Dst)
    return 89;

  DWORD Attr = GetFileAttributesW(Src);
  if (Attr == INVALID_FILE_ATTRIBUTES)
    return 90;
  FailCopySourceTime = TRUE;
  NTSTATUS R = CopyFileRaw(Src, Attr, Dst);
  FailCopySourceTime = FALSE;
  if (R != W32Err(ERROR_READ_FAULT) || GetFileAttributesW(Dst) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Copy-up published a file without its source timestamps: status=0x%08lX\n", (ULONG)R);
    return 91;
  }
  R = CopyFileRaw(Src, Attr, Dst);
  free(Src);
  free(Dst);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Copy-up retry failed: status=0x%08lX\n", (ULONG)R);
    return 92;
  }
  return 0;
}

static int TestAppendInterleaving(BOOL Async) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\append-interleaving-probe");
  if (!Path)
    return 83;
  HANDLE Writer = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                              NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    return 84;
  DWORD Count;
  if (!WriteFile(Writer, "seed", 4, &Count, NULL) || Count != 4)
    return 85;
  HANDLE Appender = CreateFileW(Path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
                                (Async ? 0 : SYNCHRONIZE), OVL_SHARE, NULL, OPEN_EXISTING,
                                Async ? FILE_FLAG_OVERLAPPED : FILE_ATTRIBUTE_NORMAL, NULL);
  if (Appender == INVALID_HANDLE_VALUE)
    return 86;

  OVL_DESC Desc = {0};
  Desc.Handle = Appender;
  Desc.GrantedAccess = Async ? 0 : SYNCHRONIZE;
  FSP_FSCTL_FILE_INFO Info = {0};
  ULONG Transferred;
  char Data[] = "overlay";
  AppendProbeFile = Appender;
  InterleavedWriter = Writer;
  NTSTATUS R = OvlWrite(NULL, &Desc, Data, (UINT64)-1, 7, TRUE, FALSE, &Transferred, &Info);
  AppendProbeFile = InterleavedWriter = NULL;
  const LARGE_INTEGER Zero = {0};
  char Snapshot[17] = {0};
  if (!NT_SUCCESS(R) || Transferred != 7 || Info.FileSize != 16 ||
      !SetFilePointerEx(Writer, Zero, NULL, FILE_BEGIN) ||
      !ReadFile(Writer, Snapshot, sizeof Snapshot, &Count, NULL) || Count != 16 ||
      memcmp(Snapshot, "seedotheroverlay", 16)) {
    fprintf(stderr, "Interleaved append lost data: async=%d status=0x%08lX size=%llu\n",
            Async, (ULONG)R, Info.FileSize);
    return 87;
  }
  CloseHandle(Appender);
  CloseHandle(Writer);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 88;
}

static int TestConstrainedWrites(void) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\constrained-write-probe");
  if (!Path)
    return 78;
  HANDLE File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                            NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return 79;

  DWORD Count = 0;
  if (!WriteFile(File, "12345", 5, &Count, NULL) || Count != 5)
    return 80;
  OVL_DESC Desc = {0};
  Desc.Handle = File;
  Desc.GrantedAccess = SYNCHRONIZE;
  FSP_FSCTL_FILE_INFO Info;
  char Payload[] = "abcdefgh";
  const struct {
    UINT64 Offset;
    ULONG Length;
    BOOLEAN Append, Constrained;
    ULONG Written, Size;
    const char *Contents;
  } Cases[] = {
    {0, 8, FALSE, TRUE, 5, 5, "abcde"},
    {3, 4, FALSE, TRUE, 2, 5, "abcab"},
    {5, 1, FALSE, TRUE, 0, 5, "abcab"},
    {7, 1, FALSE, TRUE, 0, 5, "abcab"},
    {(UINT64)-1, 1, TRUE, TRUE, 0, 5, "abcab"},
    {(UINT64)-1, 1, TRUE, FALSE, 1, 6, "abcaba"},
  };
  const LARGE_INTEGER Zero = {0};
  for (SIZE_T I = 0; I < sizeof Cases / sizeof Cases[0]; ++I) {
    ULONG Transferred;
    char Data[sizeof Payload] = {0};
    NTSTATUS R = OvlWrite(NULL, &Desc, Payload, Cases[I].Offset, Cases[I].Length,
                          Cases[I].Append, Cases[I].Constrained, &Transferred, &Info);
    if (!NT_SUCCESS(R) || Transferred != Cases[I].Written || Info.FileSize != Cases[I].Size ||
        !SetFilePointerEx(File, Zero, NULL, FILE_BEGIN) ||
        !ReadFile(File, Data, sizeof Data, &Count, NULL) || Count != Cases[I].Size ||
        memcmp(Data, Cases[I].Contents, Count)) {
      fprintf(stderr, "Write at EOF boundary: case=%zu status=0x%08lX bytes=%lu\n",
              I, (ULONG)R, Transferred);
      return 81;
    }
  }

  CloseHandle(File);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 82;
}

static int TestBasicInfoUpdate(void) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\basic-info-probe");
  if (!Path)
    return 72;
  HANDLE File = CreateFileW(Path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                            OVL_SHARE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return 73;

  OVL_DESC Desc = {0};
  Desc.Handle = File;
  Desc.UpperPath = Path;
  Desc.UpperExists = TRUE;
  FSP_FSCTL_FILE_INFO Before, After;
  if (!NT_SUCCESS(OvlGetFileInfo(NULL, &Desc, &Before)))
    return 74;
  const UINT64 Time = 132539328000000000ull;
  FailedBasicInfoHandle = File;
  NTSTATUS R = OvlSetBasicInfo(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, 0, 0, Time, 0, &After);
  FailedBasicInfoHandle = NULL;
  if (R != W32Err(ERROR_WRITE_FAULT) ||
      !NT_SUCCESS(OvlGetFileInfo(NULL, &Desc, &After)) ||
      After.FileAttributes != Before.FileAttributes || After.LastWriteTime != Before.LastWriteTime) {
    fprintf(stderr, "Failed timestamp update changed file metadata: status=0x%08lX\n", (ULONG)R);
    return 75;
  }
  if (!NT_SUCCESS(OvlSetBasicInfo(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, 0, 0, Time, 0, &After)) ||
      !(After.FileAttributes & FILE_ATTRIBUTE_HIDDEN) || After.LastWriteTime != Time ||
      !NT_SUCCESS(OvlSetBasicInfo(NULL, &Desc, INVALID_FILE_ATTRIBUTES, 0, 0, Time + 10000000, 0, &After)) ||
      !(After.FileAttributes & FILE_ATTRIBUTE_HIDDEN) || After.LastWriteTime != Time + 10000000 ||
      !NT_SUCCESS(OvlSetBasicInfo(NULL, &Desc, 0, 0, 0, 0, 0, &After)) ||
      (After.FileAttributes & FILE_ATTRIBUTE_HIDDEN) || After.LastWriteTime != Time + 10000000) {
    fprintf(stderr, "Metadata retry or partial update did not preserve the requested fields\n");
    return 76;
  }
  CloseHandle(File);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 77;
}

static int TestCreateRollback(BOOL Directory) {
  static WCHAR FileName[] = L"\\create-rollback.txt", DirName[] = L"\\create-rollback-dir";
  PWSTR Name = Directory ? DirName : FileName;
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Upper || !NT_SUCCESS(MakeWhiteout(Name)))
    return 70;

  for (int I = 0; I < 2; ++I) {
    PVOID Context = NULL;
    FSP_FSCTL_OPEN_FILE_INFO Info = {0};
    FailAllocationOfSize = I ? 0 : sizeof(OVL_DESC);
    FailNewFileInfo = I != 0;
    NTSTATUS R = OvlCreate(NULL, Name, Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE,
                           ProbeAccess, FILE_ATTRIBUTE_NORMAL, NULL, 0, &Context, &Info.FileInfo);
    FailAllocationOfSize = 0;
    FailNewFileInfo = FALSE;
    if (Context)
      OvlClose(NULL, Context);
    BOOLEAN Hidden;
    if (R != (I ? W32Err(ERROR_READ_FAULT) : STATUS_NO_MEMORY) || Context ||
        GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES ||
        !NT_SUCCESS(QueryWhiteout(Name, &Hidden)) || !Hidden) {
      fprintf(stderr, "Create failure changed backing state: directory=%d phase=%d status=0x%08lX\n",
              Directory, I, (ULONG)R);
      return 71;
    }
  }

  free(Upper);
  return 0;
}

static BOOL TestLinkRecovery(HANDLE Stage) {
  FILE_STANDARD_INFO Info;
  if (!GetFileInformationByHandleEx(Stage, FileStandardInfo, &Info, sizeof Info))
    return FALSE;
  PWSTR Abandoned = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR
      L"\\00000000-0000000000000000-00000000.lnk");
  if (!Abandoned)
    return FALSE;
  BOOL Ok;
  if (Info.Directory)
    Ok = CreateDirectoryW(Abandoned, NULL);
  else {
    HANDLE H = CreateFileW(Abandoned, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    Ok = H != INVALID_HANDLE_VALUE;
    if (Ok)
      CloseHandle(H);
  }
  if (Ok) {
    CleanCopyStages();
    Ok = GetFileAttributesW(Abandoned) == INVALID_FILE_ATTRIBUTES &&
        GetLastError() == ERROR_FILE_NOT_FOUND &&
        GetFileInformationByHandleEx(Stage, FileStandardInfo, &Info, sizeof Info) &&
        !Info.DeletePending;
  }
  free(Abandoned);
  return Ok;
}

static NTSTATUS NTAPI DenyEaWrite(HANDLE H, PIO_STATUS_BLOCK Io, PVOID B, ULONG L);

static int TestLowerLinkRollback(BOOL Directory, BOOL EaFailure, BOOL StreamFailure) {
  static WCHAR OldFile[] = L"\\lower-move-file", NewFile[] = L"\\lower-move-file-dest";
  static WCHAR OldDir[] = L"\\lower-move-dir", NewDir[] = L"\\lower-move-dir-dest";
  PWSTR Old = Directory ? OldDir : OldFile, New = Directory ? NewDir : NewFile;
  PVOID Context = NULL;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  NTSTATUS R = OvlOpen(NULL, Old, FILE_OPEN_REPARSE_POINT |
                        (Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE),
                        DELETE | ProbeAccess, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Cannot open lower link for rename probe: 0x%08lX\n", (ULONG)R);
    return 107;
  }
  OVL_DESC *Desc = Context;
  PWSTR Marker = WhiteoutPathOf(Old), Destination = StrCat2(g_UpperRoot, New);
  if (!Marker || !Destination)
    return 108;

  OVL_SET_EA SetEa = g_SetEa;
  PWSTR StreamPath = NULL;
  if (EaFailure)
    g_SetEa = DenyEaWrite;
  else if (StreamFailure) {
    StreamPath = StrCat2(Desc->LowerPath, L":LinkMeta:$DATA");
    if (!StreamPath)
      return 108;
    FailedStreamPath = StreamPath;
  } else
    FailLinkPublication = TRUE;
  SawSafeLinkRecovery = FALSE;
  R = OvlRename(NULL, Desc, Old, New, FALSE);
  FailLinkPublication = FALSE;
  g_SetEa = SetEa;
  FailedStreamPath = NULL;
  free(StreamPath);
  if (!EaFailure && !StreamFailure && !SawSafeLinkRecovery) {
    fprintf(stderr, "Startup cleanup did not preserve the active lower %s link stage\n",
            Directory ? "directory" : "file");
    return 109;
  }
  NTSTATUS Expected = EaFailure ? STATUS_ACCESS_DENIED :
      W32Err(StreamFailure ? ERROR_READ_FAULT : ERROR_SHARING_VIOLATION);
  if (R != Expected || Desc->UpperExists ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Failed lower link rename lost rollback state: 0x%08lX\n", (ULONG)R);
    return 109;
  }
  PWSTR Pattern = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR L"\\*.lnk");
  if (!Pattern)
    return 110;
  WIN32_FIND_DATAW Data;
  HANDLE Find = Pattern ? FindFirstFileW(Pattern, &Data) : INVALID_HANDLE_VALUE;
  free(Pattern);
  if (Find != INVALID_HANDLE_VALUE) {
    FindClose(Find);
    return 110;
  }

  free(Destination);
  free(Marker);
  OvlClose(NULL, Context);
  return 0;
}

static int RawLinkControl(PCWSTR Mode, PCWSTR Name, PCWSTR Target, BOOLEAN Directory) {
  LINK_BUFFER Expected = {0}, Actual;
  DWORD Tag = Directory ? IO_REPARSE_TAG_MOUNT_POINT : IO_REPARSE_TAG_SYMLINK;
  const WCHAR Print[] = L"raw-link-test";
  WCHAR Substitute[MAX_PATH * 2];
  PCWSTR DosTarget = wcsncmp(Target, L"\\\\?\\", 4) == 0 ? Target + 4 : Target;
  int Count = swprintf_s(Substitute, ARRAYSIZE(Substitute), L"\\??\\%ls", DosTarget);
  if (Count < 0)
    return 111;
  USHORT TargetBytes = (USHORT)(Count * sizeof(WCHAR));
  USHORT PrintOffset = TargetBytes + sizeof(WCHAR);
  DWORD Start;
  PWSTR Path;
  Expected.Data.ReparseTag = Tag;
  if (Directory) {
    Start = FIELD_OFFSET(REPARSE_DATA_BUFFER, MountPointReparseBuffer.PathBuffer);
    Expected.Data.MountPointReparseBuffer.SubstituteNameLength = TargetBytes;
    Expected.Data.MountPointReparseBuffer.PrintNameOffset = PrintOffset;
    Expected.Data.MountPointReparseBuffer.PrintNameLength = sizeof Print - sizeof(WCHAR);
    Path = Expected.Data.MountPointReparseBuffer.PathBuffer;
  } else {
    Start = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
    Expected.Data.SymbolicLinkReparseBuffer.SubstituteNameLength = TargetBytes;
    Expected.Data.SymbolicLinkReparseBuffer.PrintNameOffset = PrintOffset;
    Expected.Data.SymbolicLinkReparseBuffer.PrintNameLength = sizeof Print - sizeof(WCHAR);
    Path = Expected.Data.SymbolicLinkReparseBuffer.PathBuffer;
  }
  memcpy(Path, Substitute, PrintOffset);
  memcpy((PBYTE)Path + PrintOffset, Print, sizeof Print);
  DWORD Size = Start + PrintOffset + sizeof Print;
  Expected.Data.ReparseDataLength = (USHORT)(Size - REPARSE_DATA_BUFFER_HEADER_SIZE);
  DWORD Access = FILE_READ_ATTRIBUTES;
  if (wcscmp(Mode, L"raw-check"))
    Access |= FILE_WRITE_ATTRIBUTES;
  HANDLE H = CreateFileW(Name, Access, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Raw link open failed: %lu\n", GetLastError());
    return 112;
  }
  DWORD Bytes = 0;
  int Result = 0;
  if (!wcscmp(Mode, L"raw-clear")) {
    Expected.Data.ReparseDataLength = 0;
    if (!DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Expected,
                          REPARSE_DATA_BUFFER_HEADER_SIZE, NULL, 0, &Bytes, NULL)) {
      fprintf(stderr, "Raw link clear failed: %lu\n", GetLastError());
      Result = 113;
    }
  } else {
    if (!wcscmp(Mode, L"raw-set") &&
        !DeviceIoControl(H, FSCTL_SET_REPARSE_POINT, &Expected, Size, NULL, 0, &Bytes, NULL)) {
      fprintf(stderr, "Raw link set failed: %lu\n", GetLastError());
      Result = 114;
    } else if (!DeviceIoControl(H, FSCTL_GET_REPARSE_POINT, NULL, 0, &Actual,
                                 sizeof Actual, &Bytes, NULL)) {
      fprintf(stderr, "Raw link query failed: %lu\n", GetLastError());
      Result = 115;
    } else if (Bytes != Size || memcmp(&Expected, &Actual, Size)) {
      fprintf(stderr, "Raw link data changed: tag=%08lX size=%lu expected=%lu\n",
              Actual.Data.ReparseTag, Bytes, Size);
      Result = 116;
    }
  }
  CloseHandle(H);
  return Result;
}

static int LinkControl(int argc, wchar_t **argv) {
  HANDLE Token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &Token))
    return 100;
  TOKEN_PRIVILEGES Privileges = {0};
  Privileges.PrivilegeCount = 1;
  Privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  if (!LookupPrivilegeValueW(NULL, L"SeCreateSymbolicLinkPrivilege", &Privileges.Privileges[0].Luid)) {
    CloseHandle(Token);
    return 101;
  }
  BOOL Ok = AdjustTokenPrivileges(Token, FALSE, &Privileges, 0, NULL, NULL);
  DWORD Error = GetLastError();
  CloseHandle(Token);
  if (!Ok || Error != ERROR_SUCCESS) {
    fprintf(stderr, "Cannot enable test symlink privilege: %lu\n", Error);
    return 102;
  }
  if (argc == 6 && !wcsncmp(argv[2], L"raw-", 4))
    return RawLinkControl(argv[2], argv[3], argv[4], !wcscmp(argv[5], L"dir"));
  if (argc == 6 && !wcscmp(argv[2], L"create")) {
    DWORD Flags = !wcscmp(argv[5], L"dir") ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
    Ok = CreateSymbolicLinkW(argv[3], argv[4], Flags);
  } else if (argc == 4 && !wcscmp(argv[2], L"clear")) {
    HANDLE H = CreateFileW(argv[3], FILE_WRITE_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (H == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "Open link object failed: %lu\n", GetLastError());
      return 103;
    }
    REPARSE_DATA_BUFFER Data = {0};
    Data.ReparseTag = IO_REPARSE_TAG_SYMLINK;
    DWORD Bytes;
    Ok = DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Data, REPARSE_DATA_BUFFER_HEADER_SIZE,
                         NULL, 0, &Bytes, NULL);
    Error = GetLastError();
    CloseHandle(H);
    SetLastError(Error);
  } else
    return 104;
  if (!Ok) {
    Error = GetLastError();
    fprintf(stderr, "Link operation failed: %lu\n", Error);
    if (Error == ERROR_REPARSE_TAG_INVALID || Error == ERROR_REPARSE_TAG_MISMATCH ||
        Error == ERROR_CANT_ACCESS_FILE || Error == ERROR_NOT_SUPPORTED)
      return 106;
    return 105;
  }
  return 0;
}

static int TestStreamCopy(BOOL Publish) {
  PWSTR Src = StrCat2(g_LowerRoot, L"\\stream-copy-probe.bin");
  PWSTR Dst = StrCat2(g_UpperRoot, L"\\stream-copy-probe.bin");
  PWSTR Stream = Src ? StrCat2(Src, L":Zone.Identifier:$DATA") : NULL;
  if (!Src || !Dst || !Stream || !g_LowerHasStreams)
    return 128;
  DWORD Attr = GetFileAttributesW(Src);
  if (Attr == INVALID_FILE_ATTRIBUTES)
    return 129;
  if (!Publish)
    FailedStreamPath = Stream;
  NTSTATUS R = CopyFileRaw(Src, Attr, Dst);
  FailedStreamPath = NULL;
  BOOL Good = Publish ? NT_SUCCESS(R) :
      R == W32Err(ERROR_READ_FAULT) && GetFileAttributesW(Dst) == INVALID_FILE_ATTRIBUTES;
  if (!Good)
    fprintf(stderr, "Stream copy test failed: publish=%d status=%08lX\n", Publish, (ULONG)R);
  free(Stream);
  free(Dst);
  free(Src);
  return Good ? 0 : 130;
}

static int TestGuidIdentity(PCWSTR Path) {
  HANDLE H = CreateFileW(Path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                          OVL_SHARE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 120;
  static const GUID Id = {0x1326825f, 0x184a, 0x4b61, {0xa2, 0x4e, 0xb8, 0x91, 0xff, 0x9b, 0x42, 0xd0}};
  LINK_BUFFER Raw = {0}, Output;
  REPARSE_GUID_DATA_BUFFER *Data = (PVOID)&Raw;
  Data->ReparseTag = 0x1234;
  Data->ReparseGuid = Id;
  Data->ReparseDataLength = 3;
  memcpy(Raw.Bytes + OPAQUE_HEADER, "abc", 3);
  DWORD Bytes;
  if (!DeviceIoControl(H, FSCTL_SET_REPARSE_POINT, &Raw, OPAQUE_HEADER + 3,
                        NULL, 0, &Bytes, NULL)) {
    fprintf(stderr, "Could not set GUID data: %lu\n", GetLastError());
    return 121;
  }
  Data->ReparseGuid.Data1 ^= 1;
  if (DeviceIoControl(H, FSCTL_SET_REPARSE_POINT, &Raw, OPAQUE_HEADER + 3,
                       NULL, 0, &Bytes, NULL) ||
      GetLastError() != ERROR_REPARSE_ATTRIBUTE_CONFLICT) {
    fprintf(stderr, "Wrong GUID replacement was not rejected: %lu\n", GetLastError());
    return 122;
  }
  Data->ReparseDataLength = 0;
  if (DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Raw, OPAQUE_HEADER,
                       NULL, 0, &Bytes, NULL) ||
      GetLastError() != ERROR_REPARSE_ATTRIBUTE_CONFLICT) {
    fprintf(stderr, "Wrong GUID removal was not rejected: %lu\n", GetLastError());
    return 123;
  }
  Data->ReparseGuid = Id;
  Data->ReparseDataLength = 3;
  if (!DeviceIoControl(H, FSCTL_GET_REPARSE_POINT, NULL, 0, &Output,
                        sizeof Output, &Bytes, NULL) ||
      Bytes != OPAQUE_HEADER + 3 || memcmp(&Raw, &Output, Bytes))
    return 125;
  /* NTFS can defer the directory entry's reparse attribute until the
     modifying handle is closed, even though GET sees the new record. */
  CloseHandle(H);
  WIN32_FIND_DATAW Entry = {0};
  HANDLE Find = FindFirstFileW(Path, &Entry);
  if (Find == INVALID_HANDLE_VALUE || Entry.dwReserved0 != Data->ReparseTag) {
    fprintf(stderr, "GUID enumeration returned tag=%08lX attrs=%08lX error=%lu\n",
            Entry.dwReserved0, Entry.dwFileAttributes,
            Find == INVALID_HANDLE_VALUE ? GetLastError() : 0);
    return 124;
  }
  FindClose(Find);
  H = CreateFileW(Path, FILE_WRITE_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                  FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 126;
  Data->ReparseDataLength = 0;
  if (!DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Raw, OPAQUE_HEADER,
                        NULL, 0, &Bytes, NULL))
    return 126;
  CloseHandle(H);
  return DeleteFileW(Path) ? 0 : 127;
}

static int DirectoryStreamProbe(PCWSTR Mode, PCWSTR Directory, PCWSTR Stream,
                                PCWSTR Expected) {
  PWSTR Path = StrCat3(Directory, L":", Stream);
  if (!Path)
    return 131;
  BOOL Set = !wcscmp(Mode, L"set"), Remove = !wcscmp(Mode, L"delete");
  SIZE_T Length = wcslen(Expected) * sizeof(WCHAR);
  DWORD Count = 0;
  BOOL Ok;
  if (Remove)
    Ok = DeleteFileW(Path);
  else {
    HANDLE H = CreateFileW(Path, Set ? GENERIC_WRITE : GENERIC_READ, OVL_SHARE,
                            NULL, Set ? CREATE_ALWAYS : OPEN_EXISTING, 0, NULL);
    if (H == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "Directory stream open failed: %ls %ls, error=%lu\n",
              Mode, Stream, GetLastError());
      free(Path);
      return 132;
    }
    BYTE Data[1024];
    Ok = Set ? WriteFile(H, Expected, (DWORD)Length, &Count, NULL) && Count == Length
             : ReadFile(H, Data, sizeof Data, &Count, NULL) && Count == Length &&
                 !memcmp(Data, Expected, Length);
    CloseHandle(H);
  }
  free(Path);
  if (!Ok) {
    fprintf(stderr, "Directory stream operation failed: %ls %ls, error=%lu\n",
            Mode, Stream, GetLastError());
    return 133;
  }
  if (Set)
    return 0;
  PWSTR Wanted = StrCat3(L":", Stream, L":$DATA");
  if (!Wanted)
    return 134;
  WIN32_FIND_STREAM_DATA Entry;
  HANDLE Find = FindFirstStreamW(Directory, FindStreamInfoStandard, &Entry, 0);
  DWORD Error = Find == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  BOOL Listed = FALSE;
  if (Find != INVALID_HANDLE_VALUE) {
    do {
      if (!_wcsicmp(Entry.cStreamName, Wanted))
        Listed = TRUE;
    } while (FindNextStreamW(Find, &Entry));
    Error = GetLastError();
    FindClose(Find);
  }
  free(Wanted);
  if (Error != ERROR_HANDLE_EOF || Listed == Remove) {
    fprintf(stderr, "Directory stream list failed: %ls %ls, found=%d error=%lu\n",
            Mode, Stream, Listed, Error);
    return 135;
  }
  return 0;
}

static int NativeEaProbe(PCWSTR Mode, PCWSTR Path) {
  BYTE Entry[] = {
    0,0,0,0, 0,8,4,0, 'A','P','P','.','T','E','S','T',0, 0,0x13,0x37,0xff
  };
  BOOLEAN Updated = !wcscmp(Mode, L"update") || !wcscmp(Mode, L"updated");
  BOOLEAN Write = !wcscmp(Mode, L"set") || !wcscmp(Mode, L"update");
  if (Updated)
    Entry[sizeof Entry - 1] = 0x5a;
  HANDLE H = CreateFileW(Path, FILE_READ_EA | (Write ? FILE_WRITE_EA : 0),
                         OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 151;
  IO_STATUS_BLOCK Io = {0};
  BYTE Buffer[256] = {0};
  NTSTATUS R = Write ? g_SetEa(H, &Io, Entry, sizeof Entry) : STATUS_SUCCESS;
  if (NT_SUCCESS(R))
    R = g_QueryEa(H, &Io, Buffer, sizeof Buffer, FALSE, NULL, 0, NULL, TRUE);
  CloseHandle(H);
  BOOL Good = !wcscmp(Mode, L"empty") ?
      R == STATUS_NO_EAS_ON_FILE || (NT_SUCCESS(R) && !Io.Information) :
      NT_SUCCESS(R) && Io.Information >= sizeof Entry &&
      !memcmp(Buffer, Entry, sizeof Entry);
  if (!Good)
    fprintf(stderr, "EA %ls %ls: status=%08lX bytes=%llu\n",
            Mode, Path, (ULONG)R, (unsigned long long)Io.Information);
  return Good ? 0 : 152;
}

static int TestNativeLinkEa(PCWSTR Path) {
  BYTE Entry[] = {0,0,0,0, 0,3,1,0, 'E','A','1',0, 42};
  HANDLE H = CreateFileW(Path, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA,
                          OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Cannot open NTFS link itself for EA: %lu\n", GetLastError());
    return 225;
  }
  FILE_ATTRIBUTE_TAG_INFO Tag;
  IO_STATUS_BLOCK Io = {0};
  BYTE Buffer[256] = {0};
  NTSTATUS Set = g_SetEa(H, &Io, Entry, sizeof Entry);
  Io.Information = 0;
  NTSTATUS Query = g_QueryEa(H, &Io, Buffer, sizeof Buffer, FALSE, NULL, 0, NULL, TRUE);
  BOOL Good = NT_SUCCESS(Set) && NT_SUCCESS(Query) && Io.Information >= sizeof Entry &&
      !memcmp(Entry, Buffer, sizeof Entry) &&
      GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Tag, sizeof Tag) &&
      Tag.ReparseTag == IO_REPARSE_TAG_SYMLINK;
  printf("Native NTFS link EA: set=%08lX query=%08lX bytes=%llu\n",
         (ULONG)Set, (ULONG)Query, (unsigned long long)Io.Information);
  CloseHandle(H);
  return Good ? 0 : 226;
}

/* The DwarFS fixture has one or more real entries. Match the full list
   length and bytes, using zeroed buffers for backing alignment padding. */
static int MatchBackingEas(PCWSTR Source, PCWSTR Copy, BOOL Link) {
  DWORD Flags = FILE_FLAG_BACKUP_SEMANTICS | (Link ? FILE_FLAG_OPEN_REPARSE_POINT : 0);
  HANDLE L = CreateFileW(Source, FILE_READ_EA, OVL_SHARE, NULL, OPEN_EXISTING, Flags, NULL);
  HANDLE U = CreateFileW(Copy, FILE_READ_EA, OVL_SHARE, NULL, OPEN_EXISTING, Flags, NULL);
  BOOL Same = FALSE;
  if (L != INVALID_HANDLE_VALUE && U != INVALID_HANDLE_VALUE) {
    IO_STATUS_BLOCK A = {0}, B = {0};
    ULONG Left[1024] = {0}, Right[1024] = {0};
    NTSTATUS La = g_QueryEa(L, &A, Left, sizeof Left, FALSE, NULL, 0, NULL, TRUE);
    NTSTATUS Ra = g_QueryEa(U, &B, Right, sizeof Right, FALSE, NULL, 0, NULL, TRUE);
    Same = NT_SUCCESS(La) && NT_SUCCESS(Ra) && A.Information && A.Information <= sizeof Left &&
           A.Information == B.Information && !memcmp(Left, Right, A.Information);
    if (!Same)
      fprintf(stderr, "EA match failed: %08lX/%llu -> %08lX/%llu\n",
              (ULONG)La, (unsigned long long)A.Information,
              (ULONG)Ra, (unsigned long long)B.Information);
  }
  if (U != INVALID_HANDLE_VALUE)
    CloseHandle(U);
  if (L != INVALID_HANDLE_VALUE)
    CloseHandle(L);
  return Same ? 0 : 155;
}

static NTSTATUS NTAPI DenyEaRead(HANDLE H, PIO_STATUS_BLOCK Io, PVOID B, ULONG L,
                                BOOLEAN Single, PVOID Names, ULONG NamesLength,
                                PULONG Index, BOOLEAN Restart) {
  (void)H; (void)Io; (void)B; (void)L; (void)Single; (void)Names;
  (void)NamesLength; (void)Index; (void)Restart;
  return STATUS_ACCESS_DENIED;
}

static NTSTATUS NTAPI DenyEaWrite(HANDLE H, PIO_STATUS_BLOCK Io, PVOID B, ULONG L) {
  (void)H; (void)Io; (void)B; (void)L;
  return STATUS_ACCESS_DENIED;
}

static int TestEaCopy(BOOLEAN Directory) {
  PCWSTR Name = Directory ? L"\\ea-copy-dir-probe" : L"\\ea-copy-probe.bin";
  PWSTR Src = StrCat2(g_LowerRoot, Name);
  PWSTR Dst = StrCat2(g_UpperRoot, Name);
  NTSTATUS (*Copy)(PCWSTR, DWORD, PCWSTR) = Directory ? CopyUpperDirectory : CopyFileRaw;
  if (!g_LowerHasEas || !Src || !Dst)
    return 153;
  const DWORD Attr = GetFileAttributesW(Src);
  OVL_QUERY_EA Query = g_QueryEa;
  OVL_SET_EA Set = g_SetEa;
  g_QueryEa = DenyEaRead;
  NTSTATUS R = Copy(Src, Attr, Dst);
  g_QueryEa = Query;
  BOOL Good = R == STATUS_ACCESS_DENIED && GetFileAttributesW(Dst) == INVALID_FILE_ATTRIBUTES;
  g_SetEa = DenyEaWrite;
  R = Copy(Src, Attr, Dst);
  g_SetEa = Set;
  Good = Good && R == STATUS_ACCESS_DENIED && GetFileAttributesW(Dst) == INVALID_FILE_ATTRIBUTES;
  R = Copy(Src, Attr, Dst);
  Good = Good && NT_SUCCESS(R) && !NativeEaProbe(L"check", Src) && !NativeEaProbe(L"check", Dst);
  free(Dst);
  free(Src);
  return Good ? 0 : 154;
}

static int TestEaCreate(PCWSTR Path, BOOLEAN Directory) {
  BYTE Entry[] = {
    0,0,0,0, 0,8,4,0, 'A','P','P','.','T','E','S','T',0, 0,0x13,0x37,0xff
  };
  PWSTR Normalized = NormalizeRootDir(Path);
  if (!Normalized || !LoadEaFunctions()) {
    free(Normalized);
    return 156;
  }
  UINT32 Options = Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE;
  HANDLE H = INVALID_HANDLE_VALUE;
  Entry[8] = ':';
  NTSTATUS R = CreateBackingFile(Normalized, Options, GENERIC_READ | GENERIC_WRITE,
                              FILE_ATTRIBUTE_NORMAL, NULL, 0, Entry, sizeof Entry, OVL_SHARE, &H);
  if (NT_SUCCESS(R))
    CloseHandle(H);
  if (R != STATUS_INVALID_EA_NAME || GetFileAttributesW(Normalized) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Invalid create EA published a name: %08lX\n", (ULONG)R);
    free(Normalized);
    return 157;
  }

  Entry[8] = 'A';
  R = CreateBackingFile(Normalized, Options, GENERIC_READ | GENERIC_WRITE,
                      FILE_ATTRIBUTE_NORMAL, NULL, Directory ? 0 : 65536, Entry, sizeof Entry, OVL_SHARE, &H);
  if (NT_SUCCESS(R))
    CloseHandle(H);
  int Result = NT_SUCCESS(R) ? NativeEaProbe(L"check", Normalized) : 158;
  if (Result)
    fprintf(stderr, "EA create failed: directory=%d, status=%08lX\n", Directory, (ULONG)R);
  free(Normalized);
  return Result;
}

static BOOL TestDirectoryAllocation(PCWSTR Mounted, PCWSTR Upper, LONGLONG Expected);

static int TestPreallocatedCreate(PCWSTR Root, BOOL TestLimit, PCWSTR Upper) {
  if (!LoadEaFunctions())
    return 156;
  PWSTR Base = NormalizeRootDir(Root);
  if (!Base)
    return 156;
  /* Include a directory's ADS: it must allocate the stream, not its host. */
  static PCWSTR Leaves[] = {
    L"\\preallocate-probe.bin", L"\\preallocate-stream-host:probe",
    L"\\preallocate-dir-host:probe"
  };
  PWSTR Host = StrCat2(Base, L"\\preallocate-stream-host");
  PWSTR Directory = StrCat2(Base, L"\\preallocate-dir-host");
  HANDLE H = Host ? CreateFileW(Host, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
  if (H == INVALID_HANDLE_VALUE || !Directory || !CreateDirectoryW(Directory, NULL))
    return 156;
  CloseHandle(H);
  DWORD Access = FILE_GENERIC_READ | FILE_GENERIC_WRITE;
  for (SIZE_T I = 0; I < ARRAYSIZE(Leaves); ++I) {
    PWSTR Path = StrCat2(Base, Leaves[I]);
    if (!Path)
      return 156;
    if (TestLimit) {
      NTSTATUS R = CreateBackingFile(Path, FILE_NON_DIRECTORY_FILE, Access,
          I ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY, NULL,
          268435456ull + 4096, NULL, 0, OVL_SHARE, &H);
      if (NT_SUCCESS(R))
        CloseHandle(H);
      HANDLE Leftover = OpenUnderlying(Path, I == 2, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0);
      DWORD E = GetLastError();
      if (Leftover != INVALID_HANDLE_VALUE)
        CloseHandle(Leftover);
      if (R != STATUS_DISK_FULL || Leftover != INVALID_HANDLE_VALUE || !MissingPath(E)) {
        fprintf(stderr, "Preallocation failure leaked a name: kind=%zu status=%08lX lookup=%lu\n",
                I, (ULONG)R, E);
        return 157;
      }
    }
    NTSTATUS R = CreateBackingFile(Path, FILE_NON_DIRECTORY_FILE, Access, FILE_ATTRIBUTE_NORMAL,
                                    NULL, 65536, NULL, 0, OVL_SHARE, &H);
    FILE_STANDARD_INFO Info = {0};
    if (!NT_SUCCESS(R) ||
        !GetFileInformationByHandleEx(H, FileStandardInfo, &Info, sizeof Info) ||
        Info.EndOfFile.QuadPart || Info.AllocationSize.QuadPart < 65536) {
      fprintf(stderr, "Initial preallocation incorrect: kind=%zu status=%08lX EOF=%lld allocation=%lld error=%lu\n",
              I, (ULONG)R, Info.EndOfFile.QuadPart, Info.AllocationSize.QuadPart, GetLastError());
      return 158;
    }
    BOOL Listed = I || TestDirectoryAllocation(Root, Upper, Info.AllocationSize.QuadPart);
    CloseHandle(H);
    free(Path);
    if (!Listed)
      return 159;
  }
  free(Directory);
  free(Host);
  free(Base);
  return 0;
}

static int TestMountedEaOverwrite(PCWSTR Root) {
  BYTE Ea[] = {
    0,0,0,0, 0,8,4,0, 'N','E','W','.','T','E','S','T',0, 0,0x13,0x37,0xff
  };
  static const WCHAR Leaf[] = L"ea-overwrite-fixture.bin";
  PWSTR Path = StrCat3(Root, L"\\", Leaf);
  PWSTR Stream = Path ? StrCat2(Path, L":keep") : NULL;
  if (!Path || !Stream || !LoadEaFunctions())
    return 161;
  HANDLE Parent = CreateFileW(Root, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS, NULL);
  HANDLE Old = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  HANDLE Ads = CreateFileW(Stream, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD Transferred;
  if (Parent == INVALID_HANDLE_VALUE || Old == INVALID_HANDLE_VALUE || Ads == INVALID_HANDLE_VALUE ||
      !WriteFile(Old, "original", 8, &Transferred, NULL) ||
      !WriteFile(Ads, "kept", 4, &Transferred, NULL) || NativeEaProbe(L"set", Path))
    return 162;
  CloseHandle(Ads);
  UNICODE_STRING Name;
  Name.Buffer = (PWSTR)Leaf;
  Name.Length = (USHORT)(wcslen(Leaf) * sizeof(WCHAR));
  Name.MaximumLength = Name.Length + sizeof(WCHAR);
  OBJECT_ATTRIBUTES Obj;
  InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, Parent, NULL);
  LARGE_INTEGER Allocation = {0}, Size;
  IO_STATUS_BLOCK Io = {0};
  HANDLE Out = INVALID_HANDLE_VALUE;
  /* Invalid input must not truncate the original data or touch its EAs. */
  Ea[8] = ':';
  NTSTATUS R = g_NtCreate(&Out, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Obj, &Io,
                          &Allocation, FILE_ATTRIBUTE_NORMAL, OVL_SHARE, FILE_OVERWRITE,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, Ea, sizeof Ea);
  if (R != STATUS_INVALID_EA_NAME || !GetFileSizeEx(Old, &Size) ||
      Size.QuadPart != 8 || NativeEaProbe(L"check", Path)) {
    fprintf(stderr, "Invalid mounted EA overwrite changed the file: %08lX\n", (ULONG)R);
    return 163;
  }
  Ea[8] = 'N';
  R = g_NtCreate(&Out, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Obj, &Io,
                  &Allocation, FILE_ATTRIBUTE_NORMAL, OVL_SHARE, FILE_OVERWRITE,
                  FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, Ea, sizeof Ea);
  ULONG Result[64] = {0};
  if (!NT_SUCCESS(R) || !GetFileSizeEx(Out, &Size) || Size.QuadPart != 0 ||
      !NT_SUCCESS(g_QueryEa(Out, &Io, Result, sizeof Result, FALSE, NULL, 0, NULL, TRUE)) ||
      Io.Information != sizeof Ea || memcmp(Result, Ea, sizeof Ea)) {
    fprintf(stderr, "Mounted overwrite did not replace EOF and EA list: %08lX, bytes=%llu\n",
            (ULONG)R, (unsigned long long)Io.Information);
    return 164;
  }
  CloseHandle(Out);
  CloseHandle(Old);
  Ads = CreateFileW(Stream, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  DWORD StreamError = GetLastError();
  printf("EA overwrite: backing stream %s (error=%lu)\n",
         Ads != INVALID_HANDLE_VALUE ? "retained" : "removed", StreamError);
  if (Ads != INVALID_HANDLE_VALUE)
    CloseHandle(Ads);
  else if (StreamError != ERROR_FILE_NOT_FOUND)
    return 165;
  CloseHandle(Parent);
  free(Stream);
  free(Path);
  return 0;
}

#define CACHE_TEST_STREAMS 12
#define CACHE_TEST_MAIN (1u << 31)

static PWSTR CacheTestStreamPath(PCWSTR Host, UINT Index) {
  WCHAR Suffix[24];
  swprintf_s(Suffix, ARRAYSIZE(Suffix), L":cached%02u:$DATA", Index);
  return StrCat2(Host, Suffix);
}

static BOOL WriteCacheTestStream(PCWSTR Host, UINT Index) {
  PWSTR Path = CacheTestStreamPath(Host, Index);
  if (!Path)
    return FALSE;
  HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  free(Path);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Buffer[CACHE_TEST_STREAMS + 1] = {0};
  DWORD Bytes;
  BOOL Ok = WriteFile(H, Buffer, Index + 1, &Bytes, NULL) && Bytes == Index + 1;
  CloseHandle(H);
  return Ok;
}

static BOOL ReplaceCacheTestStream(PCWSTR Host) {
  PWSTR Old = CacheTestStreamPath(Host, 2);
  if (!Old)
    return FALSE;
  BOOL Ok = DeleteFileW(Old) && WriteCacheTestStream(Host, CACHE_TEST_STREAMS);
  free(Old);
  return Ok;
}

/* Keep one public enumeration open across a backing change and expiry.
   A new enumeration must then see the new complete set. */
static BOOL ReadCacheTestListing(PCWSTR Path, PCWSTR Backing, DWORD Pause, PDWORD Mask) {
  *Mask = 0;
  WIN32_FIND_STREAM_DATA Data;
  HANDLE Find = FindFirstStreamW(Path, FindStreamInfoStandard, &Data, 0);
  if (Find == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "FindFirstStreamW failed: %lu\n", GetLastError());
    return FALSE;
  }
  DWORD Seen = 0, Count = 0, Error = ERROR_SUCCESS;
  BOOL Ok = TRUE;
  for (;;) {
    DWORD Bit = 0;
    if (!_wcsicmp(Data.cStreamName, L"::$DATA") && Data.StreamSize.QuadPart == 0)
      Bit = CACHE_TEST_MAIN;
    for (UINT I = 0; !Bit && I <= CACHE_TEST_STREAMS; I++) {
      WCHAR Name[24];
      swprintf_s(Name, ARRAYSIZE(Name), L":cached%02u:$DATA", I);
      if (!_wcsicmp(Data.cStreamName, Name) && Data.StreamSize.QuadPart == (LONGLONG)I + 1)
        Bit = 1u << I;
    }
    if (!Bit || (Seen & Bit)) {
      fprintf(stderr, "Unexpected stream in cache listing: %ls (%lld)\n",
              Data.cStreamName, Data.StreamSize.QuadPart);
      Ok = FALSE;
      break;
    }
    Seen |= Bit;
    if (Backing && ++Count == 4) {
      if (!ReplaceCacheTestStream(Backing)) {
        fprintf(stderr, "Backing stream replacement failed: %lu\n", GetLastError());
        Ok = FALSE;
        break;
      }
      Sleep(Pause);
    }
    if (!FindNextStreamW(Find, &Data)) {
      Error = GetLastError();
      break;
    }
  }
  BOOL Closed = FindClose(Find);
  *Mask = Seen;
  if (!Ok || Error != ERROR_HANDLE_EOF || !Closed)
    fprintf(stderr, "Stream listing failed: seen=%08lX last=%lu\n", Seen, Error);
  return Ok && Error == ERROR_HANDLE_EOF && Closed;
}

static int TestMountedStreamCache(BOOLEAN Directory, PCWSTR Path, PCWSTR Backing, DWORD Timeout) {
  if (Directory) {
    if (!CreateDirectoryW(Path, NULL))
      return 173;
  } else {
    HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (H == INVALID_HANDLE_VALUE)
      return 173;
    CloseHandle(H);
  }
  for (UINT I = 0; I < CACHE_TEST_STREAMS; I++)
    if (!WriteCacheTestStream(Path, I))
      return 174;
  HANDLE Keep = CreateFileW(Path, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Keep == INVALID_HANDLE_VALUE)
    return 175;

  DWORD Before = ((1u << CACHE_TEST_STREAMS) - 1u) | (Directory ? 0 : CACHE_TEST_MAIN);
  DWORD After = (Before & ~(1u << 2)) | (1u << CACHE_TEST_STREAMS);
  DWORD Seen;
  const ULONGLONG Start = GetTickCount64();
  BOOL Ok = ReadCacheTestListing(Path, Backing, Timeout + 100, &Seen) && Seen == Before;
  if (Ok) {
    /* WinFsp evicts entries on its volume timer, not exactly at the first
       wall-clock tick after the requested TTL. Accept only the complete old
       or complete new snapshot, and require eventual refresh. */
    do {
      Ok = ReadCacheTestListing(Path, NULL, 0, &Seen);
      if (!Ok || Seen == After)
        break;
      if (Seen != Before || GetTickCount64() - Start >= Timeout + 5000u) {
        Ok = FALSE;
        break;
      }
      Sleep(100);
    } while (TRUE);
  }
  if (!Ok)
    fprintf(stderr, "Stream cache did not produce the required snapshot: %08lX -> %08lX, got %08lX\n",
            Before, After, Seen);
  else
    fprintf(stdout, "ADS cache refreshed within %llu ms\n",
            (unsigned long long)(GetTickCount64() - Start));
  CloseHandle(Keep);
  BOOL Removed = Directory ? RemoveDirectoryW(Path) : DeleteFileW(Path);
  return Ok && Removed ? 0 : 176;
}


/* Limit each directory query to a few records so the continuation reaches
   WinFsp after the timer, rather than draining a Win32 find buffer. */
static BOOL ReadDirectoryCacheBatch(HANDLE Dir, BOOL Restart, PDWORD Seen, PBOOL End) {
  union {
    FILE_ID_BOTH_DIR_INFO Align;
    BYTE Bytes[512];
  } Buffer;
  *End = FALSE;
  if (!GetFileInformationByHandleEx(Dir,
        Restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
        Buffer.Bytes, sizeof Buffer.Bytes)) {
    DWORD Error = GetLastError();
    if (Error == ERROR_NO_MORE_FILES) {
      *End = TRUE;
      return TRUE;
    }
    fprintf(stderr, "Directory cache query failed: %lu\n", Error);
    return FALSE;
  }

  const DWORD Header = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName);
  for (DWORD Offset = 0;;) {
    FILE_ID_BOTH_DIR_INFO *Entry = (PVOID)(Buffer.Bytes + Offset);
    DWORD Bytes = Entry->FileNameLength, Next = Entry->NextEntryOffset;
    if (Bytes > sizeof Buffer.Bytes - Offset - Header || Bytes % sizeof(WCHAR) ||
        (Next && (Next < Header + Bytes || Next % 8 ||
                  Next > sizeof Buffer.Bytes - Offset - Header)))
      return FALSE;
    if (!((Bytes == sizeof(WCHAR) && Entry->FileName[0] == L'.') ||
          (Bytes == 2 * sizeof(WCHAR) && !wmemcmp(Entry->FileName, L"..", 2)))) {
      DWORD Bit = 0;
      for (UINT I = 0; I <= CACHE_TEST_STREAMS; I++) {
        WCHAR Name[24];
        swprintf_s(Name, ARRAYSIZE(Name), L"cached%02u.txt", I);
        if (Bytes == wcslen(Name) * sizeof(WCHAR) &&
            !wmemcmp(Entry->FileName, Name, Bytes / sizeof(WCHAR)) &&
            Entry->EndOfFile.QuadPart == I + 1)
          Bit = 1u << I;
      }
      if (!Bit || (*Seen & Bit)) {
        fprintf(stderr, "Unexpected directory cache entry: %.*ls (%lld), seen=%08lX\n",
                (int)(Bytes / sizeof(WCHAR)), Entry->FileName,
                Entry->EndOfFile.QuadPart, *Seen);
        return FALSE;
      }
      *Seen |= Bit;
    }
    if (!Next)
      return TRUE;
    Offset += Next;
  }
}

static PWSTR CacheTestChildPath(PCWSTR Dir, UINT Index) {
  WCHAR Name[24];
  swprintf_s(Name, ARRAYSIZE(Name), L"\\cached%02u.txt", Index);
  return StrCat2(Dir, Name);
}

static BOOL WriteCacheTestChild(PCWSTR Dir, UINT Index) {
  PWSTR Path = CacheTestChildPath(Dir, Index);
  if (!Path)
    return FALSE;
  HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  free(Path);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Buffer[CACHE_TEST_STREAMS + 1] = {0};
  DWORD Bytes;
  BOOL Ok = WriteFile(H, Buffer, Index + 1, &Bytes, NULL) && Bytes == Index + 1;
  CloseHandle(H);
  return Ok;
}

static HANDLE OpenDirectoryCacheTest(PCWSTR Path) {
  return CreateFileW(Path, FILE_LIST_DIRECTORY, OVL_SHARE, NULL, OPEN_EXISTING,
                     FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static BOOL FinishDirectoryCacheListing(HANDLE Dir, BOOL Restart, PDWORD Seen) {
  for (UINT Batch = 0; Batch < CACHE_TEST_STREAMS + 3; Batch++) {
    BOOL End;
    if (!ReadDirectoryCacheBatch(Dir, Restart, Seen, &End))
      return FALSE;
    if (End)
      return TRUE;
    Restart = FALSE;
  }
  return FALSE;
}

static int TestMountedDirectoryCache(PCWSTR Path, PCWSTR Backing, DWORD Timeout) {
  /* Odd entries are seeded only on the read-only lower. */
  for (UINT I = 0; I < CACHE_TEST_STREAMS; I += 2)
    if (!WriteCacheTestChild(Path, I))
      return 177;
  HANDLE Dir = OpenDirectoryCacheTest(Path);
  if (Dir == INVALID_HANDLE_VALUE)
    return 178;
  const DWORD Before = (1u << CACHE_TEST_STREAMS) - 1u;
  const DWORD After = (Before & ~(1u << 10)) | (1u << CACHE_TEST_STREAMS);
  DWORD Seen = 0;
  BOOL End;
  const ULONGLONG Start = GetTickCount64();
  BOOL Ok = ReadDirectoryCacheBatch(Dir, TRUE, &Seen, &End) && !End && Seen != Before;
  if (Ok) {
    PWSTR Removed = CacheTestChildPath(Backing, 10);
    Ok = Removed && DeleteFileW(Removed) && WriteCacheTestChild(Backing, CACHE_TEST_STREAMS);
    free(Removed);
  }
  if (Ok) {
    /* Allow the WinFsp volume timer to run while the cursor remains live. */
    Sleep(Timeout + 1100);
    Ok = FinishDirectoryCacheListing(Dir, FALSE, &Seen) && Seen == Before;
  }
  if (Ok) {
    do {
      HANDLE Fresh = OpenDirectoryCacheTest(Path);
      Seen = 0;
      Ok = Fresh != INVALID_HANDLE_VALUE;
      if (Ok) {
        Ok = FinishDirectoryCacheListing(Fresh, TRUE, &Seen);
        CloseHandle(Fresh);
      }
      if (!Ok || Seen == After)
        break;
      if (Seen != Before || GetTickCount64() - Start >= Timeout + 5000u) {
        Ok = FALSE;
        break;
      }
      Sleep(100);
    } while (TRUE);
  }
  CloseHandle(Dir);
  if (!Ok) {
    fprintf(stderr, "Directory cache snapshot mismatch: %08lX -> %08lX, got %08lX\n",
            Before, After, Seen);
    return 179;
  }
  return 0;
}


static BOOL ProbeHandleId(HANDLE H, ULONGLONG *Id) {
  BY_HANDLE_FILE_INFORMATION Info;
  if (H == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(H, &Info))
    return FALSE;
  *Id = ((ULONGLONG)Info.nFileIndexHigh << 32) | Info.nFileIndexLow;
  return *Id != 0;
}

#include "posix-probe.h"
#include "volume-probe.h"
#include "write-through-probe.h"

static int TestLegacyUpperRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc, PCWSTR Moved,
                                 BOOL Replace, BOOL Directory) {
  HANDLE Source = CreateFileW(Src, DELETE, OVL_SHARE, NULL, OPEN_EXISTING,
                              Directory ? FILE_FLAG_BACKUP_SEMANTICS : 0, NULL);
  if (Source == INVALID_HANDLE_VALUE)
    return 199;

  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (MoveFileExW(UpperSrc, Moved, 0)) {
    BOOL Created;
    if (Directory) {
      Created = CreateDirectoryW(UpperSrc, NULL);
    } else {
      HANDLE New = CreateFileW(UpperSrc, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
      DWORD Bytes;
      Created = New != INVALID_HANDLE_VALUE && WriteFile(New, "p", 1, &Bytes, NULL) && Bytes == 1;
      if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
    }
    if (Created) {
      Step = 2;
      R = RenameUpperHandle(Source, Dst, Replace);
      if (NT_SUCCESS(R))
        Step = 0;
    }
  }
  if (Step) fprintf(stderr, "Legacy upper rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  CloseHandle(Source);
  return Step ? 200 : 0;
}

static BOOL LegacyPathHasByte(PCWSTR Path, CHAR Expected) {
  HANDLE H = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  CHAR Byte;
  DWORD Count;
  BOOL Match = ReadFile(H, &Byte, 1, &Count, NULL) && Count == 1 && Byte == Expected;
  CloseHandle(H);
  return Match;
}

static int TestLegacyLowerRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc, PCWSTR UpperDst,
                                  BOOL Replace) {
  HANDLE Source = CreateFileW(Src, DELETE | GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  HANDLE Blocker = INVALID_HANDLE_VALUE;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || GetFileAttributesW(UpperSrc) != INVALID_FILE_ATTRIBUTES)
    goto End;

  HANDLE Foreign = CreateFileW(UpperSrc, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
  DWORD Count;
  BOOL Created = Foreign != INVALID_HANDLE_VALUE && WriteFile(Foreign, "p", 1, &Count, NULL) && Count == 1;
  if (Foreign != INVALID_HANDLE_VALUE) CloseHandle(Foreign);
  if (!Created)
    goto End;

  Step = 2;
  R = RenameUpperHandle(Source, Dst, Replace);
  if (NT_SUCCESS(R) || !LegacyPathHasByte(UpperSrc, 'p') ||
      (Replace ? !LegacyPathHasByte(UpperDst, 't') :
                 GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES))
    goto End;
  if (!DeleteFileW(UpperSrc))
    goto End;

  if (Replace) {
    /* Force the next attempt to fail only after publishing its own copy. */
    Step = 3;
    Blocker = CreateFileW(UpperDst, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          NULL, OPEN_EXISTING, 0, NULL);
    if (Blocker == INVALID_HANDLE_VALUE)
      goto End;
    R = RenameUpperHandle(Source, Dst, TRUE);
    if (NT_SUCCESS(R) || !LegacyPathHasByte(UpperSrc, 'l') || !LegacyPathHasByte(UpperDst, 't'))
      goto End;
    CloseHandle(Blocker);
    Blocker = INVALID_HANDLE_VALUE;
  }

  Step = 4;
  R = RenameUpperHandle(Source, Dst, Replace);
  if (NT_SUCCESS(R) && LegacyPathHasByte(UpperDst, 'l'))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy lower rename: step=%d status=0x%08lX\n", Step, (ULONG)R);
  if (Blocker != INVALID_HANDLE_VALUE) CloseHandle(Blocker);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  return Step ? 202 : 0;
}

static int TestLegacyMergedDirRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc,
                                     PCWSTR Moved, PCWSTR UpperDst) {
  HANDLE Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  PWSTR OriginalChild = StrCat2(Moved, L"\\upper-child");
  PWSTR CopiedChild = StrCat2(UpperSrc, L"\\lower-child");
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || !OriginalChild || !CopiedChild ||
      !MoveFileExW(UpperSrc, Moved, 0) || !CreateDirectoryW(UpperSrc, NULL))
    goto End;

  Step = 2;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R) || !LegacyPathHasByte(OriginalChild, 'u') ||
      GetFileAttributesW(CopiedChild) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 3;
  CloseHandle(Source);
  Source = INVALID_HANDLE_VALUE;
  if (!RemoveDirectoryW(UpperSrc) || !MoveFileExW(Moved, UpperSrc, 0))
    goto End;
  Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  if (Source == INVALID_HANDLE_VALUE)
    goto End;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy merged directory rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(CopiedChild);
  free(OriginalChild);
  return Step ? 203 : 0;
}

static int TestLegacyLowerDirectoryRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc,
                                           PCWSTR UpperDst, PCWSTR LowerChild, BOOL Directory) {
  HANDLE Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  HANDLE Blocker = INVALID_HANDLE_VALUE;
  PWSTR Nested = StrCat2(UpperSrc, L"\\nested");
  PWSTR Child = Nested ? StrCat2(Nested, L"\\child") : NULL;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || !Child ||
      GetFileAttributesW(UpperSrc) != INVALID_FILE_ATTRIBUTES)
    goto End;
  if (Directory) {
    if (!CreateDirectoryW(UpperSrc, NULL))
      goto End;
  } else {
    HANDLE H = CreateFileW(UpperSrc, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
    if (H == INVALID_HANDLE_VALUE)
      goto End;
    CloseHandle(H);
  }

  Step = 2;
  R = RenameUpperHandle(Source, Dst, FALSE);
  DWORD Attr = GetFileAttributesW(UpperSrc);
  if (NT_SUCCESS(R) || Attr == INVALID_FILE_ATTRIBUTES ||
      !!(Attr & FILE_ATTRIBUTE_DIRECTORY) != Directory ||
      GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES ||
      (Directory && GetFileAttributesW(Nested) != INVALID_FILE_ATTRIBUTES))
    goto End;
  if (!(Directory ? RemoveDirectoryW(UpperSrc) : DeleteFileW(UpperSrc)))
    goto End;

  Step = 3;
  Blocker = CreateFileW(LowerChild, GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, 0, NULL);
  if (Blocker == INVALID_HANDLE_VALUE)
    goto End;
  R = RenameUpperHandle(Source, Dst, FALSE);
  Attr = GetFileAttributesW(Nested);
  if (R != STATUS_SHARING_VIOLATION || Attr == INVALID_FILE_ATTRIBUTES ||
      !(Attr & FILE_ATTRIBUTE_DIRECTORY) ||
      GetFileAttributesW(Child) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 4;
  CloseHandle(Blocker);
  Blocker = INVALID_HANDLE_VALUE;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy lower directory rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  if (Blocker != INVALID_HANDLE_VALUE) CloseHandle(Blocker);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(Child);
  free(Nested);
  return Step ? 204 : 0;
}

static int TestLegacyCaseRename(PCWSTR Src, PCWSTR Dst, PCWSTR Upper, PCWSTR Moved) {
  HANDLE Source = OpenUnderlying(Src, !Upper, DELETE | SYNCHRONIZE, 0);
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE)
    goto End;
  if (Upper) {
    if (!MoveFileExW(Upper, Moved, 0))
      goto End;
    HANDLE Foreign = CreateFileW(Upper, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
    DWORD Bytes;
    BOOL Wrote = Foreign != INVALID_HANDLE_VALUE && WriteFile(Foreign, "p", 1, &Bytes, NULL) && Bytes == 1;
    if (Foreign != INVALID_HANDLE_VALUE) CloseHandle(Foreign);
    if (!Wrote)
      goto End;

    Step = 2;
    R = RenameUpperHandle(Source, Dst, FALSE);
    if (NT_SUCCESS(R) || !LegacyPathHasByte(Upper, 'p') || !LegacyPathHasByte(Moved, 'a'))
      goto End;
    if (!DeleteFileW(Upper) || !MoveFileExW(Moved, Upper, 0))
      goto End;
  }

  Step = 3;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy case-only rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  return Step ? 208 : 0;
}

static int TestRestrictedUpper(PCWSTR Mount, PCWSTR Upper) {
  const DWORD Mask = FILE_NAMED_STREAMS | FILE_SUPPORTS_EXTENDED_ATTRIBUTES;
  DWORD Backing = 0, Advertised = 0;
  if (!QueryVolumeFlags(Upper, &Backing) || !QueryVolumeFlags(Mount, &Advertised) ||
      ((Backing | Advertised) & Mask) || !(Advertised & FILE_PERSISTENT_ACLS))
    return 212;

  PWSTR Ads = StrCat2(Mount, L"\\with-stream:payload");
  PWSTR Plain = StrCat2(Mount, L"\\plain-upper");
  PWSTR EaFile = StrCat2(Mount, L"\\with-ea");
  if (!Ads || !Plain || !EaFile || !LoadEaFunctions())
    return 213;
  HANDLE H = CreateFileW(Ads, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H != INVALID_HANDLE_VALUE) {
    CloseHandle(H);
    return 214;
  }
  /* Query a lower file with real EAs; set on an already-upper file so
     a denied request cannot be confused with access or copy-up failure. */
  BYTE Entry[] = {0,0,0,0, 0,4,1,0, 'T','E','S','T',0, 1};
  IO_STATUS_BLOCK Io = {0};
  H = CreateFileW(EaFile, FILE_READ_EA | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 215;
  ULONG Buffer[64];
  NTSTATUS Query = g_QueryEa(H, &Io, Buffer, sizeof Buffer, FALSE, NULL, 0, NULL, TRUE);
  CloseHandle(H);
  H = CreateFileW(Plain, FILE_WRITE_EA | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 215;
  NTSTATUS Set = g_SetEa(H, &Io, Entry, sizeof Entry);
  CloseHandle(H);
  printf("Restricted upper: backing=0x%08lX overlay=0x%08lX EA query=%08lX set=%08lX\n",
         Backing, Advertised, (ULONG)Query, (ULONG)Set);
  free(EaFile);
  free(Plain);
  free(Ads);
  return Query == STATUS_INVALID_DEVICE_REQUEST &&
      Set == STATUS_INVALID_DEVICE_REQUEST ? 0 : 216;
}

static int ProbeLinkStream(PCWSTR Path, BOOL Write, PCWSTR Value) {
  PWSTR Stream = StrCat2(Path, L":LinkMeta:$DATA");
  if (!Stream)
    return 227;
  DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS;
  HANDLE H = CreateFileW(Stream, Write ? GENERIC_WRITE : GENERIC_READ, OVL_SHARE, NULL,
                          Write ? CREATE_NEW : OPEN_EXISTING, Flags, NULL);
  free(Stream);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Native no-follow ADS open failed: %lu\n", GetLastError());
    return 228;
  }
  CHAR Expected[128], Observed[128] = {0};
  int Length = WideCharToMultiByte(CP_UTF8, 0, Value, -1, Expected, sizeof Expected, NULL, NULL) - 1;
  DWORD Count = 0;
  BOOL Ok = Length >= 0 && (Write
      ? WriteFile(H, Expected, (DWORD)Length, &Count, NULL)
      : ReadFile(H, Observed, sizeof Observed, &Count, NULL));
  CloseHandle(H);
  if (!Ok || Count != (DWORD)Length || (!Write && memcmp(Expected, Observed, Count))) {
    fprintf(stderr, "Native no-follow ADS %ls mismatch: %ls\n", Write ? L"write" : L"read", Path);
    return 229;
  }
  return 0;
}

static BOOL NoLinkStages(void) {
  PWSTR Pattern = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR L"\\*.lnk");
  if (!Pattern)
    return FALSE;
  WIN32_FIND_DATAW Data;
  HANDLE Find = FindFirstFileW(Pattern, &Data);
  DWORD Error = GetLastError();
  free(Pattern);
  if (Find == INVALID_HANDLE_VALUE)
    return MissingPath(Error);
  FindClose(Find);
  return FALSE;
}

static int TestLowerLinkDaclRetry(BOOL Directory, PCWSTR Sddl) {
  static WCHAR FileName[] = L"\\acl-lower-retry-file", DirName[] = L"\\acl-lower-retry-dir";
  PWSTR Name = Directory ? DirName : FileName;
  SECURITY_INFORMATION Info = DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
  PSECURITY_DESCRIPTOR Sd;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Sddl, SDDL_REVISION_1, &Sd, NULL))
    return 230;
  FSP_FSCTL_OPEN_FILE_INFO OpenInfo = {0};
  PVOID Context = NULL;
  NTSTATUS R = OvlOpen(NULL, Name, FILE_OPEN_REPARSE_POINT |
                      (Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE),
                      WRITE_DAC | READ_CONTROL | ProbeAccess, &Context, &OpenInfo.FileInfo);
  if (!NT_SUCCESS(R)) {
    LocalFree(Sd);
    return 231;
  }
  OVL_DESC *Desc = Context;
  HANDLE Original = Desc->Handle;
  PWSTR Marker = WhiteoutPathOf(Name);
  int Result = 232;
  if (!Marker || Desc->UpperExists || !Desc->IsLink)
    goto done;

  SawStagedDacl = FALSE;
  FailStagedDacl = TRUE;
  R = OvlSetSecurity(NULL, Desc, Info, Sd);
  FailStagedDacl = FALSE;
  if (R != W32Err(ERROR_WRITE_FAULT) || !SawStagedDacl ||
      Desc->Handle != Original || Desc->UpperExists || !NoLinkStages() ||
      GetFileAttributesW(Desc->UpperPath) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto done;

  Result = 233;
  DirectoryCollisionPath = Desc->UpperPath;
  DirectoryCollisionFile = !Directory;
  R = OvlSetSecurity(NULL, Desc, Info, Sd);
  DirectoryCollisionPath = NULL;
  DirectoryCollisionFile = FALSE;
  DWORD Attr = GetFileAttributesW(Desc->UpperPath);
  if (R != STATUS_OBJECT_NAME_COLLISION || Desc->Handle != Original || Desc->UpperExists ||
      Attr == INVALID_FILE_ATTRIBUTES || (Attr & FILE_ATTRIBUTE_REPARSE_POINT) ||
      !!(Attr & FILE_ATTRIBUTE_DIRECTORY) != Directory || !NoLinkStages() ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto done;
  if (!(Directory ? RemoveDirectoryW(Desc->UpperPath) : DeleteFileW(Desc->UpperPath)))
    goto done;

  Result = 234;
  R = OvlSetSecurity(NULL, Desc, Info, Sd);
  if (NT_SUCCESS(R) && Desc->UpperExists && Desc->Handle != Original && NoLinkStages() &&
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    Result = 0;
done:
  if (Result)
    fprintf(stderr, "Lower link DACL retry probe %d: status=0x%08lX\n", Result, (ULONG)R);
  free(Marker);
  OvlClose(NULL, Desc);
  LocalFree(Sd);
  return Result;
}

static int GetMountedDacl(PCWSTR Path) {
  HANDLE H = CreateFileW(Path, READ_CONTROL, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Could not open test path for READ_CONTROL: %lu\n", GetLastError());
    return 223;
  }
  SIZE_T Size = 0;
  NTSTATUS R = ReadSecurity(H, NULL, &Size);
  PSECURITY_DESCRIPTOR Sd = R == STATUS_BUFFER_OVERFLOW ? malloc(Size) : NULL;
  if (Sd)
    R = ReadSecurity(H, Sd, &Size);
  CloseHandle(H);
  PWSTR Sddl;
  BOOL Ok = Sd && NT_SUCCESS(R) && ConvertSecurityDescriptorToStringSecurityDescriptorW(
      Sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &Sddl, NULL);
  if (Ok) {
    wprintf(L"%ls\n", Sddl);
    LocalFree(Sddl);
  } else
    fprintf(stderr, "Could not read test DACL: 0x%08lX\n", (ULONG)R);
  free(Sd);
  return Ok ? 0 : 224;
}

static int SetMountedDacl(PCWSTR Path, PCWSTR Sddl, BOOL ReadOnly, BOOL LowerLink) {
  PSECURITY_DESCRIPTOR Sd;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Sddl, SDDL_REVISION_1, &Sd, NULL)) {
    fprintf(stderr, "Could not parse test DACL: %lu\n", GetLastError());
    return 220;
  }
  HANDLE H = CreateFileW(Path, ReadOnly ? READ_CONTROL : WRITE_DAC, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    DWORD Error = GetLastError();
    LocalFree(Sd);
    if (LowerLink && Error == ERROR_ACCESS_DENIED)
      return 0;
    fprintf(stderr, "Could not open test path for DACL probe: %lu\n", Error);
    return 221;
  }
  BOOL Ok = SetKernelObjectSecurity(H, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, Sd);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(H);
  LocalFree(Sd);
  if (LowerLink ? Error == ERROR_NOT_SUPPORTED : (ReadOnly ? Error == ERROR_ACCESS_DENIED : Ok))
    return 0;
  fprintf(stderr, "Unexpected DACL update result (read only=%d): %lu\n", ReadOnly, Error);
  return 222;
}

#define TEST_LAST_WRITE 126227808000000000LL
#define TEST_FIRST_CHANGE 129067776000000000LL
#define TEST_FINAL_CHANGE 132223104000000000LL

static BOOL ReadBasic(HANDLE H, FILE_BASIC_INFO *Info) {
  return GetFileInformationByHandleEx(H, FileBasicInfo, Info, sizeof *Info);
}

static int TestChangeTime(PCWSTR Mounted, PCWSTR Backing, PCWSTR Native, BOOL CheckOnly) {
  DWORD Access = FILE_READ_ATTRIBUTES | (CheckOnly ? 0 : FILE_WRITE_ATTRIBUTES);
  HANDLE B = CreateFileW(Backing, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  HANDLE M = INVALID_HANDLE_VALUE, N = INVALID_HANDLE_VALUE;
  FILE_BASIC_INFO b, m, n, Set = {0};
  BOOL Initial = TRUE, Metadata = TRUE;
  int Result = 235;
  if (B == INVALID_HANDLE_VALUE)
    goto done;
  if (!CheckOnly) {
    N = CreateFileW(Native, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    Set.LastWriteTime.QuadPart = TEST_LAST_WRITE;
    Set.ChangeTime.QuadPart = TEST_FIRST_CHANGE;
    if (N == INVALID_HANDLE_VALUE ||
        !SetFileInformationByHandle(N, FileBasicInfo, &Set, sizeof Set) ||
        !SetFileInformationByHandle(B, FileBasicInfo, &Set, sizeof Set) ||
        !ReadBasic(N, &n) || n.ChangeTime.QuadPart != TEST_FIRST_CHANGE)
      goto done;
    /* NTFS can suppress automatic timestamp updates on the handle that
       explicitly set the timestamp. Match the fresh mounted handle. */
    CloseHandle(N);
    N = CreateFileW(Native, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    if (N == INVALID_HANDLE_VALUE)
      goto done;
  }
  M = CreateFileW(Mounted, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (M == INVALID_HANDLE_VALUE || !ReadBasic(M, &m) || !ReadBasic(B, &b))
    goto done;

  if (!CheckOnly) {
    Initial = m.ChangeTime.QuadPart == b.ChangeTime.QuadPart &&
        b.ChangeTime.QuadPart == TEST_FIRST_CHANGE &&
        m.LastWriteTime.QuadPart == TEST_LAST_WRITE;
    printf("ChangeTime initial native=%lld backing=%lld mounted=%lld\n",
           n.ChangeTime.QuadPart, b.ChangeTime.QuadPart, m.ChangeTime.QuadPart);

    memset(&Set, 0, sizeof Set);
    Set.FileAttributes = FILE_ATTRIBUTE_HIDDEN;
    if (!SetFileInformationByHandle(N, FileBasicInfo, &Set, sizeof Set) ||
        !SetFileInformationByHandle(M, FileBasicInfo, &Set, sizeof Set) ||
        !ReadBasic(N, &n) || !ReadBasic(M, &m) || !ReadBasic(B, &b))
      goto done;
    printf("ChangeTime after attributes native=%lld backing=%lld mounted=%lld\n",
           n.ChangeTime.QuadPart, b.ChangeTime.QuadPart, m.ChangeTime.QuadPart);
    Metadata = (n.ChangeTime.QuadPart != TEST_FIRST_CHANGE) ==
               (b.ChangeTime.QuadPart != TEST_FIRST_CHANGE) &&
        m.ChangeTime.QuadPart == b.ChangeTime.QuadPart &&
        m.FileAttributes == n.FileAttributes && m.LastWriteTime.QuadPart == TEST_LAST_WRITE;

    memset(&Set, 0, sizeof Set);
    Set.ChangeTime.QuadPart = TEST_FINAL_CHANGE;
    if (!SetFileInformationByHandle(N, FileBasicInfo, &Set, sizeof Set) ||
        !SetFileInformationByHandle(M, FileBasicInfo, &Set, sizeof Set) ||
        !ReadBasic(N, &n) || n.ChangeTime.QuadPart != TEST_FINAL_CHANGE ||
        !ReadBasic(M, &m) || !ReadBasic(B, &b))
      goto done;
  }
  printf("ChangeTime final backing=%lld mounted=%lld last-write=%lld\n",
         b.ChangeTime.QuadPart, m.ChangeTime.QuadPart, m.LastWriteTime.QuadPart);
  if (Initial && Metadata &&
      b.ChangeTime.QuadPart == TEST_FINAL_CHANGE && m.ChangeTime.QuadPart == TEST_FINAL_CHANGE &&
      b.LastWriteTime.QuadPart == TEST_LAST_WRITE && m.LastWriteTime.QuadPart == TEST_LAST_WRITE)
    Result = 0;

done:
  if (Result)
    fprintf(stderr, "ChangeTime comparison failed: %lu\n", GetLastError());
  if (M != INVALID_HANDLE_VALUE)
    CloseHandle(M);
  if (N != INVALID_HANDLE_VALUE)
    CloseHandle(N);
  if (B != INVALID_HANDLE_VALUE)
    CloseHandle(B);
  return Result;
}

static BOOL DirectoryRecord(PCWSTR Path, PCWSTR Name, PLONGLONG Time, PLONGLONG Allocation, PDWORD EaSize) {
  HANDLE H = CreateFileW(Path, FILE_LIST_DIRECTORY, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Buffer[8192];
  SIZE_T NameBytes = wcslen(Name) * sizeof(WCHAR);
  BOOL Found = FALSE;
  FILE_INFO_BY_HANDLE_CLASS Class = FileFullDirectoryRestartInfo;
  while (!Found && GetFileInformationByHandleEx(H, Class, Buffer, sizeof Buffer)) {
    Class = FileFullDirectoryInfo;
    FILE_FULL_DIR_INFO *Entry = (PVOID)Buffer;
    for (;;) {
      if (Entry->FileNameLength == NameBytes && !memcmp(Entry->FileName, Name, NameBytes)) {
        if (Time)
          *Time = Entry->ChangeTime.QuadPart;
        if (Allocation)
          *Allocation = Entry->AllocationSize.QuadPart;
        if (EaSize)
          *EaSize = Entry->EaSize;
        Found = TRUE;
        break;
      }
      if (!Entry->NextEntryOffset)
        break;
      Entry = (PVOID)((PBYTE)Entry + Entry->NextEntryOffset);
    }
  }
  CloseHandle(H);
  return Found;
}

static BOOL ExactDirectoryRecordEx(PCWSTR Path, PCWSTR Name, PLONGLONG Time,
                                   PLONGLONG Allocation, PDWORD EaSize, PWSTR ReturnedName) {
  HANDLE H = CreateFileW(Path, FILE_LIST_DIRECTORY, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  SIZE_T Length = wcslen(Name) * sizeof(WCHAR);
  UNICODE_STRING Exact = {(USHORT)Length, (USHORT)(Length + sizeof(WCHAR)), (PWSTR)Name};
  IO_STATUS_BLOCK Io = {0};
  UINT64 Buffer[128];
  NTSTATUS R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                               (FILE_INFORMATION_CLASS)2, TRUE, &Exact, TRUE);
  CloseHandle(H);
  const FILE_FULL_DIR_INFO *Entry = (PVOID)Buffer;
  /* These probes compare metadata through case-insensitive mounts;
     exact queries can return a different spelling of the same name. */
  if (!NT_SUCCESS(R) || Io.Information < FIELD_OFFSET(FILE_FULL_DIR_INFO, FileName) + Length ||
      Entry->FileNameLength != Length ||
      CompareStringOrdinal(Entry->FileName, (int)(Length / sizeof(WCHAR)),
                           Name, (int)(Length / sizeof(WCHAR)), TRUE) != CSTR_EQUAL) {
    if (EaSize)
      fprintf(stderr, "Exact directory EA %ls [%ls]: status=%08lX bytes=%llu\n",
              Path, Name, (ULONG)R, (unsigned long long)Io.Information);
    return FALSE;
  }
  if (Time)
    *Time = Entry->ChangeTime.QuadPart;
  if (Allocation)
    *Allocation = Entry->AllocationSize.QuadPart;
  if (EaSize)
    *EaSize = Entry->EaSize;
  if (ReturnedName) {
    memcpy(ReturnedName, Entry->FileName, Length);
    ReturnedName[Length / sizeof(WCHAR)] = 0;
  }
  return TRUE;
}

static BOOL ExactDirectoryRecord(PCWSTR Path, PCWSTR Name, PLONGLONG Time,
                                 PLONGLONG Allocation, PDWORD EaSize) {
  return ExactDirectoryRecordEx(Path, Name, Time, Allocation, EaSize, NULL);
}

static int TestDirectoryNameCasing(PCWSTR Mounted, PCWSTR Backing) {
  static PCWSTR Inputs[] = {L"CaseNeedle.TxT", L"caseneedle.txt", L"CASENEEDLE.TXT"};
  WCHAR NativeUpper[MAX_PATH] = L"";
  BOOL Good = DirectoryRecord(Backing, Inputs[0], NULL, NULL, NULL) &&
      DirectoryRecord(Mounted, Inputs[0], NULL, NULL, NULL) &&
      ExactDirectoryRecordEx(Backing, Inputs[2], NULL, NULL, NULL, NativeUpper);
  for (SIZE_T I = 0; I < ARRAYSIZE(Inputs); ++I) {
    WCHAR Native[MAX_PATH] = L"", Overlay[MAX_PATH] = L"";
    BOOL Found = ExactDirectoryRecordEx(Backing, Inputs[I], NULL, NULL, NULL, Native) &&
        ExactDirectoryRecordEx(Mounted, Inputs[I], NULL, NULL, NULL, Overlay);
    printf("Directory name query: input=%ls native=%ls mounted=%ls bulk=%ls\n",
           Inputs[I], Native, Overlay, Inputs[0]);
    /* WinFsp upcases exact requests before sending them to OverlayFS.
       Honor a canonical name where the backing filesystem supplies one;
       an input echo from FUSE must not break the original spelling in bulk. */
    Good = Good && Found && (!wcscmp(Overlay, Inputs[0]) ||
                            (!wcscmp(NativeUpper, Inputs[2]) && !wcscmp(Overlay, NativeUpper)));
  }
  return Good ? 0 : 240;
}

static int TestExactChangeTime(PCWSTR Mounted, PCWSTR Upper) {
  static const WCHAR Name[] = L"change-time-upper-only.txt";
  LONGLONG Native = 0, Overlay = 0;
  BOOL Found = ExactDirectoryRecord(Upper, Name, &Native, NULL, NULL) &&
      ExactDirectoryRecord(Mounted, Name, &Overlay, NULL, NULL);
  printf("Exact-name ChangeTime native=%lld mounted=%lld\n", Native, Overlay);
  return Found && Native == TEST_FINAL_CHANGE && Overlay == Native ? 0 : 237;
}

static int TestEnumeratedChangeTime(PCWSTR Mounted, PCWSTR Upper) {
  static const WCHAR Name[] = L"change-time-upper-only.txt";
  LONGLONG Native = 0, Overlay = 0;
  BOOL Found = DirectoryRecord(Upper, Name, &Native, NULL, NULL) &&
      DirectoryRecord(Mounted, Name, &Overlay, NULL, NULL);
  printf("Directory ChangeTime native=%lld mounted=%lld\n", Native, Overlay);
  return Found && Native == TEST_FINAL_CHANGE && Overlay == Native ? 0 : 236;
}

static BOOL TestDirectoryAllocation(PCWSTR Mounted, PCWSTR Upper, LONGLONG Expected) {
  static const WCHAR Name[] = L"preallocate-probe.bin";
  /* Query while the creator still holds the reservation, before NTFS can trim it. */
  LONGLONG NativeBulk = 0, NativeExact = 0, MountedBulk = 0, MountedExact = 0;
  BOOL Listed = DirectoryRecord(Upper, Name, NULL, &NativeBulk, NULL) &&
      ExactDirectoryRecord(Upper, Name, NULL, &NativeExact, NULL) &&
      DirectoryRecord(Mounted, Name, NULL, &MountedBulk, NULL) &&
      ExactDirectoryRecord(Mounted, Name, NULL, &MountedExact, NULL);
  printf("Directory allocation: handle=%lld native=%lld/%lld mounted=%lld/%lld\n",
         Expected, NativeBulk, NativeExact, MountedBulk, MountedExact);
  return Listed && Expected >= 65536 && NativeBulk == Expected && NativeExact == NativeBulk &&
      MountedBulk == NativeBulk && MountedExact == NativeExact;
}

static int TestDirectoryEaSizes(PCWSTR Mounted, PCWSTR Upper) {
  static PCWSTR Names[] = {L"ea-new-file", L"ea-new-directory", L"change-time-upper-only.txt"};
  BOOL Same = TRUE;
  for (SIZE_T I = 0; I < ARRAYSIZE(Names); ++I) {
    DWORD NativeBulk = 0, NativeExact = 0, MountedBulk = 0, MountedExact = 0;
    PCWSTR Name = Names[I];
    BOOL Found = DirectoryRecord(Upper, Name, NULL, NULL, &NativeBulk) &&
        ExactDirectoryRecord(Upper, Name, NULL, NULL, &NativeExact) &&
        DirectoryRecord(Mounted, Name, NULL, NULL, &MountedBulk) &&
        ExactDirectoryRecord(Mounted, Name, NULL, NULL, &MountedExact);
    printf("Directory EA %ls: native=%lu/%lu mounted=%lu/%lu\n",
           Name, NativeBulk, NativeExact, MountedBulk, MountedExact);
    if (!Found || (I < 2 ? (!NativeBulk || !NativeExact) : NativeBulk || NativeExact) ||
        MountedBulk != NativeBulk || MountedExact != NativeExact)
      Same = FALSE;
  }
  return Same ? 0 : 238;
}

/* Seed the sparse file directly on NTFS: this does not require OverlayFS
   to implement FSCTL_SET_SPARSE. Compare the same native query on both handles. */
static int TestSparseAllocation(PCWSTR Mounted, PCWSTR Upper, BOOL Seed) {
  HANDLE Backing = INVALID_HANDLE_VALUE, Overlay = INVALID_HANDLE_VALUE;
  PWSTR NativePath = StrCat2(Upper, L"\\allocation-sparse.bin");
  PWSTR MountedPath = StrCat2(Mounted, L"\\allocation-sparse.bin");
  const LONGLONG Size = 4 * 1024 * 1024;
  FILE_STANDARD_INFO A = {0}, B = {0};
  DWORD Bytes, Error = ERROR_SUCCESS;
  int Result = 231;
  if (!NativePath || !MountedPath)
    goto Done;
  Backing = CreateFileW(NativePath, Seed ? GENERIC_READ | GENERIC_WRITE : FILE_READ_ATTRIBUTES,
                        OVL_SHARE, NULL, Seed ? CREATE_NEW : OPEN_EXISTING, 0, NULL);
  if (Backing == INVALID_HANDLE_VALUE)
    goto Fail;
  if (Seed) {
    LARGE_INTEGER End;
    End.QuadPart = Size;
    if (!DeviceIoControl(Backing, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &Bytes, NULL) ||
        !SetFilePointerEx(Backing, End, NULL, FILE_BEGIN) || !SetEndOfFile(Backing))
      goto Fail;
    CloseHandle(Backing);
    Backing = CreateFileW(NativePath, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  }
  if (Backing == INVALID_HANDLE_VALUE ||
      !GetFileInformationByHandleEx(Backing, FileStandardInfo, &A, sizeof A))
    goto Fail;
  Overlay = CreateFileW(MountedPath, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Overlay == INVALID_HANDLE_VALUE ||
      !GetFileInformationByHandleEx(Overlay, FileStandardInfo, &B, sizeof B))
    goto Fail;
  printf("Sparse allocation: native=%lld/%lld mounted=%lld/%lld\n",
         A.AllocationSize.QuadPart, A.EndOfFile.QuadPart,
         B.AllocationSize.QuadPart, B.EndOfFile.QuadPart);
  LONGLONG NativeBulk = -1, NativeExact = -1, MountedBulk = -1, MountedExact = -1;
  PCWSTR Name = L"allocation-sparse.bin";
  BOOL Listed = DirectoryRecord(Upper, Name, NULL, &NativeBulk, NULL) &&
      ExactDirectoryRecord(Upper, Name, NULL, &NativeExact, NULL) &&
      DirectoryRecord(Mounted, Name, NULL, &MountedBulk, NULL) &&
      ExactDirectoryRecord(Mounted, Name, NULL, &MountedExact, NULL);
  printf("Sparse directory allocation: native=%lld/%lld mounted=%lld/%lld\n",
         NativeBulk, NativeExact, MountedBulk, MountedExact);
  /* WinFsp normalizes handle allocation to at least EOF in its file node.
     Directory responses are separate and can expose the native result. */
  if (Listed && NativeBulk >= 0 && NativeExact >= 0 &&
      MountedBulk == NativeBulk && MountedExact == NativeExact &&
      A.EndOfFile.QuadPart == Size && B.EndOfFile.QuadPart == Size)
    Result = 0;
  goto Done;
Fail:
  Error = GetLastError();
  fprintf(stderr, "Sparse allocation probe: Win32 error=%lu\n", Error);
Done:
  if (Overlay != INVALID_HANDLE_VALUE)
    CloseHandle(Overlay);
  if (Backing != INVALID_HANDLE_VALUE)
    CloseHandle(Backing);
  free(MountedPath);
  free(NativePath);
  return Result;
}

#include "sparse-probe.h"

static BOOL ReadDirectoryEaPair(PCWSTR Root, PCWSTR Name, DWORD Size[2]) {
  BOOL Bulk = DirectoryRecord(Root, Name, NULL, NULL, Size);
  DWORD BulkError = Bulk ? 0 : GetLastError();
  BOOL Exact = ExactDirectoryRecord(Root, Name, NULL, NULL, Size + 1);
  if (!Bulk || !Exact)
    fprintf(stderr, "Directory EA %ls [%ls]: bulk=%d (Win32 %lu) exact=%d\n",
            Root, Name, Bulk, BulkError, Exact);
  return Bulk && Exact;
}

static BOOL ReadEaSizeFromHandle(PCWSTR Path, DWORD *Size) {
  HANDLE H = CreateFileW(Path, FILE_READ_EA | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  IO_STATUS_BLOCK Io = {0};
  NTSTATUS R = g_QueryInfo(H, &Io, Size, sizeof *Size, (FILE_INFORMATION_CLASS)7);
  CloseHandle(H);
  return NT_SUCCESS(R);
}

static BOOL SetDirectoryProbeEa(PCWSTR Path) {
  BYTE Entry[] = {0,0,0,0, 0,6,1,0, 'S','I','Z','E','U','P',0, 42};
  HANDLE H = CreateFileW(Path, FILE_WRITE_EA | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Cannot open %ls for EA: %lu\n", Path, GetLastError());
    return FALSE;
  }
  IO_STATUS_BLOCK Io = {0};
  NTSTATUS R = g_SetEa(H, &Io, Entry, sizeof Entry);
  CloseHandle(H);
  if (!NT_SUCCESS(R))
    fprintf(stderr, "Cannot set EA on %ls: %08lX\n", Path, (ULONG)R);
  return NT_SUCCESS(R);
}

#include "directory-cache-probe.h"
#include "stream-identity-probe.h"

static int TestLowerDirectoryEaSizes(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper, BOOL FirstMount) {
  BOOL Good = TRUE;
  const PCWSTR Names[] = {L"file.bin", L"sub"};
  for (SIZE_T I = 0; I < ARRAYSIZE(Names); ++I) {
    PCWSTR Name = Names[I];
    PWSTR UpperPath = StrCat3(Upper, L"\\", Name);
    PWSTR MountedPath = StrCat3(Mounted, L"\\", Name);
    DWORD LowerSize[2] = {0}, Before[2] = {0}, UpperSize[2] = {0}, After[2] = {0}, Original[2] = {0};
    DWORD CurrentSize = 0;
    BOOL Ok = UpperPath && MountedPath && ReadDirectoryEaPair(Lower, Name, LowerSize);
    if (Ok && FirstMount) {
      BOOL Listed = ReadDirectoryEaPair(Mounted, Name, Before);
      DWORD UpperAttributes = GetFileAttributesW(UpperPath);
      DWORD UpperError = UpperAttributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
      Ok = Listed && !memcmp(LowerSize, Before, sizeof Before) && MissingPath(UpperError);
      if (!Ok)
        fprintf(stderr, "Lower EA fixture %ls: mounted listed=%d upper attr=%08lX Win32=%lu\n",
                Name, Listed, UpperAttributes, UpperError);
      printf("Lower directory EA %ls: native=%lu/%lu mounted=%lu/%lu\n",
             Name, LowerSize[0], LowerSize[1], Before[0], Before[1]);
      Ok = Ok && SetDirectoryProbeEa(MountedPath);
    }
    /* NTFS bulk enumeration can report the pre-edit size for a just
       copied directory. Use a fresh backing handle as the reference, and
       independently require both mounted query paths to be current. */
    Ok = Ok && ReadEaSizeFromHandle(UpperPath, &CurrentSize) && CurrentSize &&
        ReadDirectoryEaPair(Upper, Name, UpperSize) && UpperSize[1] == CurrentSize &&
        (!FirstMount || CurrentSize != Before[1]) &&
        ReadDirectoryEaPair(Mounted, Name, After) &&
        After[0] == CurrentSize && After[1] == CurrentSize &&
        ReadDirectoryEaPair(Lower, Name, Original) && !memcmp(LowerSize, Original, sizeof Original);
    printf("Copied directory EA %ls: upper handle=%lu bulk/exact=%lu/%lu mounted=%lu/%lu lower=%lu/%lu\n",
           Name, CurrentSize, UpperSize[0], UpperSize[1], After[0], After[1], Original[0], Original[1]);
    Good = Good && Ok;
    free(MountedPath);
    free(UpperPath);
  }
  return Good ? 0 : 239;
}

static BOOL QueryDirectoryId(PCWSTR Root, PCWSTR Name, BOOL Exact, ULONGLONG *Id) {
  HANDLE H = CreateFileW(Root, FILE_LIST_DIRECTORY | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  UINT64 Buffer[1024];
  SIZE_T Bytes = wcslen(Name) * sizeof(WCHAR);
  UNICODE_STRING Filter = {(USHORT)Bytes, (USHORT)(Bytes + sizeof(WCHAR)), (PWSTR)Name};
  IO_STATUS_BLOCK Io = {0};
  BOOL Found = FALSE;
  FILE_INFO_BY_HANDLE_CLASS Class = FileIdBothDirectoryRestartInfo;
  for (;;) {
    if (Exact) {
      NTSTATUS R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                                   (FILE_INFORMATION_CLASS)37, TRUE, &Filter, TRUE);
      if (!NT_SUCCESS(R) || Io.Information < FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName) + Bytes)
        break;
    } else if (!GetFileInformationByHandleEx(H, Class, Buffer, sizeof Buffer)) {
      break;
    }
    Class = FileIdBothDirectoryInfo;
    const FILE_ID_BOTH_DIR_INFO *Entry = (PVOID)Buffer;
    for (;;) {
      if (Entry->FileNameLength == Bytes &&
          CompareStringOrdinal(Entry->FileName, (int)(Bytes / sizeof(WCHAR)),
                               Name, (int)(Bytes / sizeof(WCHAR)), TRUE) == CSTR_EQUAL) {
        *Id = Entry->FileId.QuadPart;
        Found = TRUE;
        break;
      }
      if (Exact || !Entry->NextEntryOffset)
        break;
      Entry = (PVOID)((PBYTE)Entry + Entry->NextEntryOffset);
    }
    if (Exact || Found)
      break;
  }
  CloseHandle(H);
  return Found;
}

static BOOL QueryFileId(PCWSTR Root, PCWSTR Name, ULONGLONG *Id) {
  PWSTR Path = StrCat3(Root, L"\\", Name);
  if (!Path)
    return FALSE;
  HANDLE H = CreateFileW(Path, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  free(Path);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL Result = ProbeHandleId(H, Id);
  CloseHandle(H);
  return Result;
}

static int TestDirectoryFileIds(PCWSTR Mount, PCWSTR Lower, PCWSTR Upper) {
  const PCWSTR Names[] = {L"ea-new-file", L"ea-new-directory", L"ea-directory-view", L"CaseNeedle.TxT"};
  PWSTR LowerDir = StrCat2(Lower, L"\\ea-directory-view");
  PWSTR MountedDir = StrCat2(Mount, L"\\ea-directory-view");
  if (!LowerDir || !MountedDir) {
    free(MountedDir);
    free(LowerDir);
    return 241;
  }
  BOOL Good = TRUE;
  /* ea-directory-view itself was copied up while installing the earlier fixture. */
  for (SIZE_T I = 0; I < ARRAYSIZE(Names); ++I) {
    PCWSTR Backing = I == 3 ? LowerDir : Upper, Merged = I == 3 ? MountedDir : Mount;
    PCWSTR Name = Names[I];
    ULONGLONG NativeBulk = 0, NativeExact = 0, NativeHandle = 0;
    ULONGLONG Bulk = 0, Exact = 0, Handle = 0;
    BOOL Found = QueryDirectoryId(Backing, Name, FALSE, &NativeBulk) &&
        QueryDirectoryId(Backing, Name, TRUE, &NativeExact) &&
        QueryFileId(Backing, Name, &NativeHandle) &&
        QueryDirectoryId(Merged, Name, FALSE, &Bulk) &&
        QueryDirectoryId(Merged, Name, TRUE, &Exact) &&
        QueryFileId(Merged, Name, &Handle);
    printf("File ID %ls (bulk/exact/handle): native=%llx/%llx/%llx mounted=%llx/%llx/%llx\n",
           Name, NativeBulk, NativeExact, NativeHandle, Bulk, Exact, Handle);
    Good = Good && Found && NativeHandle && NativeBulk == NativeHandle &&
        NativeExact == NativeHandle && Bulk == NativeHandle && Exact == NativeHandle &&
        Handle == NativeHandle;
  }
  free(MountedDir);
  free(LowerDir);
  return Good ? 0 : 241;
}

static int TestFileIdsAfterCopy(PCWSTR Mount, PCWSTR Lower, PCWSTR Upper, BOOL First) {
  static const WCHAR Name[] = L"id-copy-live.txt";
  PWSTR Path = StrCat3(Mount, L"\\", Name);
  HANDLE Old = INVALID_HANDLE_VALUE, Writer = INVALID_HANDLE_VALUE;
  ULONGLONG LowerId = 0, OldId = 0, UpperId = 0, OldAfter = 0, WriterId = 0;
  ULONGLONG Exact = 0, Bulk = 0, Fresh = 0;
  BOOL LiveIdsMatch = TRUE;
  int Step = 1;
  if (!Path || !QueryFileId(Lower, Name, &LowerId))
    goto Done;
  if (First) {
    Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
    if (!ReadPosixProbeByte(Old, 'l') || !ProbeHandleId(Old, &OldId) || OldId != LowerId)
      goto Done;
    Step = 2;
    Writer = OpenPosixProbeFile(Path, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
    if (!WritePosixProbeByte(Writer, 'u') || !ReadPosixProbeByte(Writer, 'u') ||
        !ReadPosixProbeByte(Old, 'l') || !QueryFileId(Upper, Name, &UpperId) ||
        !ProbeHandleId(Writer, &WriterId) || !ProbeHandleId(Old, &OldAfter))
      goto Done;
    printf("Copy-up with open handles: lower=%llx upper=%llx old=%llx writer=%llx\n",
           LowerId, UpperId, OldAfter, WriterId);
    /* WinFsp can reuse the live name's file node and thus its lower ID.
       Still require distinct backing data and validate both directory queries. */
    LiveIdsMatch = OldAfter == LowerId && (WriterId == LowerId || WriterId == UpperId);
    if (!QueryDirectoryId(Mount, Name, TRUE, &Exact) ||
        !QueryDirectoryId(Mount, Name, FALSE, &Bulk) || UpperId != Exact || UpperId != Bulk)
      goto Done;
    printf("Copy-up directory IDs with handles held: bulk/exact=%llx/%llx\n", Bulk, Exact);
    CloseHandle(Writer);
    CloseHandle(Old);
    Writer = Old = INVALID_HANDLE_VALUE;
  }
  Step = 3;
  if (!QueryFileId(Upper, Name, &UpperId) || !QueryFileId(Mount, Name, &Fresh) ||
      !QueryDirectoryId(Mount, Name, TRUE, &Exact) ||
      !QueryDirectoryId(Mount, Name, FALSE, &Bulk) || !PosixPathIs(Path, 'u'))
    goto Done;
  printf("Copy-up after reopening: native upper=%llx mounted bulk/exact/handle=%llx/%llx/%llx\n",
         UpperId, Bulk, Exact, Fresh);
  if (LiveIdsMatch && UpperId == Bulk && UpperId == Exact && UpperId == Fresh)
    Step = 0;
Done:
  if (Writer != INVALID_HANDLE_VALUE)
    CloseHandle(Writer);
  if (Old != INVALID_HANDLE_VALUE)
    CloseHandle(Old);
  if (Step)
    fprintf(stderr, "Copy-up ID probe failed at step %d\n", Step);
  free(Path);
  return Step ? 242 : 0;
}

int wmain(int argc, wchar_t **argv) {
  if (argc == 6 && !wcscmp(argv[1], L"--directory-copy-up-ids"))
    return LoadEaFunctions() && g_QueryDirectory ?
        TestFileIdsAfterCopy(argv[2], argv[3], argv[4], !wcscmp(argv[5], L"write")) : 150;
  if (argc == 5 && !wcscmp(argv[1], L"--directory-file-ids"))
    return LoadEaFunctions() && g_QueryDirectory ? TestDirectoryFileIds(argv[2], argv[3], argv[4]) : 150;
  if (argc == 4 && !wcscmp(argv[1], L"--directory-name-casing"))
    return LoadEaFunctions() && g_QueryDirectory ? TestDirectoryNameCasing(argv[2], argv[3]) : 150;
  if (argc == 6 && !wcscmp(argv[1], L"--lower-directory-ea-sizes"))
    return LoadEaFunctions() && g_QueryDirectory ?
        TestLowerDirectoryEaSizes(argv[2], argv[3], argv[4], !wcscmp(argv[5], L"write")) : 150;
  if (argc == 3 && !wcscmp(argv[1], L"--compressed-upper-setup"))
    return TestCompressedUpperSetup(argv[2]);
  if (argc == 5 && !wcscmp(argv[1], L"--sparse-resize"))
    return TestSparseResize(argv[2], argv[3], argv[4]);
  if (argc == 6 && !wcscmp(argv[1], L"--sparse-copy-up"))
    return TestSparseCopyUp(argv[2], argv[3], argv[4], argv[5]);
  if (argc == 5 && !wcscmp(argv[1], L"--sparse-allocation"))
    return LoadEaFunctions() && g_QueryDirectory ?
        TestSparseAllocation(argv[2], argv[3], !wcscmp(argv[4], L"write")) : 150;
  if (argc == 4 && !wcscmp(argv[1], L"--directory-ea-sizes"))
    return LoadEaFunctions() && g_QueryDirectory ? TestDirectoryEaSizes(argv[2], argv[3]) : 150;
  if (argc == 4 && !wcscmp(argv[1], L"--exact-change-time"))
    return LoadEaFunctions() && g_QueryDirectory ? TestExactChangeTime(argv[2], argv[3]) : 150;
  if (argc == 4 && !wcscmp(argv[1], L"--enum-change-time"))
    return TestEnumeratedChangeTime(argv[2], argv[3]);
  if (argc == 5 && !wcscmp(argv[1], L"--test-change-time"))
    return TestChangeTime(argv[2], argv[3], argv[4], FALSE);
  if (argc == 4 && !wcscmp(argv[1], L"--check-change-time"))
    return TestChangeTime(argv[2], argv[3], NULL, TRUE);
  if (argc == 5 && !wcscmp(argv[1], L"--link-stream"))
    return ProbeLinkStream(argv[2], !wcscmp(argv[3], L"seed"), argv[4]);
  if (argc == 3 && !wcscmp(argv[1], L"--get-dacl"))
    return GetMountedDacl(argv[2]);
  if (argc == 4 && !wcscmp(argv[1], L"--set-dacl"))
    return SetMountedDacl(argv[2], argv[3], FALSE, FALSE);
  if (argc == 4 && !wcscmp(argv[1], L"--set-dacl-readonly"))
    return SetMountedDacl(argv[2], argv[3], TRUE, FALSE);
  if (argc == 4 && !wcscmp(argv[1], L"--deny-lower-link-dacl"))
    return SetMountedDacl(argv[2], argv[3], FALSE, TRUE);
  if (argc == 3 && !wcscmp(argv[1], L"--clean-copy-stages")) {
    g_UpperRoot = NormalizeRootDir(argv[2]);
    if (!g_UpperRoot)
      return 3;
    CleanCopyStages();
    free(g_UpperRoot);
    return 0;
  }
  if (argc == 4 && !wcscmp(argv[1], L"--restricted-upper"))
    return TestRestrictedUpper(argv[2], argv[3]);
  if (argc == 3 && !wcscmp(argv[1], L"--volume-label-retry"))
    return TestVolumeLabelRetry(argv[2]);
  if (argc == 4 && !wcscmp(argv[1], L"--overlay-volume"))
    return TestOverlayVolume(argv[2], argv[3]);
  if ((argc == 4 || argc == 6) && !wcscmp(argv[1], L"--legacy-case-rename"))
    return TestLegacyCaseRename(argv[2], argv[3], argc == 6 ? argv[4] : NULL, argc == 6 ? argv[5] : NULL);
  if (argc == 8 && !wcscmp(argv[1], L"--legacy-lower-dir-rename"))
    return TestLegacyLowerDirectoryRename(argv[2], argv[3], argv[4], argv[5], argv[6],
                                          !wcscmp(argv[7], L"directory"));
  if (argc == 7 && !wcscmp(argv[1], L"--legacy-merged-rename"))
    return TestLegacyMergedDirRename(argv[2], argv[3], argv[4], argv[5], argv[6]);
  if (argc == 7 && !wcscmp(argv[1], L"--legacy-lower-rename"))
    return TestLegacyLowerRename(argv[2], argv[3], argv[4], argv[5], !wcscmp(argv[6], L"replace"));
  if (argc == 8 && !wcscmp(argv[1], L"--legacy-upper-rename"))
    return TestLegacyUpperRename(argv[2], argv[3], argv[4], argv[5], !wcscmp(argv[6], L"replace"),
                                  !wcscmp(argv[7], L"directory"));
  int PosixResult = RunPosixProbe(argc, argv);
  if (PosixResult >= 0)
    return PosixResult;
  if (argc == 6 && !wcscmp(argv[1], L"--warm-directory-ea"))
    return LoadEaFunctions() && g_QueryDirectory ?
        TestWarmDirectoryEa(argv[2], argv[3], wcstoul(argv[4], NULL, 10),
                            !wcscmp(argv[5], L"release")) : 150;
  if (argc == 5 && !wcscmp(argv[1], L"--directory-cache"))
    return TestMountedDirectoryCache(argv[2], argv[3], wcstoul(argv[4], NULL, 10));
  if (argc == 5 && !wcscmp(argv[1], L"--stream-handle-identity"))
    return TestStreamHandleIdentity(argv[2], argv[3], !wcscmp(argv[4], L"rename"));
  if (argc == 6 && !wcscmp(argv[1], L"--stream-cache"))
    return TestMountedStreamCache(!wcscmp(argv[2], L"directory"), argv[3], argv[4],
                                  wcstoul(argv[5], NULL, 10));
  if (argc == 5 && !wcscmp(argv[1], L"--create-preallocated"))
    return TestPreallocatedCreate(argv[2], !wcscmp(argv[3], L"limit"), argv[4]);
  if (argc == 3 && !wcscmp(argv[1], L"--ea-mounted-overwrite"))
    return TestMountedEaOverwrite(argv[2]);
  if (argc == 4 && !wcscmp(argv[1], L"--create-with-ea"))
    return TestEaCreate(argv[3], !wcscmp(argv[2], L"directory"));
  if (argc == 3 && !wcscmp(argv[1], L"--ntfs-link-ea"))
    return LoadEaFunctions() ? TestNativeLinkEa(argv[2]) : 150;
  if (argc == 4 && !wcscmp(argv[1], L"--native-ea"))
    return LoadEaFunctions() ? NativeEaProbe(argv[2], argv[3]) : 150;
  if (argc == 4 && (!wcscmp(argv[1], L"--match-eas") || !wcscmp(argv[1], L"--match-link-eas")))
    return LoadEaFunctions() ? MatchBackingEas(argv[2], argv[3], !wcscmp(argv[1], L"--match-link-eas")) : 150;
  if (argc == 6 && !wcscmp(argv[1], L"--directory-stream"))
    return DirectoryStreamProbe(argv[2], argv[3], argv[4], argv[5]);
  if (argc == 3 && !wcscmp(argv[1], L"--guid-identity"))
    return TestGuidIdentity(argv[2]);
  if (argc >= 2 && !wcscmp(argv[1], L"--link-control"))
    return LinkControl(argc, argv);
  if (argc != 7 && argc != 6 && argc != 5 && argc != 4 && argc != 3)
    return 2;
  g_LowerRoot = NormalizeRootDir(argv[1]);
  g_UpperRoot = NormalizeRootDir(argv[2]);
  if (!g_LowerRoot || !g_UpperRoot ||
      !QueryVolumeFeatures(g_LowerRoot, &g_LowerHasAcls, &g_LowerHasStreams, &g_LowerHasEas) ||
      !LoadEaFunctions())
    return 3;
  if (argc == 6) {
    int Result = !wcscmp(argv[3], L"lower-link-dacl-retry") ?
        TestLowerLinkDaclRetry(!wcscmp(argv[4], L"dir"), argv[5]) : 2;
    free(g_LowerRoot);
    free(g_UpperRoot);
    return Result;
  }
  if (argc == 5 && !wcscmp(argv[3], L"posix-whiteout"))
    return RunPosixWhiteoutProbe(argv[4]);
  if (argc == 4) {
    int Result;
    if (!wcscmp(argv[3], L"enum")) {
      Result = TestDirectoryReadFailure(TRUE);
      if (!Result)
        Result = TestDirectoryReadFailure(FALSE);
    } else if (!wcscmp(argv[3], L"overwrite-allocation")) {
      Result = TestOverwriteAllocation(FALSE);
    } else if (!wcscmp(argv[3], L"overwrite-full")) {
      Result = TestOverwriteAllocation(TRUE);
    } else if (!wcscmp(argv[3], L"allocation")) {
      Result = TestAllocationCleanup(FALSE, FALSE);
      if (!Result)
        Result = TestAllocationCleanup(TRUE, TRUE);
    } else if (!wcscmp(argv[3], L"lookup")) {
      Result = TestNamedLookup();
    } else if (!wcscmp(argv[3], L"write-through-rebind")) {
      Result = TestWriteThroughRebind();
    } else if (!wcscmp(argv[3], L"write-through-overwrite")) {
      Result = TestWriteThroughCreateAndOverwrite();
    } else if (!wcscmp(argv[3], L"rename-lookup")) {
      Result = TestRenameLookupError();
    } else if (!wcscmp(argv[3], L"rename-late-lower-directory")) {
      Result = TestRenameLateLowerDirectory();
    } else if (!wcscmp(argv[3], L"copy-directory-time")) {
      Result = TestCopyDirectoryMetadata();
    } else if (!wcscmp(argv[3], L"copy-sparse-failure-retry")) {
      Result = TestSparseFailureRetry();
    } else if (!wcscmp(argv[3], L"copy-stream-failure")) {
      Result = TestStreamCopy(FALSE);
    } else if (!wcscmp(argv[3], L"copy-stream-success")) {
      Result = TestStreamCopy(TRUE);
    } else if (!wcscmp(argv[3], L"copy-ea-failure-retry")) {
      Result = TestEaCopy(FALSE);
      if (!Result)
        Result = TestEaCopy(TRUE);
    } else if (!wcscmp(argv[3], L"copy-source-time")) {
      Result = TestCopySourceTimeError();
    } else if (!wcscmp(argv[3], L"lower-link-rollback")) {
      Result = TestLowerLinkRollback(FALSE, FALSE, FALSE);
      if (!Result)
        Result = TestLowerLinkRollback(TRUE, FALSE, FALSE);
    } else if (!wcscmp(argv[3], L"lower-link-ea-rollback")) {
      Result = TestLowerLinkRollback(FALSE, TRUE, FALSE);
      if (!Result)
        Result = TestLowerLinkRollback(TRUE, TRUE, FALSE);
    } else if (!wcscmp(argv[3], L"append-interleaving")) {
      Result = TestAppendInterleaving(FALSE);
      if (!Result)
        Result = TestAppendInterleaving(TRUE);
    } else if (!wcscmp(argv[3], L"constrained-write")) {
      Result = TestConstrainedWrites();
    } else if (!wcscmp(argv[3], L"basic-info")) {
      Result = TestBasicInfoUpdate();
    } else if (!wcscmp(argv[3], L"create-rollback")) {
      Result = TestCreateRollback(FALSE);
      if (!Result)
        Result = TestCreateRollback(TRUE);
    } else if (!wcscmp(argv[3], L"create-lookup")) {
      Result = TestCreateLookupError();
    } else if (!wcscmp(argv[3], L"open-lookup")) {
      Result = TestOpenLookupError();
    } else if (!wcscmp(argv[3], L"delete-publication")) {
      Result = TestDeletePublication(FALSE, FALSE);
      if (!Result)
        Result = TestDeletePublication(TRUE, FALSE);
    } else if (!wcscmp(argv[3], L"delete-link")) {
      Result = TestDeletePublication(FALSE, TRUE);
      if (!Result)
        Result = TestDeletePublication(TRUE, TRUE);
    } else if (!wcscmp(argv[3], L"delete-staged") ||
               !wcscmp(argv[3], L"delete-staged-recovered")) {
      Result = TestStagedDirectoryDelete(!wcscmp(argv[3], L"delete-staged-recovered"));
    } else if (!wcscmp(argv[3], L"lower-link-stream-rollback")) {
      Result = TestLowerLinkRollback(FALSE, FALSE, TRUE);
      if (!Result)
        Result = TestLowerLinkRollback(TRUE, FALSE, TRUE);
    } else if (!wcscmp(argv[3], L"replace-lookup")) {
      Result = TestReplacementLowerLookup();
    } else if (!wcscmp(argv[3], L"rename-unknown")) {
      InitializeCriticalSection(&g_CopyUpCs);
      Result = TestRenameUnknownLower(FALSE);
      if (!Result)
        Result = TestRenameUnknownLower(TRUE);
      DeleteCriticalSection(&g_CopyUpCs);
    } else if (!wcscmp(argv[3], L"delete-unknown")) {
      Result = TestDeleteUnknownLower(FALSE);
      if (!Result)
        Result = TestDeleteUnknownLower(TRUE);
    } else {
      Result = !wcscmp(argv[3], L"delete") ? TestDeleteScan() : 2;
    }
    free(g_LowerRoot);
    free(g_UpperRoot);
    return Result;
  }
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
  PauseDirectoryPublish = wcscmp(argv[6], L"directory-pause") == 0;
  PauseDirectoryCreation = wcscmp(argv[6], L"directory-create") == 0;
  if (PauseDirectoryCreation) {
    RealNtCreate = g_NtCreate;
    g_NtCreate = PauseAfterStageCreate;
  }
  PWSTR Src = StrCat3(g_LowerRoot, L"\\", argv[3]);
  PWSTR Dst = StrCat3(g_UpperRoot, L"\\", argv[3]);
  if (!Src || !Dst)
    return 5;
  DWORD Attributes = GetFileAttributesW(Src);
  NTSTATUS Status = (PauseDirectoryPublish || PauseDirectoryCreation) ? CopyUpperDirectory(Src, Attributes, Dst) :
      CopyFileRaw(Src, Attributes, Dst);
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
