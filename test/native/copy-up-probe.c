/* Test-only barriers and injected backing I/O failures. */
#include <windows.h>
#include <winioctl.h>
#include <aclapi.h>
#include <sddl.h>
#include <wchar.h>
#include <stdlib.h>
#include <winfsp/winfsp.h>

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
static BOOL FailCopySourceTime, FailCopySourceBasic;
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
static unsigned MetadataLegacyCalls;

static void *TestCalloc(SIZE_T Count, SIZE_T Size) {
  if (Count == 1 && Size == FailAllocationOfSize)
    return NULL;
  return calloc(Count, Size);
}

static BOOL WINAPI TestGetFileInformation(HANDLE Handle, LPBY_HANDLE_FILE_INFORMATION Info) {
  MetadataLegacyCalls++;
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
  if (FailCopySourceBasic && Class == FileBasicInfo) {
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
  }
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

static HANDLE DenseReadSource, DenseGrowthWriter;
static unsigned DenseReadCalls;

static BOOL WINAPI TestReadFile(HANDLE File, LPVOID Buffer, DWORD Length,
                               LPDWORD Read, LPOVERLAPPED Overlapped) {
  if (DenseReadSource && File == DenseReadSource) {
    if (++DenseReadCalls == 1 && Length > 3)
      Length = 3; /* Positive short read before the end of an ordinary file. */
    else if (DenseReadCalls == 2) {
      LARGE_INTEGER Zero = {0};
      DWORD Written;
      if (!SetFilePointerEx(DenseGrowthWriter, Zero, NULL, FILE_END) ||
          !WriteFile(DenseGrowthWriter, "+tail", 5, &Written, NULL) || Written != 5) {
        SetLastError(ERROR_WRITE_FAULT);
        return FALSE;
      }
    }
  }
  return ReadFile(File, Buffer, Length, Read, Overlapped);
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

/* Only the probe's diagnostic mount commands can reach this wrapper. */
static BOOL DiagnosticPurge, DiagnosticTraceDelete, DiagnosticTraceMap;
static NTSTATUS (*OriginalMapRead)(FSP_FILE_SYSTEM *, PVOID, PVOID, UINT64, ULONG, PULONG);
static NTSTATUS (*OriginalMapWrite)(FSP_FILE_SYSTEM *, PVOID, PVOID, UINT64, ULONG, BOOLEAN, BOOLEAN,
                                   PULONG, FSP_FSCTL_FILE_INFO *);
static NTSTATUS TraceMapRead(FSP_FILE_SYSTEM *, PVOID, PVOID, UINT64, ULONG, PULONG);
static NTSTATUS TraceMapWrite(FSP_FILE_SYSTEM *, PVOID, PVOID, UINT64, ULONG, BOOLEAN, BOOLEAN,
                              PULONG, FSP_FSCTL_FILE_INFO *);
static FSP_FILE_SYSTEM_INTERFACE TraceInterface;
static NTSTATUS (*OriginalSetDelete)(FSP_FILE_SYSTEM *, PVOID, PCWSTR, BOOLEAN);

static NTSTATUS TraceSetDelete(FSP_FILE_SYSTEM *Fs, PVOID Context, PCWSTR Name, BOOLEAN Delete) {
  NTSTATUS R = OriginalSetDelete(Fs, Context, Name, Delete);
  fprintf(stderr, "POSIX SetDelete trace: delete=%d status=%08lX file=%ls\n", Delete, (ULONG)R, Name);
  fflush(stderr);
  return R;
}

static NTSTATUS TestCreateDiagnosticFilesystem(PWSTR Device,
    const FSP_FSCTL_VOLUME_PARAMS *Params, const FSP_FILE_SYSTEM_INTERFACE *Interface,
    FSP_FILE_SYSTEM **Out) {
  FSP_FSCTL_VOLUME_PARAMS Diagnostic = *Params;
  if (DiagnosticPurge)
    Diagnostic.FlushAndPurgeOnCleanup = 1;
  if (DiagnosticTraceMap) {
    TraceInterface = *Interface;
    OriginalMapRead = TraceInterface.Read;
    OriginalMapWrite = TraceInterface.Write;
    TraceInterface.Read = TraceMapRead;
    TraceInterface.Write = TraceMapWrite;
    Interface = &TraceInterface;
  }
  if (DiagnosticTraceDelete) {
    TraceInterface = *Interface;
    OriginalSetDelete = TraceInterface.SetDelete;
    TraceInterface.SetDelete = TraceSetDelete;
    Interface = &TraceInterface;
  }
  return FspFileSystemCreate(Device, &Diagnostic, Interface, Out);
}

#define FspFileSystemCreate TestCreateDiagnosticFilesystem
#define DeviceIoControl TestDeviceIoControl
#define wmain OverlayProductionMain
#define ReadFile TestReadFile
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
#include "../../src/ovlfs.c"
#undef FspFileSystemCreate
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
#undef ReadFile
#undef WriteFile
#undef wmain

/* Test families share these callbacks and the same probe executable. */
#include "rename-retry-probe.h"

#include "namespace-fault-probe.h"

#include "file-mutation-probe.h"

#include "link-staging-probe.h"

#include "backing-metadata-probe.h"
#include "handle-metadata-probe.h"
#include "whiteout-path-probe.h"

#include "cache-probe.h"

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

#include "legacy-rename-probe.h"

#include "security-probe.h"

#include "directory-metadata-probe.h"

#include "sparse-probe.h"
#include "dense-read-probe.h"
#include "large-offset-probe.h"
#include "purge-mapping-probe.h"
#include "map-paging-probe.h"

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

#include "layer-transition-probe.h"

#include "shutdown-probe.h"
#include "packaged-write-probe.h"
#include "notification-probe.h"
#include "range-lock-probe.h"
#include "delete-on-close-probe.h"
#include "retained-directory-probe.h"

int wmain(int argc, wchar_t **argv) {
  if (argc == 2 && !wcscmp(argv[1], L"--whiteout-path-layout"))
    return TestWhiteoutPathLayout();
  if (argc == 7 && !wcscmp(argv[1], L"--probe-writable-map"))
    return ProbeWritableMapping(argv[2], !wcscmp(argv[3], L"-") ? NULL : argv[3],
                                argv[4], argv[5], !wcscmp(argv[6], L"strict"),
                                !wcscmp(argv[6], L"prime"), !wcscmp(argv[6], L"write-first"));
  if (argc == 4 && !wcscmp(argv[1], L"--check-writable-map"))
    return CheckWritableProbeAfterRemount(argv[2], argv[3]);
  if (argc == 7 && !wcscmp(argv[1], L"--publish-with-live-map"))
    return TestPublishWithLiveMap(argv[2], !wcscmp(argv[3], L"-") ? NULL : argv[3], argv[4], argv[5],
                                  !wcscmp(argv[6], L"already-copied"));
  if (argc > 2 && !wcscmp(argv[1], L"--mount-trace-map")) {
    DiagnosticTraceMap = TRUE;
    return OverlayProductionMain(argc - 1, argv + 1);
  }
  if (argc == 3 && !wcscmp(argv[1], L"--seed-map-paging"))
    return SeedMapPaging(argv[2]);
  if (argc == 3 && !wcscmp(argv[1], L"--check-map-paging"))
    return VerifyMapPaging(argv[2]);
  if (argc == 7 && !wcscmp(argv[1], L"--map-paging"))
    return ProbeMapPaging(argv[2], !wcscmp(argv[3], L"-") ? NULL : argv[3],
                          argv[4], argv[5], !wcscmp(argv[6], L"strict"),
                          !wcscmp(argv[6], L"prime"));
  if (argc == 5 && !wcscmp(argv[1], L"--retained-directory-rename"))
    return TestRetainedDirectoryRename(argv[2], argv[3], !wcscmp(argv[4], L"parent"));
  if (argc == 3 && !wcscmp(argv[1], L"--check-close-deleted"))
    return TestDeleteOnCloseMissing(argv[2]);
  if (argc == 5 && !wcscmp(argv[1], L"--hold-delete-on-close"))
    return TestHoldDeleteOnClose(argv[2], argv[3], !wcscmp(argv[4], L"existing"));
  if (argc == 4 && !wcscmp(argv[1], L"--claim-delete-on-close-marker"))
    return TestClaimDeleteOnCloseMarker(argv[2], !wcscmp(argv[3], L"busy"));
  if (argc == 6 && !wcscmp(argv[1], L"--hold-file-range"))
    return TestHoldFileRange(argv[2], argv[3], argv[4], !wcscmp(argv[5], L"exclusive"));
  if (argc == 4 && !wcscmp(argv[1], L"--wait-file-range"))
    return TestWaitForRangeAfterExit(argv[2], argv[3]);
  if (argc == 4 && !wcscmp(argv[1], L"--write-shared-range"))
    return TestWriteAgainstSharedRange(argv[2], !wcscmp(argv[3], L"held"));
  if (argc == 6 && !wcscmp(argv[1], L"--locked-config-save"))
    return TestLockedSave(argv[2], argv[3], !wcscmp(argv[4], L"-") ? NULL : argv[4], argv[5]);
  if (argc == 4 && !wcscmp(argv[1], L"--directory-notifications"))
    return TestDirectoryNotifications(argv[2], argv[3]);
  if (argc == 8 && !wcscmp(argv[1], L"--first-writer"))
    return TestFirstWriter(argv[2], argv[3], argv[4], argv[5], argv[6], !wcscmp(argv[7], L"last"));
  if (argc == 3 && !wcscmp(argv[1], L"--bounded-write"))
    return TestBoundedWrite(argv[2]);
  if (argc == 3 && !wcscmp(argv[1], L"--bounded-copy-up"))
    return TestBoundedCopyUp(argv[2]);
  if (argc == 4 && !wcscmp(argv[1], L"--retry-small-save"))
    return TestRetrySmallSave(argv[2], argv[3]);
  if (argc > 2 && (!wcscmp(argv[1], L"--mount-purge-diagnostic") ||
                   !wcscmp(argv[1], L"--mount-trace-delete"))) {
    DiagnosticPurge = !wcscmp(argv[1], L"--mount-purge-diagnostic");
    DiagnosticTraceDelete = !DiagnosticPurge;
    return OverlayProductionMain(argc - 1, argv + 1);
  }
  if (argc == 2 && !wcscmp(argv[1], L"--console-close-handler"))
    return TestCloseHandlerWait();
  if (argc == 8) {
    DWORD Flags = !wcscmp(argv[1], L"--graceful-shutdown") ? CREATE_NEW_PROCESS_GROUP :
                  !wcscmp(argv[1], L"--headless-mount") ? CREATE_NO_WINDOW :
                  !wcscmp(argv[1], L"--detached-mount") ? DETACHED_PROCESS : 0;
    if (Flags)
      return TestMountChild(argv[2], argv[3], argv[4], argv[5], (CHAR)argv[6][0], (CHAR)argv[7][0], Flags);
  }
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
  if (argc == 3 && !wcscmp(argv[1], L"--dwarfs-large-seed"))
    return SeedDwarfsLargeFile(argv[2]);
  if (argc == 3 && !wcscmp(argv[1], L"--dwarfs-large-read"))
    return CheckDwarfsLargeView(argv[2], 'H', NULL) ? 0 : 1;
  if (argc == 6 && !wcscmp(argv[1], L"--held-mapping-control"))
    return TestPurgeHeldMapping(argv[2], argv[3], argv[4], argv[5], FALSE);
  if (argc == 6 && !wcscmp(argv[1], L"--prime-copy-up-before-map"))
    return TestPrimeCopyUpBeforeMapping(argv[2], argv[3], argv[4], argv[5]);
  if (argc == 5 && !wcscmp(argv[1], L"--held-mapping-single-file"))
    return TestPurgeHeldMapping(argv[2], NULL, argv[3], argv[4], FALSE);
  if (argc == 5 && !wcscmp(argv[1], L"--mapped-unlink-control"))
    return TestPurgeMappedUnlink(argv[2], argv[3], !wcscmp(argv[4], L"dirty"));
  if (argc == 3 && !wcscmp(argv[1], L"--native-large-map-control"))
    return TestNativeLargeMappedControl(argv[2]);
  if ((argc == 5 || argc == 6) && !wcscmp(argv[1], L"--ntfs-copy-up-map-control"))
    return TestNtfsCopyUpMappedControl(argv[2], argv[3], argv[4], argc == 6);
  if (argc == 6 && !wcscmp(argv[1], L"--dwarfs-large-write"))
    return TestDwarfsLargeWrite(argv[2], argv[3], argv[4],
                               !!wcscmp(argv[5], L"remount"),
                               !wcscmp(argv[5], L"write") || !wcscmp(argv[5], L"purge"),
                               !wcscmp(argv[5], L"purge"));
  if (argc == 6 && !wcscmp(argv[1], L"--large-sparse-offset"))
    return TestLargeSparseOffset(argv[2], argv[3], argv[4],
                                 !wcscmp(argv[5], L"write") || !wcscmp(argv[5], L"ads-write"),
                                 !wcsncmp(argv[5], L"ads-", 4));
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
  if (argc == 4 && !wcscmp(argv[1], L"--check-stage-directory")) {
    g_UpperRoot = NormalizeRootDir(argv[2]);
    if (!g_UpperRoot)
      return 1;
    PWSTR Dir = NULL;
    NTSTATUS Status = EnsureStageDirectory(&Dir);
    BOOL Valid = !wcscmp(argv[3], L"valid");
    BOOL Pass = Valid ? Status == STATUS_SUCCESS && Dir != NULL :
                       Status == STATUS_INVALID_PARAMETER && Dir == NULL;
    if (!Pass)
      fwprintf(stderr, L"Unexpected stage directory status: 0x%08lX\n", (ULONG)Status);
    free(Dir);
    free(g_UpperRoot);
    return !Pass;
  }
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
  if (argc == 6 && !wcscmp(argv[1], L"--upper-parent-batch")) {
    g_LowerRoot = NormalizeRootDir(argv[2]);
    g_UpperRoot = NormalizeRootDir(argv[3]);
    PCWSTR Name = argv[4];
    PCWSTR First = *Name ? wcschr(Name + 1, L'\\') : NULL;
    int Result = 1;
    if (g_LowerRoot && g_UpperRoot && First && LoadEaFunctions() && g_QueryNamedAttributes) {
      BOOL ExpectedFast = !wcscmp(argv[5], L"fast");
      BOOL Fast = TryUpperParentChain(Name, First);
      SIZE_T DefaultChecked = 0, EnabledChecked = 0;
      UINT32 DefaultIndex = 0, EnabledIndex = 0;
      NTSTATUS DefaultStatus = CheckLinkParents(Name, &DefaultIndex, &DefaultChecked);
      g_BatchUpperParents = TRUE;
      NTSTATUS EnabledStatus = CheckLinkParents(Name, &EnabledIndex, &EnabledChecked);
      if (Fast == ExpectedFast && DefaultStatus == EnabledStatus &&
          DefaultIndex == EnabledIndex && DefaultChecked == EnabledChecked &&
          (!Fast || (EnabledStatus == STATUS_SUCCESS && !EnabledChecked)))
        Result = 0;
      else
        fwprintf(stderr, L"Upper batch %ls: fast=%d expected=%d status=%08lX/%08lX checked=%zu/%zu\n",
                 Name, Fast, ExpectedFast, (ULONG)DefaultStatus, (ULONG)EnabledStatus, DefaultChecked, EnabledChecked);
    }
    free(g_LowerRoot);
    free(g_UpperRoot);
    return Result;
  }
  if (argc == 6 && !wcscmp(argv[1], L"--parent-batch")) {
    g_LowerRoot = NormalizeRootDir(argv[2]);
    g_UpperRoot = NormalizeRootDir(argv[3]);
    PWSTR Name = StrDup(argv[4]);
    int Result = 1;
    if (g_LowerRoot && g_UpperRoot && Name && LoadEaFunctions() && g_QueryNamedAttributes) {
      SIZE_T Checked = 0, UpperChecked;
      PWSTR First = wcschr(Name + 1, L'\\');
      BOOL Mixed = !wcscmp(argv[5], L"mixed");
      if (First && TryLowerParentPrefix(Name, First - Name, &Checked, &UpperChecked) &&
          Checked == (SIZE_T)(wcsrchr(Name, L'\\') - Name) &&
          (!!UpperChecked == Mixed))
        Result = 0;
    }
    free(Name);
    free(g_LowerRoot);
    free(g_UpperRoot);
    return Result;
  }
  if (argc == 3 && !wcscmp(argv[1], L"--lazy-retained-reader"))
    return TestLazyRetainedReader(argv[2]);
  if (argc == 3 && !wcscmp(argv[1], L"--mounted-lazy-writers"))
    return TestMountedLazyWriters(argv[2]);
  if (argc == 3 && !wcscmp(argv[1], L"--measure-native-overwrite"))
    return LoadEaFunctions() ? MeasureNativeOverwrite(argv[2]) : 150;
  if (argc == 4 && !wcscmp(argv[1], L"--handle-metadata"))
    return TestHandleMetadata(argv[2], !wcscmp(argv[3], L"long"));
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
  RealMetadataQuery = g_QueryInfo;
  g_QueryInfo = ProbeMetadataQuery;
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
    } else if (!wcscmp(argv[3], L"overwrite-staged")) {
      InitializeCriticalSection(&g_CopyUpCs);
      BOOLEAN UpperHasAcls;
      Result = QueryVolumeFeatures(g_UpperRoot, &UpperHasAcls, &g_UpperHasStreams, &g_UpperHasEas) ?
          TestStagedOverwrite() : 3;
      DeleteCriticalSection(&g_CopyUpCs);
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
    } else if (!wcscmp(argv[3], L"copy-short-read-grow")) {
      Result = TestDenseReadProgress(FALSE) || TestDenseReadProgress(TRUE);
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
