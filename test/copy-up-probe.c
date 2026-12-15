/* Test-only barriers and injected backing I/O failures. */
#include <windows.h>
#include <aclapi.h>
#include <wchar.h>
#include <stdlib.h>

static HANDLE Ready, Resume;
static LONG Writes;
static BOOL FailSecondWrite;
static PCWSTR ExpectedMoveMarker;
static BOOL SawMoveMarker;
static PCWSTR SourceOpenPath, DestinationOpenPath;
static BOOL DenySourceOpen;
static const DWORD ProbeAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
static BOOL FailFindNext, ProbeDelete;
static PCWSTR UnreadableAttributes, LookupPath;
static DWORD LookupError;
static HANDLE FailedAllocationHandle, FailedBasicInfoHandle;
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
static PCWSTR FailedSetAttributesPath;

/* Baseline used a path call and ignored its result. */
static BOOL WINAPI TestSetFileAttributes(PCWSTR Path, DWORD Attributes) {
  if (FailedSetAttributesPath && !wcscmp(Path, FailedSetAttributesPath)) {
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  return SetFileAttributesW(Path, Attributes);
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

static BOOL FailLinkPublication;
static HANDLE FailedEofHandle;

static BOOL WINAPI TestSetFileInfo(HANDLE File, FILE_INFO_BY_HANDLE_CLASS Class,
                                   LPVOID Info, DWORD Size) {
  if (Class == FileRenameInfo && DirectoryCollisionPath &&
      Size >= FIELD_OFFSET(FILE_RENAME_INFO, FileName)) {
    FILE_RENAME_INFO *Rename = Info;
    SIZE_T Bytes = wcslen(DirectoryCollisionPath) * sizeof(WCHAR);
    if (Rename->FileNameLength == Bytes &&
        Bytes <= Size - FIELD_OFFSET(FILE_RENAME_INFO, FileName) &&
        !memcmp(Rename->FileName, DirectoryCollisionPath, Bytes))
      TestCreateDirectory(DirectoryCollisionPath, NULL);
  }
  if (Class == FileRenameInfo && FailLinkPublication) {
    SetLastError(ERROR_SHARING_VIOLATION);
    return FALSE;
  }
  if (Class == FileBasicInfo && File == FailedBasicInfoHandle) {
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  if (Class == FileEndOfFileInfo && File == FailedEofHandle) {
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  if (Class == FileAllocationInfo && File == FailedAllocationHandle) {
    SetLastError(ERROR_DISK_FULL);
    return FALSE;
  }
  return SetFileInformationByHandle(File, Class, Info, Size);
}
static PCWSTR BlockedMarker, BlockedDelete, ExpectedDeleteMarker;
static BOOL SawDeleteMarker, KeepStagedMarkers;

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

static DWORD WINAPI TestGetFileAttributes(PCWSTR Path) {
  if (UnreadableAttributes && !wcscmp(Path, UnreadableAttributes)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_FILE_ATTRIBUTES;
  }
  return GetFileAttributesW(Path);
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
  if (!ExpectedMoveMarker)
    return MoveFileExW(OldName, NewName, Flags);
  SawMoveMarker = GetFileAttributesW(ExpectedMoveMarker) != INVALID_FILE_ATTRIBUTES;
  SetLastError(ERROR_SHARING_VIOLATION);
  return FALSE;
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
  if (!Ready)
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

#define wmain OverlayProductionMain
#define WriteFile TestWriteFile
#define MoveFileExW TestMoveFileEx
#define CreateFileW TestCreateFile
#define CreateDirectoryW TestCreateDirectory
#define SetFileAttributesW TestSetFileAttributes
#define GetFileTime TestGetFileTime
#define SetFileTime TestSetFileTime
#define SetFileInformationByHandle TestSetFileInfo
#define GetFileInformationByHandle TestGetFileInformation
#define calloc TestCalloc
#define DeleteFileW TestDeleteFile
#define RemoveDirectoryW TestRemoveDirectory
#define FindNextFileW TestFindNextFile
#define FindFirstFileExW TestFindFirstFileEx
#define GetFileAttributesW TestGetFileAttributes
#include "../ovlfs.c"
#undef GetFileAttributesW
#undef FindFirstFileExW
#undef FindNextFileW
#undef RemoveDirectoryW
#undef DeleteFileW
#undef calloc
#undef GetFileInformationByHandle
#undef SetFileInformationByHandle
#undef SetFileTime
#undef GetFileTime
#undef SetFileAttributesW
#undef CreateDirectoryW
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
  if (!NT_SUCCESS(R) || Bytes != Size || memcmp(Before, After, Size)) {
    fprintf(stderr, "Directory retry reused a partial snapshot: upper=%d status=0x%08lX bytes=%lu expected=%lu\n",
            Upper, (ULONG)R, Bytes, Size);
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
  LookupPath = Upper;
  for (SIZE_T I = 0; I < ARRAYSIZE(Errors); ++I) {
    LookupError = Errors[I];
    R = OvlGetDirInfoByName(NULL, &Parent, L"shared.txt", Info);
    if (MissingPath(LookupError) ? (!NT_SUCCESS(R) || Info->FileInfo.FileSize != 5)
                                 : (R != W32Err(LookupError))) {
      fprintf(stderr, "Unexpected named lookup: error=%lu status=0x%08lX\n",
              LookupError, (ULONG)R);
      return 22;
    }
  }
  LookupPath = NULL;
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

  NTSTATUS R = OvlRename(NULL, &Desc, OldName, NewName, TRUE);
  if (!NT_SUCCESS(R) || wcscmp(Desc.RelName, NewName))
    return 36;
  free(Desc.RelName);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  free(UpperDestination);
  free(LowerDestination);
  return 0;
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
    if (!SawDeleteMarker || GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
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
  if (GetFileAttributesW(Desc.UpperPath) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Desc.LowerPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    return 47;

  free(Marker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  return 0;
}

static int TestStagedDirectoryDelete(void) {
  static WCHAR Name[] = L"\\delete-staged";
  static WCHAR Child[] = L"\\delete-staged\\child.txt";
  OVL_DESC Desc = {0};
  Desc.RelName = Name;
  Desc.UpperPath = StrCat2(g_UpperRoot, Name);
  Desc.LowerAttributes = GetLowerAttributes(Name, &Desc.LowerPath);
  Desc.UpperExists = TRUE;
  Desc.IsDirectory = TRUE;
  PWSTR Marker = WhiteoutPathOf(Name);
  PWSTR ChildMarker = WhiteoutPathOf(Child);
  if (!Desc.UpperPath || !Desc.LowerPath || !Marker || !ChildMarker ||
      !NT_SUCCESS(MakeWhiteout(Child)))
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

  KeepStagedMarkers = TRUE;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  KeepStagedMarkers = FALSE;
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
                       ProbeAccess, &Context, &Info.FileInfo);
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
                       ProbeAccess, &Context, &Info.FileInfo);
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
  NTSTATUS R = OvlOpen(NULL, Old, FILE_NON_DIRECTORY_FILE, ProbeAccess, &Context, &Info.FileInfo);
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
  Desc.GrantedAccess = FILE_WRITE_ATTRIBUTES;
  FSP_FSCTL_FILE_INFO Info;
  if (!SetFileAttributesW(Path, FILE_ATTRIBUTE_SYSTEM))
    return 66;

  for (int Phase = RealLimit ? 1 : 0; Phase < 2; ++Phase) {
    FailedSetAttributesPath = Phase == 0 ? Path : NULL;
    FailedBasicInfoHandle = Phase == 0 ? Writer : NULL;
    FailedAllocationHandle = Phase == 1 && !RealLimit ? Writer : NULL;
    NTSTATUS R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, FALSE,
                              RealLimit ? 268435456ull + 4096 : 65536, &Info);
    FailedSetAttributesPath = NULL;
    FailedBasicInfoHandle = FailedAllocationHandle = NULL;
    LARGE_INTEGER Zero = {0};
    char Buffer[sizeof Payload];
    if (R != (Phase == 0 ? W32Err(ERROR_WRITE_FAULT) : STATUS_DISK_FULL) ||
        !NT_SUCCESS(OvlGetFileInfo(NULL, &Desc, &Info)) ||
        Info.FileSize != sizeof Payload ||
        (Info.FileAttributes & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN)) != FILE_ATTRIBUTE_SYSTEM ||
        !SetFilePointerEx(Writer, Zero, NULL, FILE_BEGIN) ||
        !ReadFile(Writer, Buffer, sizeof Buffer, &Count, NULL) || Count != sizeof Buffer ||
        memcmp(Buffer, Payload, sizeof Buffer)) {
      fprintf(stderr, "Failed overwrite did not preserve data and attributes: phase=%d status=0x%08lX\n",
              Phase, (ULONG)R);
      return 67;
    }
  }

  NTSTATUS R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, FALSE, 65536, &Info);
  if (!NT_SUCCESS(R) || Info.FileSize != 0 || Info.AllocationSize < 65536 ||
      (Info.FileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) !=
          (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) {
    fprintf(stderr, "Overwrite retry lost its reservation: status=0x%08lX size=%llu allocation=%llu\n",
            (ULONG)R, Info.FileSize, Info.AllocationSize);
    return 68;
  }
  R = OvlOverwrite(NULL, &Desc, 0, TRUE, 0, &Info);
  if (!NT_SUCCESS(R) ||
      (Info.FileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE)) !=
          FILE_ATTRIBUTE_ARCHIVE)
    return 68;
  CloseHandle(Writer);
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

static int TestLowerLinkRollback(void) {
  static WCHAR Old[] = L"\\lower-move-file", New[] = L"\\lower-move-file-dest";
  PVOID Context = NULL;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  NTSTATUS R = OvlOpen(NULL, Old, FILE_OPEN_REPARSE_POINT | FILE_NON_DIRECTORY_FILE,
                        DELETE | ProbeAccess, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Cannot open lower link for rename probe: 0x%08lX\n", (ULONG)R);
    return 107;
  }
  OVL_DESC *Desc = Context;
  PWSTR Marker = WhiteoutPathOf(Old), Destination = StrCat2(g_UpperRoot, New);
  if (!Marker || !Destination)
    return 108;

  FailLinkPublication = TRUE;
  R = OvlRename(NULL, Desc, Old, New, FALSE);
  FailLinkPublication = FALSE;
  if (R != W32Err(ERROR_SHARING_VIOLATION) || Desc->UpperExists ||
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

/* The DwarFS fixture has one or more real entries. Match the full list
   length and bytes, using zeroed buffers for backing alignment padding. */
static int MatchBackingEas(PCWSTR Source, PCWSTR Copy) {
  HANDLE L = CreateFileW(Source, FILE_READ_EA, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS, NULL);
  HANDLE U = CreateFileW(Copy, FILE_READ_EA, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS, NULL);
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
  NTSTATUS R = CreateWithEas(Normalized, Options, GENERIC_READ | GENERIC_WRITE,
                              FILE_ATTRIBUTE_NORMAL, NULL, 0, Entry, sizeof Entry, &H);
  if (NT_SUCCESS(R))
    CloseHandle(H);
  if (R != STATUS_INVALID_EA_NAME || GetFileAttributesW(Normalized) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Invalid create EA published a name: %08lX\n", (ULONG)R);
    free(Normalized);
    return 157;
  }

  Entry[8] = 'A';
  R = CreateWithEas(Normalized, Options, GENERIC_READ | GENERIC_WRITE,
                      FILE_ATTRIBUTE_NORMAL, NULL, Directory ? 0 : 65536, Entry, sizeof Entry, &H);
  if (NT_SUCCESS(R))
    CloseHandle(H);
  int Result = NT_SUCCESS(R) ? NativeEaProbe(L"check", Normalized) : 158;
  if (Result)
    fprintf(stderr, "EA create failed: directory=%d, status=%08lX\n", Directory, (ULONG)R);
  free(Normalized);
  return Result;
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
  CHAR Body[4];
  if (Ads == INVALID_HANDLE_VALUE || !ReadFile(Ads, Body, sizeof Body, &Transferred, NULL) ||
      Transferred != sizeof Body || memcmp(Body, "kept", sizeof Body))
    return 165;
  CloseHandle(Ads);
  CloseHandle(Parent);
  free(Stream);
  free(Path);
  return 0;
}

static int TestEaOverwriteRollback(PCWSTR Root) {
  BYTE Ea[] = {
    0,0,0,0, 0,8,4,0, 'N','E','W','.','T','E','S','T',0, 0,0x13,0x37,0xff
  };
  PWSTR Path = StrCat2(Root, L"\\ea-overwrite-rollback.bin");
  BOOLEAN Acls;
  if (!Path || !LoadEaFunctions() || !QueryVolumeFeatures(Root, &Acls, NULL, &g_UpperHasEas) ||
      !g_UpperHasEas)
    return 166;
  HANDLE H = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD Count;
  if (H == INVALID_HANDLE_VALUE || !WriteFile(H, "original", 8, &Count, NULL) ||
      NativeEaProbe(L"set", Path))
    return 167;
  OVL_DESC Desc = {0};
  Desc.Handle = H;
  Desc.UpperExists = TRUE;
  Desc.GrantedAccess = FILE_GENERIC_READ | FILE_GENERIC_WRITE;
  FSP_FSCTL_FILE_INFO Info = {0};
  FailedEofHandle = H;
  NTSTATUS R = OvlOverwriteEx(NULL, &Desc, FILE_ATTRIBUTE_NORMAL, FALSE, 0,
                              (PVOID)Ea, sizeof Ea, &Info);
  FailedEofHandle = NULL;
  CHAR Data[8];
  BOOL Good = R == W32Err(ERROR_WRITE_FAULT) &&
      SetFilePointer(H, 0, NULL, FILE_BEGIN) == 0 &&
      ReadFile(H, Data, sizeof Data, &Count, NULL) &&
      Count == sizeof Data && !memcmp(Data, "original", sizeof Data) &&
      !NativeEaProbe(L"check", Path);
  if (!Good)
    fprintf(stderr, "EA rollback lost previous contents or EAs: %08lX\n", (ULONG)R);
  CloseHandle(H);
  Good = DeleteFileW(Path) && Good;
  free(Path);
  return Good ? 0 : 168;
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


typedef NTSTATUS (NTAPI *SET_FILE_INFORMATION)(HANDLE, PIO_STATUS_BLOCK, PVOID,
                                                ULONG, FILE_INFORMATION_CLASS);

static HANDLE OpenPosixProbeFile(PCWSTR Path, DWORD Access, DWORD Disposition) {
  return CreateFileW(Path, Access, OVL_SHARE, NULL, Disposition,
                     FILE_ATTRIBUTE_NORMAL, NULL);
}

static BOOL ReadPosixProbeByte(HANDLE H, CHAR Expected) {
  CHAR Byte;
  DWORD N;
  return H != INVALID_HANDLE_VALUE &&
         SetFilePointer(H, 0, NULL, FILE_BEGIN) == 0 &&
         ReadFile(H, &Byte, sizeof Byte, &N, NULL) && N == 1 && Byte == Expected;
}

static BOOL WritePosixProbeByte(HANDLE H, CHAR Byte) {
  DWORD N;
  return H != INVALID_HANDLE_VALUE &&
         WriteFile(H, &Byte, sizeof Byte, &N, NULL) && N == 1;
}

/* Exercise both extended operations, not just the volume capability bit. */
static int TestPosixBoundary(PCWSTR Dir, BOOL Supported) {
  static const WCHAR NewName[] = L"live";
  typedef struct {
    ULONG Flags;
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[ARRAYSIZE(NewName)];
  } PROBE_RENAME;
  enum { DispositionEx = 64, RenameEx = 65 };
  SET_FILE_INFORMATION SetInfo = (SET_FILE_INFORMATION)GetProcAddress(
      GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile");
  PWSTR Live = StrCat2(Dir, L"\\live"), Incoming = StrCat2(Dir, L"\\incoming");
  HANDLE Old = INVALID_HANDLE_VALUE, Source = INVALID_HANDLE_VALUE;
  HANDLE Current = INVALID_HANDLE_VALUE, Replacement = INVALID_HANDLE_VALUE;
  NTSTATUS Rename = STATUS_UNSUCCESSFUL, Unlink = STATUS_UNSUCCESSFUL;
  int Result = 180;
  if (!SetInfo || !Live || !Incoming)
    goto End;
  Old = OpenPosixProbeFile(Live, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  Source = OpenPosixProbeFile(Incoming, GENERIC_READ | GENERIC_WRITE | DELETE, CREATE_NEW);
  if (!WritePosixProbeByte(Old, 'a') || !WritePosixProbeByte(Source, 'b'))
    goto End;

  PROBE_RENAME Info = {0};
  Info.Flags = 3; /* REPLACE_IF_EXISTS | POSIX_SEMANTICS */
  Info.FileNameLength = sizeof NewName - sizeof(WCHAR);
  memcpy(Info.FileName, NewName, Info.FileNameLength);
  IO_STATUS_BLOCK Io = {0};
  Rename = SetInfo(Source, &Io, &Info, FIELD_OFFSET(PROBE_RENAME, FileName) +
                   Info.FileNameLength, (FILE_INFORMATION_CLASS)RenameEx);

  ULONG Disposition = 3; /* DELETE | POSIX_SEMANTICS */
  if (!Supported) {
    Unlink = SetInfo(Source, &Io, &Disposition, sizeof Disposition,
                     (FILE_INFORMATION_CLASS)DispositionEx);
    Current = OpenPosixProbeFile(Live, GENERIC_READ, OPEN_EXISTING);
    Replacement = OpenPosixProbeFile(Incoming, GENERIC_READ, OPEN_EXISTING);
    if (Rename == STATUS_INVALID_PARAMETER && Unlink == STATUS_INVALID_PARAMETER &&
        ReadPosixProbeByte(Old, 'a') && ReadPosixProbeByte(Current, 'a') &&
        ReadPosixProbeByte(Replacement, 'b'))
      Result = 0;
    goto End;
  }

  if (!NT_SUCCESS(Rename) || !ReadPosixProbeByte(Old, 'a'))
    goto End;
  if (GetFileAttributesW(Incoming) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND)
    goto End;
  Current = OpenPosixProbeFile(Live, GENERIC_READ, OPEN_EXISTING);
  if (!ReadPosixProbeByte(Current, 'b'))
    goto End;
  Unlink = SetInfo(Source, &Io, &Disposition, sizeof Disposition,
                   (FILE_INFORMATION_CLASS)DispositionEx);
  if (!NT_SUCCESS(Unlink))
    goto End;
  CloseHandle(Source);
  Source = INVALID_HANDLE_VALUE;
  if (GetFileAttributesW(Live) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND || !ReadPosixProbeByte(Current, 'b'))
    goto End;
  Replacement = OpenPosixProbeFile(Live, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  if (WritePosixProbeByte(Replacement, 'c') && ReadPosixProbeByte(Replacement, 'c') &&
      ReadPosixProbeByte(Current, 'b') && ReadPosixProbeByte(Old, 'a'))
    Result = 0;

End:
  if (Replacement != INVALID_HANDLE_VALUE) CloseHandle(Replacement);
  if (Current != INVALID_HANDLE_VALUE) CloseHandle(Current);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  if (Result)
    fprintf(stderr, "POSIX boundary: supported=%d rename=0x%08lX unlink=0x%08lX last=%lu\n",
            Supported, (ULONG)Rename, (ULONG)Unlink, GetLastError());
  free(Incoming);
  free(Live);
  return Result;
}


static BOOL PosixPathIs(PCWSTR Path, CHAR Byte) {
  HANDLE H = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  if (H == INVALID_HANDLE_VALUE)
    return !Byte && GetLastError() == ERROR_FILE_NOT_FOUND;
  BOOL Ok = Byte && ReadPosixProbeByte(H, Byte);
  CloseHandle(H);
  return Ok;
}

/* Test seam: commit the existing whiteout before detaching the upper
   name by handle. The public mount still rejects extended disposition. */
static NTSTATUS ProbePosixDetach(PCWSTR Rel, HANDLE Backing, BOOL *Attempted) {
  *Attempted = FALSE;
  HANDLE Marker;
  NTSTATUS R = PrepareWhiteout(Rel, &Marker);
  if (!NT_SUCCESS(R))
    return R;
  if (Backing != INVALID_HANDLE_VALUE) {
    ULONG Flags = 3; /* DELETE | POSIX_SEMANTICS */
    *Attempted = TRUE;
    if (!SetFileInformationByHandle(Backing, FileDispositionInfoEx, &Flags, sizeof Flags))
      R = W32Err(GetLastError());
  }
  return FinishWhiteout(Marker, R);
}

static int TestPosixWhiteout(PCWSTR Mount, BOOL Shadow) {
  PCWSTR Rel = Shadow ? L"\\posix-unlink-shadow" : L"\\posix-unlink-lower";
  PWSTR Visible = StrCat2(Mount, Rel), Upper = StrCat2(g_UpperRoot, Rel);
  PWSTR Lower = StrCat2(g_LowerRoot, Rel), Marker = WhiteoutPathOf(Rel);
  HANDLE Held = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  BOOL Attempted;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!Visible || !Upper || !Lower || !Marker)
    goto End;
  if (Shadow) {
    New = OpenPosixProbeFile(Upper, GENERIC_WRITE, CREATE_NEW);
    if (!WritePosixProbeByte(New, 'u'))
      goto End;
    CloseHandle(New);
    New = INVALID_HANDLE_VALUE;
  }
  CHAR Old = Shadow ? 'u' : 'l';
  Held = OpenPosixProbeFile(Shadow ? Upper : Lower, GENERIC_READ, OPEN_EXISTING);
  if (!ReadPosixProbeByte(Held, Old) || !PosixPathIs(Visible, Old))
    goto End;

  if (Shadow) {
    Step = 2;
    Del = OpenPosixProbeFile(Upper, DELETE, OPEN_EXISTING);
    if (Del == INVALID_HANDLE_VALUE)
      goto End;
    BlockedMarker = Marker;
    R = ProbePosixDetach(Rel, Del, &Attempted);
    BlockedMarker = NULL;
    if (NT_SUCCESS(R) || Attempted || !PosixPathIs(Visible, 'u'))
      goto End;
    Step = 3;
    /* An actual native failure: Held was opened without DELETE. */
    R = ProbePosixDetach(Rel, Held, &Attempted);
    if (NT_SUCCESS(R) || !Attempted || !PosixPathIs(Marker, 0) || !PosixPathIs(Visible, 'u'))
      goto End;
  }
  Step = 4;
  R = ProbePosixDetach(Rel, Del, &Attempted);
  if (!NT_SUCCESS(R) || Attempted != Shadow)
    goto End;
  if (Del != INVALID_HANDLE_VALUE) {
    CloseHandle(Del);
    Del = INVALID_HANDLE_VALUE;
  }
  Step = 5;
  if (!PosixPathIs(Visible, 0) || !ReadPosixProbeByte(Held, Old) || !PosixPathIs(Lower, 'l'))
    goto End;
  Step = 6;
  New = OpenPosixProbeFile(Visible, GENERIC_WRITE, CREATE_NEW);
  if (!WritePosixProbeByte(New, 'n'))
    goto End;
  CloseHandle(New);
  New = INVALID_HANDLE_VALUE;
  Step = 7;
  if (PosixPathIs(Visible, 'n') && ReadPosixProbeByte(Held, Old) &&
      DeleteFileW(Visible) && PosixPathIs(Visible, 0) && PosixPathIs(Lower, 'l'))
    Step = 0;

End:
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Held != INVALID_HANDLE_VALUE) CloseHandle(Held);
  if (Step)
    fprintf(stderr, "Whiteout unlink probe: shadow=%d step=%d status=0x%08lX\n",
            Shadow, Step, (ULONG)R);
  free(Visible); free(Upper); free(Lower); free(Marker);
  return Step ? 181 : 0;
}


static int TestPosixMountedUnlink(PCWSTR Path, BOOL LowerOnly) {
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  CHAR Original = LowerOnly ? 'l' : 'u';
  ULONG Disposition = 3; /* DELETE | POSIX_SEMANTICS */
  int Step = 1;
  Old = OpenPosixProbeFile(Path, LowerOnly ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE,
                          OPEN_EXISTING);
  if (!ReadPosixProbeByte(Old, Original))
    goto End;
  Step = 2;
  DWORD Access = DELETE | GENERIC_READ | (LowerOnly ? 0 : GENERIC_WRITE);
  ULONG Keep = 0; /* DO_NOT_DELETE */
  Del = OpenPosixProbeFile(Path, Access, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Disposition, sizeof Disposition) ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Keep, sizeof Keep))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (!PosixPathIs(Path, Original) || !ReadPosixProbeByte(Old, Original))
    goto End;
  Del = OpenPosixProbeFile(Path, Access, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Disposition, sizeof Disposition))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  Step = 3;
  if (!PosixPathIs(Path, 0) || !ReadPosixProbeByte(Old, Original))
    goto End;
  Step = 4;
  New = OpenPosixProbeFile(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  if (!WritePosixProbeByte(New, 'n') || !PosixPathIs(Path, 'n') ||
      !ReadPosixProbeByte(Old, Original))
    goto End;
  Step = 5;
  if (!LowerOnly && (SetFilePointer(Old, 0, NULL, FILE_BEGIN) != 0 ||
      !WritePosixProbeByte(Old, 'x') || !ReadPosixProbeByte(Old, 'x') ||
      !ReadPosixProbeByte(New, 'n')))
    goto End;
  /* Closing the last old handle must not affect the replacement. */
  CloseHandle(Old);
  Old = INVALID_HANDLE_VALUE;
  if (!ReadPosixProbeByte(New, 'n') || !PosixPathIs(Path, 'n'))
    goto End;
  Step = 0;

End:
  if (Step) fprintf(stderr, "Mounted POSIX unlink failed: %ls step=%d last=%lu\n",
                    Path, Step, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  return Step ? 182 : 0;
}


#include "posix-rename.h"

static int TestPosixMountedRename(PCWSTR Src, PCWSTR Dst, BOOL LowerTarget, BOOL LowerSource) {
  HANDLE Source = INVALID_HANDLE_VALUE, OldTarget = INVALID_HANDLE_VALUE;
  HANDLE OldSource = INVALID_HANDLE_VALUE, WriteTarget = INVALID_HANDLE_VALUE;
  DWORD ReadWrite = GENERIC_READ | GENERIC_WRITE;
  CHAR Before = LowerTarget ? 'l' : 't';
  CHAR SourceByte = LowerSource ? 's' : 'a';
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  OldTarget = OpenPosixProbeFile(Dst, LowerTarget ? GENERIC_READ : ReadWrite, OPEN_EXISTING);
  if (LowerSource)
    OldSource = OpenPosixProbeFile(Src, GENERIC_READ, OPEN_EXISTING);
  /* No write access on a lower source: rename itself must perform copy-up. */
  Source = OpenPosixProbeFile(Src, (LowerSource ? GENERIC_READ : ReadWrite) | DELETE, OPEN_EXISTING);
  if (!ReadPosixProbeByte(OldTarget, Before) || !ReadPosixProbeByte(Source, SourceByte) ||
      (LowerSource && !ReadPosixProbeByte(OldSource, SourceByte)))
    goto End;

  Step = 2;
  if (!LowerSource && !LowerTarget) {
    if (MoveFileExW(Src, Dst, MOVEFILE_REPLACE_EXISTING))
      goto End;
    DWORD Error = GetLastError();
    if ((Error != ERROR_ACCESS_DENIED && Error != ERROR_SHARING_VIOLATION) ||
        !PosixPathIs(Src, SourceByte) || !PosixPathIs(Dst, Before))
      goto End;
  }
  R = ProbePosixReplacePath(Source, Src, Dst);
  if (!NT_SUCCESS(R) || !PosixPathIs(Src, 0) ||
      !PosixPathIs(Dst, SourceByte) || !ReadPosixProbeByte(OldTarget, Before))
    goto End;

  Step = 3;
  HANDLE Writer = Source;
  if (LowerSource)
    Writer = WriteTarget = OpenPosixProbeFile(Dst, ReadWrite, OPEN_EXISTING);
  if (Writer == INVALID_HANDLE_VALUE || SetFilePointer(Writer, 0, NULL, FILE_BEGIN) != 0 ||
      !WritePosixProbeByte(Writer, 'b') || !PosixPathIs(Dst, 'b') ||
      !ReadPosixProbeByte(Source, 'b') || !ReadPosixProbeByte(OldTarget, Before) ||
      (LowerSource && !ReadPosixProbeByte(OldSource, SourceByte)))
    goto End;
  if (!LowerTarget && (SetFilePointer(OldTarget, 0, NULL, FILE_BEGIN) != 0 ||
      !WritePosixProbeByte(OldTarget, 'x') || !ReadPosixProbeByte(OldTarget, 'x') ||
      !ReadPosixProbeByte(Source, 'b') || !PosixPathIs(Dst, 'b')))
    goto End;

  Step = 4;
  CloseHandle(OldTarget);
  OldTarget = INVALID_HANDLE_VALUE;
  CloseHandle(Source);
  Source = INVALID_HANDLE_VALUE;
  if (WriteTarget != INVALID_HANDLE_VALUE) {
    CloseHandle(WriteTarget);
    WriteTarget = INVALID_HANDLE_VALUE;
  }
  if (PosixPathIs(Dst, 'b') && DeleteFileW(Dst) &&
      PosixPathIs(Dst, 0) && PosixPathIs(Src, 0) &&
      (!LowerSource || ReadPosixProbeByte(OldSource, SourceByte)))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Mounted POSIX replace failed: %ls lower source=%d step=%d status=0x%08lX last=%lu\n",
                    Dst, LowerSource, Step, (ULONG)R, GetLastError());
  if (WriteTarget != INVALID_HANDLE_VALUE) CloseHandle(WriteTarget);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (OldTarget != INVALID_HANDLE_VALUE) CloseHandle(OldTarget);
  if (OldSource != INVALID_HANDLE_VALUE) CloseHandle(OldSource);
  return Step ? 183 : 0;
}

static int RequirePosixVolume(PCWSTR Path) {
  DWORD Flags = 0;
  if (GetVolumeInformationW(Path, NULL, 0, NULL, NULL, &Flags, NULL, 0) &&
      (Flags & 0x400)) /* FILE_SUPPORTS_POSIX_UNLINK_RENAME */
    return 0;
  fprintf(stderr, "POSIX volume probe: %ls flags=0x%08lX last=%lu\n",
          Path, Flags, GetLastError());
  return 184;
}



static BOOL DirectorySeesReplacementChild(HANDLE Dir, BOOL Expected) {
  union {
    FILE_ID_BOTH_DIR_INFO Align;
    BYTE Bytes[1024];
  } Buffer;
  BOOL Seen = FALSE;
  for (UINT Batch = 0; Batch < 8; Batch++) {
    FILE_INFO_BY_HANDLE_CLASS Info = Batch ? FileIdBothDirectoryInfo : FileIdBothDirectoryRestartInfo;
    if (!GetFileInformationByHandleEx(Dir, Info, Buffer.Bytes, sizeof Buffer.Bytes)) {
      DWORD Error = GetLastError();
      return (Error == ERROR_NO_MORE_FILES || Error == ERROR_FILE_NOT_FOUND) && Seen == Expected;
    }
    for (DWORD Offset = 0;;) {
      FILE_ID_BOTH_DIR_INFO *Entry = (PVOID)(Buffer.Bytes + Offset);
      const WCHAR Name[] = L"replacement-only";
      if (Entry->FileNameLength == sizeof Name - sizeof(WCHAR) &&
          !wcsncmp(Entry->FileName, Name, ARRAYSIZE(Name) - 1))
        Seen = TRUE;
      if (!Entry->NextEntryOffset)
        break;
      if (Entry->NextEntryOffset > sizeof Buffer.Bytes - Offset -
                                 FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName))
        return FALSE;
      Offset += Entry->NextEntryOffset;
    }
  }
  return FALSE;
}

static int TestPosixDirectoryUnlink(PCWSTR Path, DWORD ExpectedError, BOOL VerifyEnumeration) {
  HANDLE Held = INVALID_HANDLE_VALUE, Delete = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  BY_HANDLE_FILE_INFORMATION Before, After, Replacement;
  ULONG Disposition = 3;
  DWORD Error = 0;
  int Step = 1;
  Held = CreateFileW(Path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, OVL_SHARE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  Delete = CreateFileW(Path, DELETE, OVL_SHARE, NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Held == INVALID_HANDLE_VALUE || Delete == INVALID_HANDLE_VALUE ||
      !GetFileInformationByHandle(Held, &Before))
    goto End;
  Step = 2;
  if (!SetFileInformationByHandle(Delete, FileDispositionInfoEx, &Disposition, sizeof Disposition))
    Error = GetLastError();
  CloseHandle(Delete);
  Delete = INVALID_HANDLE_VALUE;
  if (Error != ExpectedError)
    goto End;
  if (ExpectedError) {
    DWORD Attr = GetFileAttributesW(Path);
    if (Attr != INVALID_FILE_ATTRIBUTES && (Attr & FILE_ATTRIBUTE_DIRECTORY))
      Step = 0;
    goto End;
  }

  Step = 3;
  if (GetFileAttributesW(Path) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND || !CreateDirectoryW(Path, NULL))
    goto End;
  Step = 4;
  New = CreateFileW(Path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (New != INVALID_HANDLE_VALUE &&
      GetFileInformationByHandle(Held, &After) &&
      GetFileInformationByHandle(New, &Replacement) &&
      Before.nFileIndexHigh == After.nFileIndexHigh &&
      Before.nFileIndexLow == After.nFileIndexLow &&
      (Before.nFileIndexHigh != Replacement.nFileIndexHigh ||
       Before.nFileIndexLow != Replacement.nFileIndexLow))
    Step = 0;
  if (!Step && VerifyEnumeration) {
    Step = 5;
    PWSTR Child = StrCat2(Path, L"\\replacement-only");
    if (!Child)
      goto End;
    HANDLE H = OpenPosixProbeFile(Child, GENERIC_WRITE, CREATE_NEW);
    free(Child);
    if (H == INVALID_HANDLE_VALUE)
      goto End;
    CloseHandle(H);
    if (DirectorySeesReplacementChild(New, TRUE) &&
        DirectorySeesReplacementChild(Held, FALSE))
      Step = 0;
  }

End:
  if (Step) fprintf(stderr, "POSIX directory unlink: %ls step=%d wanted=%lu disposition=%lu last=%lu\n",
                    Path, Step, ExpectedError, Error, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Delete != INVALID_HANDLE_VALUE) CloseHandle(Delete);
  if (Held != INVALID_HANDLE_VALUE) CloseHandle(Held);
  return Step ? 185 : 0;
}


static HANDLE OpenPosixAds(PCWSTR Path, DWORD Access, DWORD Disposition) {
  return CreateFileW(Path, Access, OVL_SHARE, NULL, Disposition,
                     FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static BOOL AdsHasByte(PCWSTR Path, CHAR Byte) {
  HANDLE H = OpenPosixAds(Path, GENERIC_READ, OPEN_EXISTING);
  BOOL Ok = ReadPosixProbeByte(H, Byte);
  if (H != INVALID_HANDLE_VALUE)
    CloseHandle(H);
  return Ok;
}

static BOOL AdsHostIntact(PCWSTR Host, PCWSTR Sibling, BOOL Directory) {
  DWORD Attr = GetFileAttributesW(Host);
  return Attr != INVALID_FILE_ATTRIBUTES &&
         (Directory ? !!(Attr & FILE_ATTRIBUTE_DIRECTORY) : PosixPathIs(Host, 'h')) &&
         AdsHasByte(Sibling, 'k');
}

static int TestPosixAds(PCWSTR Host, BOOL Directory, BOOL Overlay) {
  PWSTR Path = StrCat2(Host, L":DeleteMe:$DATA"), Sibling = StrCat2(Host, L":KeepMe:$DATA");
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  ULONG Flags = 3; /* DELETE | POSIX_SEMANTICS */
  DWORD Error = 0, ReopenError = 0, Conflict = 0;
  const char *Result = "unclassified", *Reopened = "not-tested";
  int Step = 1;
  if (!Path || !Sibling)
    goto End;
  if (Directory) {
    if (!CreateDirectoryW(Host, NULL))
      goto End;
  } else {
    HANDLE H = OpenPosixProbeFile(Host, GENERIC_WRITE, CREATE_NEW);
    BOOL Ok = WritePosixProbeByte(H, 'h');
    if (H != INVALID_HANDLE_VALUE) CloseHandle(H);
    if (!Ok)
      goto End;
  }
  HANDLE H = OpenPosixAds(Sibling, GENERIC_WRITE, CREATE_NEW);
  BOOL Ok = WritePosixProbeByte(H, 'k');
  if (H != INVALID_HANDLE_VALUE) CloseHandle(H);
  if (!Ok)
    goto End;
  Old = OpenPosixAds(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  Del = OpenPosixAds(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !WritePosixProbeByte(Old, 'a'))
    goto End;

  if (!Overlay) {
    /* Observe same-stream reopen without setting any disposition on the
       reopened handle: it may be unsupported or refer to the host instead. */
    H = ReOpenFile(Old, GENERIC_READ, OVL_SHARE, FILE_FLAG_BACKUP_SEMANTICS);
    if (H == INVALID_HANDLE_VALUE) {
      ReopenError = GetLastError();
      Reopened = "rejected";
    } else {
      Reopened = ReadPosixProbeByte(H, 'a') ? "same-stream" : "not-same-stream";
      CloseHandle(H);
    }
  }

  Step = 2;
  if (!SetFileInformationByHandle(Del, FileDispositionInfoEx, &Flags, sizeof Flags))
    Error = GetLastError();
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (!AdsHostIntact(Host, Sibling, Directory) || !ReadPosixProbeByte(Old, 'a'))
    goto End;
  if (Overlay || Error) {
    if (!Error || (Overlay && Error != ERROR_NOT_SUPPORTED) || !AdsHasByte(Path, 'a'))
      goto End;
    Result = "rejected";
  } else {
    Step = 3;
    New = OpenPosixAds(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
    if (New == INVALID_HANDLE_VALUE) {
      Conflict = GetLastError();
      CloseHandle(Old);
      Old = INVALID_HANDLE_VALUE;
      New = OpenPosixAds(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
      Result = "deferred";
    } else
      Result = "immediate";
    if (!WritePosixProbeByte(New, 'n') || !AdsHasByte(Path, 'n') ||
        (Old != INVALID_HANDLE_VALUE && !ReadPosixProbeByte(Old, 'a')))
      goto End;
  }
  if (Old != INVALID_HANDLE_VALUE) {
    CloseHandle(Old);
    Old = INVALID_HANDLE_VALUE;
  }
  if (New != INVALID_HANDLE_VALUE) {
    CloseHandle(New);
    New = INVALID_HANDLE_VALUE;
  }
  if (Overlay) {
    /* Legacy stream disposition must still work, with no base-file whiteout. */
    Step = 4;
    Del = OpenPosixAds(Path, DELETE, OPEN_EXISTING);
    FILE_DISPOSITION_INFO Legacy = {TRUE};
    if (Del == INVALID_HANDLE_VALUE ||
        !SetFileInformationByHandle(Del, FileDispositionInfo, &Legacy, sizeof Legacy))
      goto End;
    CloseHandle(Del);
    Del = INVALID_HANDLE_VALUE;
    H = OpenPosixAds(Path, GENERIC_READ, OPEN_EXISTING);
    if (H != INVALID_HANDLE_VALUE) {
      CloseHandle(H);
      goto End;
    }
    if (GetLastError() != ERROR_FILE_NOT_FOUND)
      goto End;
  }
  if (AdsHostIntact(Host, Sibling, Directory))
    Step = 0;

End:
  fprintf(Step ? stderr : stdout,
          "POSIX ADS %s %s: %s, disposition=%lu, create=%lu, reopen=%s:%lu, step=%d, path=%ls\n",
          Overlay ? "overlay" : "native", Directory ? "directory" : "file", Result,
          Error, Conflict, Reopened, ReopenError, Step, Host);
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  free(Path); free(Sibling);
  return Step ? 186 : 0;
}



static int TestPosixLinkUnlink(PCWSTR Path, BOOL Directory) {
  DWORD Options = FILE_FLAG_OPEN_REPARSE_POINT |
                  (Directory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  BYTE Before[MAXIMUM_REPARSE_DATA_BUFFER_SIZE], After[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
  DWORD B, A, Attr;
  ULONG Disposition = 3;
  int Step = 1;
  Old = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, Options, NULL);
  Del = CreateFileW(Path, DELETE, OVL_SHARE, NULL, OPEN_EXISTING, Options, NULL);
  if (Old == INVALID_HANDLE_VALUE || Del == INVALID_HANDLE_VALUE ||
      !DeviceIoControl(Old, FSCTL_GET_REPARSE_POINT, NULL, 0, Before, sizeof Before, &B, NULL))
    goto End;
  Step = 2;
  if (!SetFileInformationByHandle(Del, FileDispositionInfoEx, &Disposition, sizeof Disposition))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  Step = 3;
  if (GetFileAttributesW(Path) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND)
    goto End;
  if (Directory) {
    if (!CreateDirectoryW(Path, NULL))
      goto End;
  } else {
    New = OpenPosixProbeFile(Path, GENERIC_WRITE, CREATE_NEW);
    if (!WritePosixProbeByte(New, 'n'))
      goto End;
    CloseHandle(New);
    New = INVALID_HANDLE_VALUE;
  }
  Step = 4;
  Attr = GetFileAttributesW(Path);
  if (Attr == INVALID_FILE_ATTRIBUTES || (Attr & FILE_ATTRIBUTE_REPARSE_POINT) ||
      !DeviceIoControl(Old, FSCTL_GET_REPARSE_POINT, NULL, 0, After, sizeof After, &A, NULL) ||
      A != B || memcmp(Before, After, B))
    goto End;
  CloseHandle(Old);
  Old = INVALID_HANDLE_VALUE;
  if ((Directory ? RemoveDirectoryW(Path) : DeleteFileW(Path)) &&
      GetFileAttributesW(Path) == INVALID_FILE_ATTRIBUTES &&
      GetLastError() == ERROR_FILE_NOT_FOUND)
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX reparse unlink: %ls step=%d last=%lu\n", Path, Step, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  return Step ? 187 : 0;
}



static int TestReadonlyRename(PCWSTR Dir, BOOL Live, BOOL LowerTarget) {
  PWSTR Src = StrCat2(Dir, L"\\source"), Dst = StrCat2(Dir, L"\\target");
  HANDLE Source = INVALID_HANDLE_VALUE, Old = INVALID_HANDLE_VALUE;
  const ULONG Flags = 1u | (Live ? 2u : 0);
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!Src || !Dst)
    goto End;
  Source = OpenPosixProbeFile(Src, GENERIC_READ | GENERIC_WRITE | DELETE, CREATE_NEW);
  if (!WritePosixProbeByte(Source, 'a'))
    goto End;
  if (!LowerTarget) {
    HANDLE H = OpenPosixProbeFile(Dst, GENERIC_WRITE, CREATE_NEW);
    BOOL Written = WritePosixProbeByte(H, 't');
    if (H != INVALID_HANDLE_VALUE)
      CloseHandle(H);
    if (!Written || !SetFileAttributesW(Dst, FILE_ATTRIBUTE_READONLY))
      goto End;
  }
  if (Live) {
    Old = OpenPosixProbeFile(Dst, GENERIC_READ, OPEN_EXISTING);
    if (!ReadPosixProbeByte(Old, 't'))
      goto End;
  }
  Step = 2;
  R = ProbeRenamePathEx(Source, Src, Dst, Flags);
  DWORD Attr = GetFileAttributesW(Dst);
  if ((R != STATUS_ACCESS_DENIED && R != STATUS_CANNOT_DELETE) ||
      !PosixPathIs(Src, 'a') || !PosixPathIs(Dst, 't') ||
      Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_READONLY))
    goto End;

  Step = 3;
  R = ProbeRenamePathEx(Source, Src, Dst, Flags | 0x40 /* IGNORE_READONLY_ATTRIBUTE */);
  Attr = GetFileAttributesW(Dst);
  if (!NT_SUCCESS(R) || !PosixPathIs(Src, 0) || !PosixPathIs(Dst, 'a') ||
      Attr == INVALID_FILE_ATTRIBUTES || (Attr & FILE_ATTRIBUTE_READONLY))
    goto End;

  Step = 4;
  if (Live) {
    BY_HANDLE_FILE_INFORMATION Info;
    if (!ReadPosixProbeByte(Old, 't') || !GetFileInformationByHandle(Old, &Info) ||
        !(Info.dwFileAttributes & FILE_ATTRIBUTE_READONLY))
      goto End;
  }
  Step = 0;

End:
  if (Step) fprintf(stderr, "Read-only replace %ls: step=%d flags=%02lX status=0x%08lX last=%lu\n",
                    Dir, Step, Flags, (ULONG)R, GetLastError());
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(Src); free(Dst);
  return Step ? 188 : 0;
}



static int TestPosixRenameRollback(PCWSTR Src, PCWSTR Dst, PCWSTR BackingDst, PCWSTR Marker,
                                  BOOL LowerSource) {
  HANDLE Source = INVALID_HANDLE_VALUE, OldTarget = INVALID_HANDLE_VALUE;
  HANDLE Blocker = INVALID_HANDLE_VALUE;
  PWSTR MarkerDir = StrDup(Marker);
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  CHAR Original = LowerSource ? 's' : 'u';
  int Step = 1;
  if (!MarkerDir || !wcsrchr(MarkerDir, L'\\'))
    goto End;
  *wcsrchr(MarkerDir, L'\\') = 0;
  if (GetFileAttributesW(MarkerDir) != INVALID_FILE_ATTRIBUTES)
    goto End;

  OldTarget = OpenPosixProbeFile(Dst, GENERIC_READ, OPEN_EXISTING);
  Source = OpenPosixProbeFile(Src, GENERIC_READ | DELETE, OPEN_EXISTING);
  /* WinFsp sees the mounted reader sharing delete. Only the backing
     volume sees this extra handle, which does not share delete. */
  Blocker = CreateFileW(BackingDst, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
  if (Blocker == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Source, Original) ||
      !ReadPosixProbeByte(OldTarget, 't'))
    goto End;

  Step = 2;
  R = ProbePosixReplacePath(Source, Src, Dst);
  if ((R != STATUS_SHARING_VIOLATION && R != STATUS_ACCESS_DENIED && R != STATUS_CANNOT_DELETE) ||
      !PosixPathIs(Src, Original) || !PosixPathIs(Dst, 't') ||
      !ReadPosixProbeByte(Source, Original) || !ReadPosixProbeByte(OldTarget, 't'))
    goto End;
  Step = 3;
  /* The marker parent starts absent. Its creation proves that the request
     reached the overlay publication path, not just WinFsp's share checks. */
  DWORD Attr = GetFileAttributesW(MarkerDir);
  if (Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_DIRECTORY) ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND)
    goto End;

  Step = 4;
  CloseHandle(Blocker);
  Blocker = INVALID_HANDLE_VALUE;
  R = ProbePosixReplacePath(Source, Src, Dst);
  if (NT_SUCCESS(R) && PosixPathIs(Src, 0) && PosixPathIs(Dst, Original) &&
      ReadPosixProbeByte(Source, Original) && ReadPosixProbeByte(OldTarget, 't') &&
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX rename rollback: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Blocker != INVALID_HANDLE_VALUE) CloseHandle(Blocker);
  if (OldTarget != INVALID_HANDLE_VALUE) CloseHandle(OldTarget);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(MarkerDir);
  return Step ? 189 : 0;
}




static DWORD DenyMarkerCreate(HANDLE Dir, PACL *Original, PSECURITY_DESCRIPTOR *Saved) {
  DWORD Error = GetSecurityInfo(Dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                NULL, NULL, Original, NULL, Saved);
  if (Error != ERROR_SUCCESS)
    return Error;
  HANDLE Token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &Token))
    return GetLastError();
  DWORD Size = 0;
  GetTokenInformation(Token, TokenUser, NULL, 0, &Size);
  PTOKEN_USER User = Size ? malloc(Size) : NULL;
  if (!User) {
    CloseHandle(Token);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  BOOL Ok = GetTokenInformation(Token, TokenUser, User, Size, &Size);
  Error = Ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(Token);
  if (Ok) {
    EXPLICIT_ACCESSW Deny = {0};
    Deny.grfAccessPermissions = FILE_ADD_FILE;
    Deny.grfAccessMode = DENY_ACCESS;
    Deny.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    Deny.Trustee.TrusteeType = TRUSTEE_IS_USER;
    Deny.Trustee.ptstrName = User->User.Sid;
    PACL Block = NULL;
    Error = SetEntriesInAclW(1, &Deny, *Original, &Block);
    if (Error == ERROR_SUCCESS)
      Error = SetSecurityInfo(Dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                              NULL, NULL, Block, NULL);
    if (Block)
      LocalFree(Block);
  }
  free(User);
  return Error;
}

static int TestWhiteoutPreflight(PCWSTR Path, PCWSTR Storage, BOOL LowerOnly, BOOL DeniedAcl) {
  PWSTR Marker = StrCat2(Storage, L"\\source");
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, Block = INVALID_HANDLE_VALUE;
  HANDLE AclHandle = INVALID_HANDLE_VALUE;
  PACL Original = NULL;
  PSECURITY_DESCRIPTOR Saved = NULL;
  BOOL ChangedAcl = FALSE;
  CHAR Expected = LowerOnly ? 'l' : 'u';
  ULONG Request = 3, Cancel = 0;
  DWORD Error = 0;
  int Step = 1;
  if (!Marker)
    goto End;
  Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  Del = OpenPosixProbeFile(Path, GENERIC_READ | DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, Expected))
    goto End;

  if (DeniedAcl) {
    AclHandle = CreateFileW(Storage, READ_CONTROL | WRITE_DAC, OVL_SHARE, NULL,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (AclHandle == INVALID_HANDLE_VALUE)
      goto End;
    Error = DenyMarkerCreate(AclHandle, &Original, &Saved);
    if (Error != ERROR_SUCCESS)
      goto End;
    ChangedAcl = TRUE;
  } else {
    Block = OpenPosixProbeFile(Storage, GENERIC_WRITE, CREATE_NEW);
    if (!WritePosixProbeByte(Block, 'b'))
      goto End;
    CloseHandle(Block);
    Block = INVALID_HANDLE_VALUE;
  }
  Step = 2;
  if (SetFileInformationByHandle(Del, FileDispositionInfoEx, &Request, sizeof Request)) {
    /* Do not commit the bad disposition even when running against the old code. */
    SetFileInformationByHandle(Del, FileDispositionInfoEx, &Cancel, sizeof Cancel);
    goto End;
  }
  Error = GetLastError();
  if ((DeniedAcl ? Error != ERROR_ACCESS_DENIED :
         Error != ERROR_ALREADY_EXISTS && Error != ERROR_FILE_EXISTS && Error != ERROR_DIRECTORY) ||
      !ReadPosixProbeByte(Old, Expected))
    goto End;
  if (DeniedAcl) {
    if (PosixPathIs(Path, Expected))
      Step = 0;
    goto End;
  }

  Step = 3;
  /* Some backends reject path lookup through a corrupt marker parent.
     Verify both the open handle above and the name once storage is repaired. */
  if (!PosixPathIs(Storage, 'b') || !DeleteFileW(Storage) ||
      !PosixPathIs(Path, Expected) ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Request, sizeof Request) ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Cancel, sizeof Cancel))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (!PosixPathIs(Marker, 0) || !PosixPathIs(Path, Expected))
    goto End;
  Step = 4;
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Request, sizeof Request))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (PosixPathIs(Path, 0) && ReadPosixProbeByte(Old, Expected) &&
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (ChangedAcl &&
      SetSecurityInfo(AclHandle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                      NULL, NULL, Original, NULL) != ERROR_SUCCESS) {
    fprintf(stderr, "Could not restore test marker directory DACL\n");
    Step = 5;
  }
  if (Saved) LocalFree(Saved);
  if (AclHandle != INVALID_HANDLE_VALUE) CloseHandle(AclHandle);
  if (Step) fprintf(stderr, "POSIX whiteout preflight %ls: step=%d rejection=%lu last=%lu\n",
                    Path, Step, Error, GetLastError());
  if (Block != INVALID_HANDLE_VALUE) CloseHandle(Block);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  free(Marker);
  return Step ? 190 : 0;
}



static BOOL LegacyDeleteRefused(HANDLE H, BOOL Extended) {
  if (Extended) {
    ULONG Flags = 1; /* DELETE, no POSIX and no IGNORE_READONLY */
    if (SetFileInformationByHandle(H, FileDispositionInfoEx, &Flags, sizeof Flags)) {
      Flags = 0;
      SetFileInformationByHandle(H, FileDispositionInfoEx, &Flags, sizeof Flags);
      return FALSE;
    }
  } else {
    FILE_DISPOSITION_INFO Info = {TRUE};
    if (SetFileInformationByHandle(H, FileDispositionInfo, &Info, sizeof Info)) {
      Info.DeleteFile = FALSE;
      SetFileInformationByHandle(H, FileDispositionInfo, &Info, sizeof Info);
      return FALSE;
    }
  }
  return GetLastError() == ERROR_ACCESS_DENIED;
}

static int TestLegacyReadonlyDelete(PCWSTR Path, BOOL LowerOnly) {
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  ULONG Ignore = 0x11; /* DELETE | IGNORE_READONLY_ATTRIBUTE, still non-POSIX */
  CHAR Data = LowerOnly ? 'l' : 'r';
  int Step = 1;
  Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, Data))
    goto End;
  Step = 2;
  if (!LegacyDeleteRefused(Del, FALSE) || !LegacyDeleteRefused(Del, TRUE) ||
      !PosixPathIs(Path, Data) || !(GetFileAttributesW(Path) & FILE_ATTRIBUTE_READONLY))
    goto End;
  Step = 3;
  if (!SetFileInformationByHandle(Del, FileDispositionInfoEx, &Ignore, sizeof Ignore))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;

  Step = 4;
  /* The ignore flag grants permission to delete a read-only name. It
     must not give non-POSIX requests immediate name reuse. */
  New = OpenPosixProbeFile(Path, GENERIC_WRITE, CREATE_NEW);
  if (New != INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, Data))
    goto End;
  CloseHandle(Old);
  Old = INVALID_HANDLE_VALUE;
  Step = 5;
  for (UINT I = 0; I < 20; I++) {
    if (PosixPathIs(Path, 0)) {
      Step = 0;
      break;
    }
    Sleep(50);
  }

End:
  if (Step) fprintf(stderr, "Legacy read-only delete: %ls step=%d last=%lu\n", Path, Step, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  return Step ? 191 : 0;
}



static int TestLatePosixUnlinkFailure(PCWSTR Path, PCWSTR Backing, PCWSTR Storage, BOOL Metadata) {
  PWSTR Marker = StrCat2(Storage, L"\\source");
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE;
  DWORD OriginalAttr = GetFileAttributesW(Backing);
  ULONG Flags = 3; /* DELETE | POSIX_SEMANTICS, do not ignore read-only */
  BOOL StorageBlocked = FALSE, BackingReadOnly = FALSE;
  int Step = 1;
  if (!Marker || OriginalAttr == INVALID_FILE_ATTRIBUTES)
    goto End;
  Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, 'u') ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Flags, sizeof Flags))
    goto End;

  Step = 2;
  DWORD Attr = GetFileAttributesW(Storage);
  if (Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_DIRECTORY) ||
      !PosixPathIs(Marker, 0))
    goto End;

  Step = 3;
  /* Change the real backing after SetDelete has already succeeded. */
  if (Metadata) {
    if (!RemoveDirectoryW(Storage))
      goto End;
    HANDLE H = OpenPosixProbeFile(Storage, GENERIC_WRITE, CREATE_NEW);
    if (H == INVALID_HANDLE_VALUE)
      goto End;
    StorageBlocked = TRUE;
    BOOL Written = WritePosixProbeByte(H, 'b');
    CloseHandle(H);
    if (!Written)
      goto End;
  } else {
    if (!SetFileAttributesW(Backing, OriginalAttr | FILE_ATTRIBUTE_READONLY))
      goto End;
    BackingReadOnly = TRUE;
  }
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;

  Step = 4;
  if (!PosixPathIs(Backing, 'u') || !ReadPosixProbeByte(Old, 'u'))
    goto End;
  if (Metadata) {
    if (!PosixPathIs(Storage, 'b') || !DeleteFileW(Storage))
      goto End;
    StorageBlocked = FALSE;
  } else {
    DWORD AttrAfter = GetFileAttributesW(Backing);
    if (!PosixPathIs(Marker, 0) || AttrAfter == INVALID_FILE_ATTRIBUTES ||
        !(AttrAfter & FILE_ATTRIBUTE_READONLY) || !SetFileAttributesW(Backing, OriginalAttr))
      goto End;
    BackingReadOnly = FALSE;
  }

  Step = 5;
  if (!PosixPathIs(Path, 'u'))
    goto End;
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Flags, sizeof Flags))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (PosixPathIs(Path, 0) && ReadPosixProbeByte(Old, 'u') &&
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (Step) fprintf(stderr, "Late POSIX unlink: %ls metadata=%d step=%d last=%lu\n",
                    Path, Metadata, Step, GetLastError());
  if (Del != INVALID_HANDLE_VALUE) {
    ULONG Cancel = 0;
    SetFileInformationByHandle(Del, FileDispositionInfoEx, &Cancel, sizeof Cancel);
    CloseHandle(Del);
  }
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  if (StorageBlocked) DeleteFileW(Storage);
  if (BackingReadOnly) SetFileAttributesW(Backing, OriginalAttr);
  free(Marker);
  return Step ? 192 : 0;
}



static int TestPosixNoReplace(PCWSTR Src, PCWSTR Existing, PCWSTR Free, PCWSTR Marker, BOOL Lower) {
  HANDLE Source = INVALID_HANDLE_VALUE, Held = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  CHAR Original = Lower ? 's' : 'u';
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  Held = OpenPosixProbeFile(Src, GENERIC_READ, OPEN_EXISTING);
  Source = OpenPosixProbeFile(Src, GENERIC_READ | DELETE, OPEN_EXISTING);
  if (!ReadPosixProbeByte(Held, Original) || !ReadPosixProbeByte(Source, Original) ||
      !PosixPathIs(Existing, 'b') || GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto End;
  Step = 2;
  R = ProbeRenamePathEx(Source, Src, Existing, 2 /* POSIX without replace */);
  if (R != STATUS_OBJECT_NAME_COLLISION || !PosixPathIs(Src, Original) ||
      !PosixPathIs(Existing, 'b') || !ReadPosixProbeByte(Held, Original) ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 3;
  R = ProbeRenamePathEx(Source, Src, Free, 2);
  if (!NT_SUCCESS(R) || !PosixPathIs(Src, 0) || !PosixPathIs(Free, Original) ||
      !PosixPathIs(Existing, 'b') || GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 4;
  New = OpenPosixProbeFile(Free, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
  if (WritePosixProbeByte(New, 'n') && ReadPosixProbeByte(Source, 'n') &&
      ReadPosixProbeByte(Held, Lower ? Original : 'n') && PosixPathIs(Existing, 'b'))
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX no-replace: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (Held != INVALID_HANDLE_VALUE) CloseHandle(Held);
  return Step ? 193 : 0;
}


static int TestPosixRenameAnchor(PCWSTR Src, PCWSTR Dst, PCWSTR BackingSrc,
                                 PCWSTR Moved, PCWSTR BackingDst, PCWSTR WrongDst) {
  HANDLE Source = OpenPosixProbeFile(Src, GENERIC_READ | DELETE, OPEN_EXISTING);
  HANDLE Physical = INVALID_HANDLE_VALUE;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!ReadPosixProbeByte(Source, 'a'))
    goto End;
  Step = 2;
  Physical = OpenPosixProbeFile(BackingSrc, DELETE, OPEN_EXISTING);
  if (Physical == INVALID_HANDLE_VALUE)
    goto End;
  R = ProbeRenamePathEx(Physical, BackingSrc, Moved, 2);
  CloseHandle(Physical);
  if (!NT_SUCCESS(R) || !PosixPathIs(Moved, 'a'))
    goto End;

  Step = 3;
  Physical = OpenPosixProbeFile(BackingSrc, GENERIC_WRITE, CREATE_NEW);
  BOOL Created = WritePosixProbeByte(Physical, 'p');
  if (Physical != INVALID_HANDLE_VALUE) CloseHandle(Physical);
  if (!Created)
    goto End;

  Step = 4;
  R = ProbeRenamePathEx(Source, Src, Dst, 2);
  if (!NT_SUCCESS(R))
    goto End;
  Step = 5;
  if (PosixPathIs(BackingDst, 'a') && PosixPathIs(WrongDst, 0) &&
      PosixPathIs(Moved, 0) && PosixPathIs(BackingSrc, 'p') && ReadPosixProbeByte(Source, 'a'))
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX rename anchor: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  return Step ? 194 : 0;
}

int wmain(int argc, wchar_t **argv) {
  if (argc == 8 && !wcscmp(argv[1], L"--posix-rename-anchor"))
    return TestPosixRenameAnchor(argv[2], argv[3], argv[4], argv[5], argv[6], argv[7]);
  if (argc == 7 && !wcscmp(argv[1], L"--posix-no-replace"))
    return TestPosixNoReplace(argv[3], argv[4], argv[5], argv[6], !wcscmp(argv[2], L"lower"));
  if (argc == 6 && !wcscmp(argv[1], L"--late-posix-unlink"))
    return TestLatePosixUnlinkFailure(argv[3], argv[4], argv[5], !wcscmp(argv[2], L"marker"));
  if (argc == 4 && !wcscmp(argv[1], L"--legacy-readonly-delete"))
    return TestLegacyReadonlyDelete(argv[3], !wcscmp(argv[2], L"lower"));
  if (argc == 6 && !wcscmp(argv[1], L"--whiteout-preflight"))
    return TestWhiteoutPreflight(argv[4], argv[5], !wcscmp(argv[2], L"lower"),
                                  !wcscmp(argv[3], L"acl"));
  if (argc == 7 && !wcscmp(argv[1], L"--posix-rename-rollback"))
    return TestPosixRenameRollback(argv[3], argv[4], argv[5], argv[6],
                                   !wcscmp(argv[2], L"lower"));
  if (argc == 5 && !wcscmp(argv[1], L"--readonly-rename"))
    return TestReadonlyRename(argv[4], !wcscmp(argv[2], L"live"), !wcscmp(argv[3], L"lower"));
  if (argc == 4 && !wcscmp(argv[1], L"--posix-link"))
    return TestPosixLinkUnlink(argv[3], !wcscmp(argv[2], L"dir"));
  if (argc == 5 && !wcscmp(argv[1], L"--posix-ads"))
    return TestPosixAds(argv[4], !wcscmp(argv[3], L"directory"), !wcscmp(argv[2], L"overlay"));
  if ((argc == 4 || argc == 5) && !wcscmp(argv[1], L"--posix-directory"))
    return TestPosixDirectoryUnlink(argv[2], wcstoul(argv[3], NULL, 10), argc == 5);
  if (argc == 4 && !wcscmp(argv[1], L"--require-posix-volume"))
    return RequirePosixVolume(argv[2]) || RequirePosixVolume(argv[3]) ? 184 : 0;
  if (argc == 6 && !wcscmp(argv[1], L"--posix-mounted-rename"))
    return TestPosixMountedRename(argv[4], argv[5], !wcscmp(argv[2], L"lower"),
                                  !wcscmp(argv[3], L"lower"));
  if (argc == 4 && !wcscmp(argv[1], L"--posix-mounted-unlink"))
    return TestPosixMountedUnlink(argv[3], !wcscmp(argv[2], L"lower"));
  if (argc == 4 && !wcscmp(argv[1], L"--posix-boundary"))
    return TestPosixBoundary(argv[3], !wcscmp(argv[2], L"native"));
  if (argc == 5 && !wcscmp(argv[1], L"--directory-cache"))
    return TestMountedDirectoryCache(argv[2], argv[3], wcstoul(argv[4], NULL, 10));
  if (argc == 6 && !wcscmp(argv[1], L"--stream-cache"))
    return TestMountedStreamCache(!wcscmp(argv[2], L"directory"), argv[3], argv[4],
                                  wcstoul(argv[5], NULL, 10));
  if (argc == 3 && !wcscmp(argv[1], L"--ea-overwrite-rollback"))
    return TestEaOverwriteRollback(argv[2]);
  if (argc == 3 && !wcscmp(argv[1], L"--ea-mounted-overwrite"))
    return TestMountedEaOverwrite(argv[2]);
  if (argc == 4 && !wcscmp(argv[1], L"--create-with-ea"))
    return TestEaCreate(argv[3], !wcscmp(argv[2], L"directory"));
  if (argc == 4 && !wcscmp(argv[1], L"--native-ea"))
    return LoadEaFunctions() ? NativeEaProbe(argv[2], argv[3]) : 150;
  if (argc == 4 && !wcscmp(argv[1], L"--match-eas"))
    return LoadEaFunctions() ? MatchBackingEas(argv[2], argv[3]) : 150;
  if (argc == 6 && !wcscmp(argv[1], L"--directory-stream"))
    return DirectoryStreamProbe(argv[2], argv[3], argv[4], argv[5]);
  if (argc == 3 && !wcscmp(argv[1], L"--guid-identity"))
    return TestGuidIdentity(argv[2]);
  if (argc >= 2 && !wcscmp(argv[1], L"--link-control"))
    return LinkControl(argc, argv);
  if (argc != 7 && argc != 5 && argc != 4 && argc != 3)
    return 2;
  g_LowerRoot = NormalizeRootDir(argv[1]);
  g_UpperRoot = NormalizeRootDir(argv[2]);
  if (!g_LowerRoot || !g_UpperRoot ||
      !QueryVolumeFeatures(g_LowerRoot, &g_LowerHasAcls, &g_LowerHasStreams, &g_LowerHasEas) ||
      (g_LowerHasEas && !LoadEaFunctions()))
    return 3;
  if (argc == 5 && !wcscmp(argv[3], L"posix-whiteout")) {
    InitializeCriticalSection(&g_CopyUpCs);
    int Result = TestPosixWhiteout(argv[4], TRUE);
    if (!Result)
      Result = TestPosixWhiteout(argv[4], FALSE);
    DeleteCriticalSection(&g_CopyUpCs);
    return Result;
  }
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
    } else if (!wcscmp(argv[3], L"rename-lookup")) {
      Result = TestRenameLookupError();
    } else if (!wcscmp(argv[3], L"copy-directory-time")) {
      Result = TestCopyDirectoryMetadata();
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
      Result = TestLowerLinkRollback();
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
    } else if (!wcscmp(argv[3], L"delete-staged")) {
      Result = TestStagedDirectoryDelete();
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
