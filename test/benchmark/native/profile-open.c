/* Diagnostic build only. The production binary has no timers or hooks. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <winfsp/winfsp.h>

#define PROFILE_BUCKETS(X) \
  X(UpperOpen, "CreateFile.upper") \
  X(LowerOpen, "CreateFile.lower") \
  X(OtherOpen, "CreateFile.other") \
  X(CopySource, "Copy.source_open") \
  X(CopyDescriptorQuery, "Copy.descriptor_query") \
  X(CopySecurity, "Copy.security_open") \
  X(CopyStageDirectoryCreate, "Copy.stage_dir_create") \
  X(CopyStageDirectoryAttributes, "Copy.stage_dir_attributes") \
  X(CopyStage, "Copy.stage_create") \
  X(CopyReadFull, "Copy.read_full") \
  X(CopyReadShort, "Copy.read_short") \
  X(CopyReadEof, "Copy.read_eof") \
  X(CopyReadFailed, "Copy.read_failed") \
  X(CopyWrite, "Copy.write_data") \
  X(DocumentCopy, "Copy.document_data") \
  X(DocumentWriteOpen, "Open.document_write") \
  X(DocumentReadWriteOpen, "Open.document_read_write") \
  X(DocumentLazyOpen, "Open.document_lazy") \
  X(CopyMetadata, "Copy.set_basic_info") \
  X(CopyPublish, "Copy.publish_rename") \
  X(Whiteout, "Attributes.whiteout") \
  X(UpperAttrs, "Attributes.upper") \
  X(LowerAttrs, "Attributes.lower") \
  X(OtherAttrs, "Attributes.other") \
  X(OpenLowerParentAttrs, "Open.lower_parent_attrs") \
  X(OpenLowerLeafAttrs, "Open.lower_leaf_attrs") \
  X(SecurityLowerParentAttrs, "SecurityByName.lower_parent_attrs") \
  X(SecurityLowerLeafAttrs, "SecurityByName.lower_leaf_attrs") \
  X(OpenLowerHandle, "Open.lower_handle") \
  X(SecurityLowerHandle, "SecurityByName.lower_handle") \
  X(OpenLowerRootHandle, "Open.lower_root_handle") \
  X(SecurityLowerRootHandle, "SecurityByName.lower_root_handle") \
  X(OpenNativeParent, "Open.native_parent_query") \
  X(SecurityNativeParent, "SecurityByName.native_parent_query") \
  X(SuccessfulNativeParent, "ParentBatch.native_success") \
  X(SecurityLowerReadControl, "SecurityByName.lower_open_read_control") \
  X(SecurityUpperRootHandle, "SecurityByName.upper_root_open") \
  X(SecurityByNameDescriptor, "SecurityByName.descriptor_query") \
  X(HandleInfo, "Handle.basic_info") \
  X(Allocation, "Handle.allocation_info") \
  X(NormalizedName, "Handle.normalized_name") \
  X(Security, "Handle.security") \
  X(Close, "Handle.close") \
  X(CallbackOpen, "Callback.open_inclusive") \
  X(CallbackSecurity, "Callback.security_by_name_inclusive") \
  X(CallbackCreate, "Callback.create_inclusive") \
  X(CallbackOverwrite, "Callback.overwrite_inclusive") \
  X(CallbackWrite, "Callback.write_inclusive") \
  X(CallbackFlush, "Callback.flush_inclusive") \
  X(CallbackCleanup, "Callback.cleanup_inclusive") \
  X(CallbackClose, "Callback.close_inclusive") \
  X(CallbackVolume, "Callback.volume_inclusive") \
  X(CallbackSetSize, "Callback.set_size_inclusive") \
  X(CallbackSetBasic, "Callback.set_basic_inclusive") \
  X(CallbackRead, "Callback.read_inclusive") \
  X(IoCreateEvent, "Io.create_event") \
  X(IoCloseEvent, "Io.close_event") \
  X(IoAwait, "Io.await_completion") \
  X(IoWriteAll, "Io.write_all_info") \
  X(IoWriteAllNonzero, "Io.write_all_info_nonzero_status") \
  X(IoWriteOtherNative, "Io.write_other_native_info") \
  X(IoWriteLegacy, "Io.write_legacy_info") \
  X(IoWriteExtended, "Io.write_extended_info") \
  X(CallbackDirectory, "Callback.directory_inclusive") \
  X(OpenAllocate, "Open.malloc") \
  X(EnumAllocate, "Enum.malloc") \
  X(EnumTable, "Enum.calloc") \
  X(EnumBacking, "Enum.backing_query") \
  X(EnumPhaseBacking, "DirectoryPhase.backing") \
  X(EnumPhaseFill, "DirectoryPhase.fill") \
  X(EnumPhaseFinalize, "DirectoryPhase.finalize") \
  X(EnumPhaseEmit, "DirectoryPhase.emit") \
  X(EnumPhaseSnapshot, "DirectoryPhase.snapshot") \
  X(EnumPhaseDedup, "DirectoryPhase.dedup") \
  X(EnumPhaseConvert, "DirectoryPhase.convert") \
  X(EnumPhasePack, "DirectoryPhase.pack") \
  X(EnumPhaseGrowth, "DirectoryPhase.growth")

#define ENUM(Id, Name) Id,
typedef enum { PROFILE_BUCKETS(ENUM) BucketCount } BUCKET_ID;
#undef ENUM
#define LABEL(Id, Name) Name,
static const char *BucketNames[] = { PROFILE_BUCKETS(LABEL) };
#undef LABEL

typedef struct {
  volatile LONG64 Calls;
  volatile LONG64 Ticks;
} BUCKET;

static BUCKET Profile[BucketCount];
static volatile LONG64 CopyWrittenBytes, DocumentCopyBytes;
static PCWSTR DocumentTarget;
static __declspec(thread) BOOL DocumentCopyContext;
static volatile LONG Enabled;
static __declspec(thread) BOOL InOpen, InDirectory;
#ifdef OVL_PROFILE_DIRECTORY_PHASES
static __declspec(thread) LONGLONG PhaseFillCalls, PhaseFillTicks;
static __declspec(thread) BOOL PhaseFinalized;
#endif
static __declspec(thread) PCWSTR CallbackName;
static __declspec(thread) BOOL InSecurityByName;
#ifdef OVL_PROFILE_SMALL_IO
static __declspec(thread) int InSmallIo; /* 1: Read, 2: Write */
static __declspec(thread) HANDLE SmallIoEvent;
#endif
#ifdef OVL_PROFILE_DIRECTORY_DETAIL
static __declspec(thread) LONGLONG DetailCalls[EnumPhaseGrowth - EnumPhaseDedup + 1], DetailTicks[EnumPhaseGrowth - EnumPhaseDedup + 1];
#endif
static HANDLE Command, Ack;
static PCWSTR ReportPath, NameReportPath;

#define MAX_NAMED_ROWS 256
typedef struct {
  WCHAR Path[512];
  BUCKET_ID Id;
  ULONG Status;
  const char *Api;
  LONGLONG Calls, Ticks;
} NAMED_ROW;

static NAMED_ROW NamedRows[MAX_NAMED_ROWS];
static SRWLOCK NamedLock = SRWLOCK_INIT;
static unsigned NamedCount;
static BOOL NamedOverflow;

static LONGLONG Now(void) {
  LARGE_INTEGER T;
  QueryPerformanceCounter(&T);
  return T.QuadPart;
}

static LONGLONG Begin(void) {
  return InterlockedCompareExchange(&Enabled, 0, 0) ? Now() : 0;
}

static void Record(BUCKET_ID Id, LONGLONG Start) {
  if (Start) {
    LONGLONG Delta = Now() - Start;
    InterlockedIncrement64(&Profile[Id].Calls);
    InterlockedAdd64(&Profile[Id].Ticks, Delta);
  }
}

/* With NamedLock held. Empty API denotes the outer callback, with NTSTATUS.
   Named Win32 API calls use their Win32 error; NtQueryInformationFile uses NTSTATUS. */
static void AppendNamed(BUCKET_ID Id, PCWSTR Path, const char *Api, ULONG Status, LONGLONG Delta) {
  if (Path && !*Path)
    Path = L"\\";
  SIZE_T Length = Path ? wcslen(Path) : 0;
  if (!Length || Length >= ARRAYSIZE(NamedRows[0].Path)) {
    NamedOverflow = TRUE;
    return;
  }
  unsigned I;
  for (I = 0; I < NamedCount; ++I) {
    NAMED_ROW *Row = &NamedRows[I];
    if (Row->Id == Id && Row->Status == Status && !strcmp(Row->Api, Api) &&
        CompareStringOrdinal(Row->Path, -1, Path, -1, TRUE) == CSTR_EQUAL)
      break;
  }
  if (I == MAX_NAMED_ROWS) {
    NamedOverflow = TRUE;
    return;
  }
  NAMED_ROW *Row = &NamedRows[I];
  if (I == NamedCount) {
    ++NamedCount;
    Row->Id = Id;
    Row->Status = Status;
    Row->Api = Api;
    memcpy(Row->Path, Path, (Length + 1) * sizeof(WCHAR));
  }
  ++Row->Calls;
  Row->Ticks += Delta;
}

static void RecordName(BUCKET_ID Id, LONGLONG Start, PCWSTR Path, NTSTATUS Status) {
  if (!Start)
    return;
  LONGLONG Delta = Now() - Start;
  if (!NameReportPath) {
    InterlockedIncrement64(&Profile[Id].Calls);
    InterlockedAdd64(&Profile[Id].Ticks, Delta);
    return;
  }

  /* Measure before the lock; ignore callbacks not finished by capture end. */
  AcquireSRWLockExclusive(&NamedLock);
  if (Enabled) {
    InterlockedIncrement64(&Profile[Id].Calls);
    InterlockedAdd64(&Profile[Id].Ticks, Delta);
    AppendNamed(Id, Path, "", (ULONG)Status, Delta);
  }
  ReleaseSRWLockExclusive(&NamedLock);
}

static void RecordNamedApi(const char *Api, ULONG Status, LONGLONG Delta) {
  if (!NameReportPath || !CallbackName)
    return;
  AcquireSRWLockExclusive(&NamedLock);
  if (Enabled)
    AppendNamed(InSecurityByName ? CallbackSecurity : CallbackOpen, CallbackName, Api, Status, Delta);
  ReleaseSRWLockExclusive(&NamedLock);
}

static HANDLE WINAPI ProfileCreateFile(PCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES,
                                       DWORD, DWORD, HANDLE);
static DWORD WINAPI ProfileAttributes(PCWSTR);
static BOOL WINAPI ProfileCreateDirectory(PCWSTR, LPSECURITY_ATTRIBUTES);
static BOOL WINAPI ProfileHandleInfo(HANDLE, LPBY_HANDLE_FILE_INFORMATION);
static BOOL WINAPI ProfileAllocation(HANDLE, FILE_INFO_BY_HANDLE_CLASS, LPVOID, DWORD);
static DWORD WINAPI ProfileNormalizedName(HANDLE, LPWSTR, DWORD, DWORD);
static BOOL WINAPI ProfileSecurity(HANDLE, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR, DWORD, LPDWORD);
static BOOL WINAPI ProfileClose(HANDLE);
static BOOL WINAPI ProfileReadFile(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL WINAPI ProfileWriteFile(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL WINAPI ProfileSetFileInfo(HANDLE, FILE_INFO_BY_HANDLE_CLASS, LPVOID, DWORD);
static void *ProfileMalloc(size_t);
static void *ProfileCalloc(size_t, size_t);
static NTSTATUS ProfileFsCreate(PWSTR, const FSP_FSCTL_VOLUME_PARAMS *,
                                const FSP_FILE_SYSTEM_INTERFACE *, FSP_FILE_SYSTEM **);

#ifdef OVL_PROFILE_SMALL_IO
static HANDLE WINAPI ProfileIoCreateEvent(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);
static BOOL WINAPI ProfileIoAwait(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
#define CreateEventW ProfileIoCreateEvent
#define GetOverlappedResult ProfileIoAwait
#endif
#ifdef OVL_PROFILE_DIRECTORY_PHASES
static BOOLEAN ProfileDirFill(PVOID *, FSP_FSCTL_DIR_INFO *, PNTSTATUS);
static VOID ProfileDirFinalize(PVOID *);
static VOID ProfileDirEmit(PVOID *, PCWSTR, PVOID, ULONG, PULONG);
#define FspFileSystemFillDirectoryBuffer ProfileDirFill
#define FspFileSystemReleaseDirectoryBuffer ProfileDirFinalize
#define FspFileSystemReadDirectoryBuffer ProfileDirEmit
#endif
#ifdef OVL_PROFILE_DIRECTORY_DETAIL
static LONGLONG DirectoryDetailBegin(void) {
  return InDirectory ? Now() : 0;
}

static void DirectoryDetailEnd(BUCKET_ID Id, LONGLONG Start) {
  if (Start) {
    DetailTicks[Id - EnumPhaseDedup] += Now() - Start;
    ++DetailCalls[Id - EnumPhaseDedup];
  }
}
#endif
#define malloc ProfileMalloc
#define calloc ProfileCalloc
#define wmain OverlayMain
#define CreateFileW ProfileCreateFile
#define GetFileAttributesW ProfileAttributes
#define CreateDirectoryW ProfileCreateDirectory
#define GetFileInformationByHandle ProfileHandleInfo
#define GetFileInformationByHandleEx ProfileAllocation
#define GetFinalPathNameByHandleW ProfileNormalizedName
#define GetKernelObjectSecurity ProfileSecurity
#define CloseHandle ProfileClose
#define ReadFile ProfileReadFile
#define WriteFile ProfileWriteFile
#define SetFileInformationByHandle ProfileSetFileInfo
#define FspFileSystemCreate ProfileFsCreate
#include "ovlfs.c"
#ifdef OVL_PROFILE_DIRECTORY_PHASES
#undef FspFileSystemReadDirectoryBuffer
#undef FspFileSystemReleaseDirectoryBuffer
#undef FspFileSystemFillDirectoryBuffer
#endif
#ifdef OVL_PROFILE_SMALL_IO
#undef GetOverlappedResult
#undef CreateEventW
#endif
#undef FspFileSystemCreate
#undef SetFileInformationByHandle
#undef WriteFile
#undef ReadFile
#undef CloseHandle
#undef GetKernelObjectSecurity
#undef GetFinalPathNameByHandleW
#undef GetFileInformationByHandleEx
#undef GetFileInformationByHandle
#undef CreateDirectoryW
#undef GetFileAttributesW
#undef CreateFileW
#undef wmain
#undef calloc
#undef malloc

static BOOL UnderRoot(PCWSTR Path, PCWSTR Root) {
  if (!Root)
    return FALSE;
  SIZE_T Len = wcslen(Root);
  return _wcsnicmp(Path, Root, Len) == 0 &&
         (Root[Len - 1] == L'\\' || Path[Len] == L'\\' || !Path[Len]);
}

/* These detail rows are a breakdown of the original total, not additional
   time. Compare against the callback name to distinguish ancestors from leaf
   operations without relying on particular benchmark filenames. */
static const char *NamedAttributeApi(PCWSTR Path) {
  BOOL Upper = UnderRoot(Path, g_UpperRoot);
  if (Upper && wcsstr(Path, L"\\" WHITEOUT_DIR L"\\"))
    return "whiteout attributes";
  if (!Upper && !UnderRoot(Path, g_LowerRoot))
    return "other attributes";
  PCWSTR Relative = Path + wcslen(Upper ? g_UpperRoot : g_LowerRoot);
  PCWSTR Name = CallbackName;
  if (*Relative == L'\\') ++Relative;
  if (*Name == L'\\') ++Name;
  SIZE_T Length = wcslen(Relative);
  if (!_wcsicmp(Relative, Name))
    return Upper ? "upper leaf attributes" : "lower leaf attributes";
  if (Length < wcslen(Name) && Name[Length] == L'\\' && !_wcsnicmp(Relative, Name, Length))
    return Upper ? "upper ancestor attributes" : "lower ancestor attributes";
  return Upper ? "other upper attributes" : "other lower attributes";
}

static void RecordCallbackLower(PCWSTR Path, LONGLONG Delta, BOOL Attribute) {
  if (!CallbackName || !UnderRoot(Path, g_LowerRoot))
    return;
  PCWSTR Relative = Path + wcslen(g_LowerRoot);
  PCWSTR Name = CallbackName;
  if (*Name == L'\\') Name++;
  if (*Relative == L'\\') Relative++;

  BUCKET_ID Id;
  if (!Attribute) {
    Id = InSecurityByName ? SecurityLowerHandle : OpenLowerHandle;
    if (!_wcsicmp(Path, g_LowerRoot)) {
      BUCKET_ID RootId = InSecurityByName ? SecurityLowerRootHandle : OpenLowerRootHandle;
      InterlockedIncrement64(&Profile[RootId].Calls);
      InterlockedAdd64(&Profile[RootId].Ticks, Delta);
    }
  } else if (_wcsicmp(Relative, Name) == 0) {
    Id = InSecurityByName ? SecurityLowerLeafAttrs : OpenLowerLeafAttrs;
  } else {
    SIZE_T Length = wcslen(Relative);
    if (Length >= wcslen(Name) || Name[Length] != L'\\' ||
        _wcsnicmp(Relative, Name, Length) != 0)
      return;
    Id = InSecurityByName ? SecurityLowerParentAttrs : OpenLowerParentAttrs;
  }
  InterlockedIncrement64(&Profile[Id].Calls);
  InterlockedAdd64(&Profile[Id].Ticks, Delta);
}

/* Classification and counter updates happen outside the timed API. Preserve
   GetLastError because caller code maps errors to NTSTATUS. */
#define TIMED_BEGIN LONGLONG Start = Begin()
#define TIMED_END_DETAIL(Id, Detail) do {                         \
    if (Start) {                                  \
      DWORD Error = GetLastError();               \
      LONGLONG Delta = Now() - Start;              \
      BUCKET_ID Which = (Id);                      \
      InterlockedIncrement64(&Profile[Which].Calls); \
      InterlockedAdd64(&Profile[Which].Ticks, Delta); \
      Detail;                                     \
      SetLastError(Error);                        \
    }                                             \
  } while (0)
#define TIMED_END(Id) TIMED_END_DETAIL(Id, (void)0)

static HANDLE WINAPI ProfileCreateFile(PCWSTR Path, DWORD Access, DWORD Share,
    LPSECURITY_ATTRIBUTES Security, DWORD Disposition, DWORD Flags, HANDLE Template) {
  TIMED_BEGIN;
  HANDLE H = CreateFileW(Path, Access, Share, Security, Disposition, Flags, Template);
  TIMED_END_DETAIL(InOpen && Access == READ_CONTROL && Disposition == OPEN_EXISTING ? CopySecurity :
            InOpen && (Flags & FILE_FLAG_SEQUENTIAL_SCAN) && UnderRoot(Path, g_LowerRoot) ? CopySource :
            InOpen && Disposition == CREATE_NEW && UnderRoot(Path, g_UpperRoot) ? CopyStage :
            UnderRoot(Path, g_UpperRoot) ? UpperOpen :
            UnderRoot(Path, g_LowerRoot) ? LowerOpen : OtherOpen,
            do {
              RecordCallbackLower(Path, Delta, FALSE);
              if (NameReportPath && CallbackName)
                RecordNamedApi(g_BatchUpperParents && g_UpperRoot &&
                               Access == (FILE_READ_ATTRIBUTES | FILE_TRAVERSE) &&
                               Disposition == OPEN_EXISTING && Flags == FILE_FLAG_BACKUP_SEMANTICS &&
                               !_wcsicmp(Path, g_UpperRoot) ? "open upper chain root" :
                               UnderRoot(Path, g_UpperRoot) ? "open upper" :
                               UnderRoot(Path, g_LowerRoot) ? "open lower" : "open other",
                               H == INVALID_HANDLE_VALUE ? Error : ERROR_SUCCESS, Delta);
              if (InSecurityByName) {
                if ((Access & READ_CONTROL) && UnderRoot(Path, g_LowerRoot)) {
                  InterlockedIncrement64(&Profile[SecurityLowerReadControl].Calls);
                  InterlockedAdd64(&Profile[SecurityLowerReadControl].Ticks, Delta);
                } else if (g_UpperRoot && !_wcsicmp(Path, g_UpperRoot)) {
                  InterlockedIncrement64(&Profile[SecurityUpperRootHandle].Calls);
                  InterlockedAdd64(&Profile[SecurityUpperRootHandle].Ticks, Delta);
                }
              }
            } while (0));
  return H;
}

static BOOL IsStageDirectoryPath(PCWSTR Path) {
  PCWSTR Leaf = wcsrchr(Path, L'\\');
  return Leaf && !_wcsicmp(Leaf + 1, COPY_STAGE_DIR) && UnderRoot(Path, g_UpperRoot);
}

static BOOL WINAPI ProfileCreateDirectory(PCWSTR Path, LPSECURITY_ATTRIBUTES Security) {
  TIMED_BEGIN;
  BOOL Result = CreateDirectoryW(Path, Security);
  if (Start) {
    DWORD Error = GetLastError();
    LONGLONG Delta = Now() - Start;
    if (IsStageDirectoryPath(Path)) {
      InterlockedIncrement64(&Profile[CopyStageDirectoryCreate].Calls);
      InterlockedAdd64(&Profile[CopyStageDirectoryCreate].Ticks, Delta);
    }
    SetLastError(Error);
  }
  return Result;
}

static DWORD WINAPI ProfileAttributes(PCWSTR Path) {
  TIMED_BEGIN;
  DWORD Result = GetFileAttributesW(Path);
  TIMED_END_DETAIL(IsStageDirectoryPath(Path) ? CopyStageDirectoryAttributes :
            UnderRoot(Path, g_UpperRoot) ?
                (wcsstr(Path, L"\\" WHITEOUT_DIR L"\\") ? Whiteout : UpperAttrs) :
            UnderRoot(Path, g_LowerRoot) ? LowerAttrs : OtherAttrs,
            do {
              RecordCallbackLower(Path, Delta, TRUE);
              if (NameReportPath && CallbackName)
                RecordNamedApi(NamedAttributeApi(Path),
                               Result == INVALID_FILE_ATTRIBUTES ? Error : ERROR_SUCCESS, Delta);
            } while (0));
  return Result;
}

#ifdef OVL_PROFILE_SMALL_IO
static HANDLE WINAPI ProfileIoCreateEvent(LPSECURITY_ATTRIBUTES Security, BOOL Manual,
                                         BOOL Initial, LPCWSTR Name) {
  LONGLONG Start = InSmallIo ? Begin() : 0;
  HANDLE H = CreateEventW(Security, Manual, Initial, Name);
  TIMED_END_DETAIL(IoCreateEvent, SmallIoEvent = H);
  return H;
}

static BOOL WINAPI ProfileIoAwait(HANDLE H, LPOVERLAPPED Ov, LPDWORD Bytes, BOOL Wait) {
  LONGLONG Start = InSmallIo ? Begin() : 0;
  BOOL Result = GetOverlappedResult(H, Ov, Bytes, Wait);
  TIMED_END(IoAwait);
  return Result;
}
#endif

static BOOL WINAPI ProfileHandleInfo(HANDLE H, LPBY_HANDLE_FILE_INFORMATION Data) {
  TIMED_BEGIN;
  BOOL Result = GetFileInformationByHandle(H, Data);
  BUCKET_ID Bucket = HandleInfo;
#ifdef OVL_PROFILE_SMALL_IO
  if (InSmallIo == 2) Bucket = IoWriteLegacy;
#endif
  TIMED_END_DETAIL(Bucket,
      RecordNamedApi("handle attributes", Result ? ERROR_SUCCESS : Error, Delta));
  return Result;
}

static BOOL WINAPI ProfileAllocation(HANDLE H, FILE_INFO_BY_HANDLE_CLASS Class,
                                     LPVOID Data, DWORD Size) {
  TIMED_BEGIN;
  BOOL Result = GetFileInformationByHandleEx(H, Class, Data, Size);
  BUCKET_ID Bucket = InDirectory ? EnumBacking : Allocation;
#ifdef OVL_PROFILE_DIRECTORY_PHASES
  if (InDirectory && (Class == FileIdBothDirectoryRestartInfo || Class == FileIdBothDirectoryInfo ||
                      Class == FileFullDirectoryRestartInfo || Class == FileFullDirectoryInfo))
    Bucket = EnumPhaseBacking;
#endif
#ifdef OVL_PROFILE_SMALL_IO
  if (InSmallIo == 2) Bucket = IoWriteExtended;
#endif
  TIMED_END_DETAIL(Bucket,
      RecordNamedApi("extended handle information", Result ? ERROR_SUCCESS : Error, Delta));
  return Result;
}

static DWORD WINAPI ProfileNormalizedName(HANDLE H, LPWSTR Name, DWORD Size, DWORD Flags) {
  TIMED_BEGIN;
  DWORD Result = GetFinalPathNameByHandleW(H, Name, Size, Flags);
  TIMED_END_DETAIL(NormalizedName,
      RecordNamedApi("normalized handle name", Result ? ERROR_SUCCESS : Error, Delta));
  return Result;
}

static BOOL WINAPI ProfileSecurity(HANDLE H, SECURITY_INFORMATION Flags,
                                   PSECURITY_DESCRIPTOR Desc, DWORD Size, LPDWORD Needed) {
  TIMED_BEGIN;
  BOOL Result = GetKernelObjectSecurity(H, Flags, Desc, Size, Needed);
  TIMED_END_DETAIL(Security, do {
    RecordNamedApi("security descriptor", Result ? ERROR_SUCCESS : Error, Delta);
    if (InSecurityByName) {
      InterlockedIncrement64(&Profile[SecurityByNameDescriptor].Calls);
      InterlockedAdd64(&Profile[SecurityByNameDescriptor].Ticks, Delta);
    } else if (InOpen) {
      InterlockedIncrement64(&Profile[CopyDescriptorQuery].Calls);
      InterlockedAdd64(&Profile[CopyDescriptorQuery].Ticks, Delta);
    }
  } while (0));
  return Result;
}

static BOOL WINAPI ProfileClose(HANDLE H) {
  TIMED_BEGIN;
  BOOL Result = CloseHandle(H);
#ifdef OVL_PROFILE_SMALL_IO
  TIMED_END_DETAIL(InSmallIo && H == SmallIoEvent ? IoCloseEvent : Close,
      do { if (H == SmallIoEvent) SmallIoEvent = NULL; } while (0));
#else
  TIMED_END_DETAIL(Close,
      RecordNamedApi("close backing handle", Result ? ERROR_SUCCESS : Error, Delta));
#endif
  return Result;
}

static BOOL WINAPI ProfileReadFile(HANDLE H, LPVOID Buffer, DWORD Size, LPDWORD Bytes,
                                   LPOVERLAPPED Overlapped) {
  LONGLONG Start = InOpen ? Begin() : 0;
  BOOL Result = ReadFile(H, Buffer, Size, Bytes, Overlapped);
  TIMED_END(!Result || !Bytes ? CopyReadFailed :
            !*Bytes ? CopyReadEof : *Bytes < Size ? CopyReadShort : CopyReadFull);
  return Result;
}

static BOOL WINAPI ProfileWriteFile(HANDLE H, LPCVOID Buffer, DWORD Size, LPDWORD Bytes,
                                    LPOVERLAPPED Overlapped) {
  /* Backing copies use synchronous writes without OVERLAPPED; caller I/O
     always supplies one. Count copies in Overwrite as well as Open. */
  LONGLONG Start = !Overlapped ? Begin() : 0;
  BOOL Result = WriteFile(H, Buffer, Size, Bytes, Overlapped);
  TIMED_END_DETAIL(CopyWrite, do {
    if (Result && Bytes && !Overlapped) {
      InterlockedAdd64(&CopyWrittenBytes, *Bytes);
      if (DocumentCopyContext) {
        InterlockedAdd64(&DocumentCopyBytes, *Bytes);
        InterlockedIncrement64(&Profile[DocumentCopy].Calls);
      }
    }
  } while (0));
  return Result;
}

static BOOL WINAPI ProfileSetFileInfo(HANDLE H, FILE_INFO_BY_HANDLE_CLASS Class,
                                      LPVOID Info, DWORD Size) {
  LONGLONG Start = InOpen && (Class == FileBasicInfo || Class == FileRenameInfo) ? Begin() : 0;
  BOOL Result = SetFileInformationByHandle(H, Class, Info, Size);
  TIMED_END(Class == FileBasicInfo ? CopyMetadata : CopyPublish);
  return Result;
}

static NTSTATUS ProfileOpen(FSP_FILE_SYSTEM *Fs, PCWSTR Name, UINT32 Options,
                            UINT32 Granted, PVOID *Context, FSP_FSCTL_FILE_INFO *Info) {
  LONGLONG Start = Begin();
  InOpen = !!Start;
  CallbackName = Start ? Name : NULL;
  DocumentCopyContext = Start && DocumentTarget && !_wcsicmp(Name, DocumentTarget);
  NTSTATUS R = OvlOpen(Fs, Name, Options, Granted, Context, Info);
  if (DocumentCopyContext && NT_SUCCESS(R) && (Granted & FILE_WRITE_DATA)) {
    InterlockedIncrement64(&Profile[DocumentWriteOpen].Calls);
    if (Granted & FILE_READ_DATA)
      InterlockedIncrement64(&Profile[DocumentReadWriteOpen].Calls);
    if (((OVL_DESC *)*Context)->LazyWrite)
      InterlockedIncrement64(&Profile[DocumentLazyOpen].Calls);
  }
  DocumentCopyContext = FALSE;
#ifdef OVL_PROFILE_OVERWRITE_OPTIONS
  if (Start && NT_SUCCESS(R))
    fprintf(stderr, "COPY-OPEN-OPTIONS path=%ls options=0x%08lx access=0x%08lx attrs=0x%08lx pending=%d\n",
           Name, (ULONG)Options, (ULONG)Granted, (ULONG)Info->FileAttributes,
           ((OVL_DESC *)*Context)->PendingOverwrite);
#endif
  InOpen = FALSE;
  CallbackName = NULL;
  RecordName(CallbackOpen, Start, Name, R);
  return R;
}

static NTSTATUS ProfileSecurityByName(FSP_FILE_SYSTEM *Fs, PCWSTR Name, PUINT32 Attr,
                                     PSECURITY_DESCRIPTOR Desc, SIZE_T *Size) {
  LONGLONG Start = Begin();
  InSecurityByName = !!Start;
  CallbackName = Start ? Name : NULL;
  NTSTATUS R = OvlGetSecurityByName(Fs, Name, Attr, Desc, Size);
  CallbackName = NULL;
  InSecurityByName = FALSE;
  RecordName(CallbackSecurity, Start, Name, R);
  return R;
}

#ifdef OVL_PROFILE_OVERWRITE_OPTIONS
static void TraceCopyFlow(PVOID Context, const char *Operation, UINT64 Position,
                          UINT64 Size, ULONG Flags, NTSTATUS Status) {
  const OVL_DESC *Desc = Context;
  if (Desc && Desc->RelName && !_wcsnicmp(Desc->RelName, L"\\flow-", 6))
    fprintf(stderr, "COPY-FLOW %ls %s position=%llu size=%llu flags=0x%lx upper=%d status=0x%08lx\n",
            Desc->RelName, Operation, Position, Size, Flags, Desc->UpperExists, (ULONG)Status);
}
#else
#define TraceCopyFlow(Context, Operation, Position, Size, Flags, Status) ((void)0)
#endif

static NTSTATUS ProfileRead(FSP_FILE_SYSTEM *Fs, PVOID Context, PVOID Buffer,
                            UINT64 Offset, ULONG Size, PULONG Bytes) {
  LONGLONG Start = Begin();
#ifdef OVL_PROFILE_SMALL_IO
  InSmallIo = Start ? 1 : 0;
#endif
  NTSTATUS R = OvlRead(Fs, Context, Buffer, Offset, Size, Bytes);
#ifdef OVL_PROFILE_SMALL_IO
  InSmallIo = 0;
  SmallIoEvent = NULL;
#endif
  Record(CallbackRead, Start);
  TraceCopyFlow(Context, "Read", Offset, Size, 0, R);
  return R;
}

/* Inclusive callback timings; underlying API buckets are subdivisions,
   not additional elapsed time. The production build does not wrap these. */
static FSP_FILE_SYSTEM_INTERFACE SaveCallbacks;

static void BeginDocumentCallback(LONGLONG Start, PVOID Context) {
  const OVL_DESC *Desc = Context;
  DocumentCopyContext = Start && DocumentTarget && Desc && Desc->RelName &&
      !_wcsicmp(Desc->RelName, DocumentTarget);
}

#define PROFILE_SAVE_STATUS(Name, Bucket, Arguments, Parameters) \
  static NTSTATUS Profile##Name Arguments { \
    LONGLONG Start = Begin(); \
    NTSTATUS R = SaveCallbacks.Name Parameters; \
    Record(Bucket, Start); \
    return R; \
  }

PROFILE_SAVE_STATUS(Create, CallbackCreate,
    (FSP_FILE_SYSTEM *Fs, PCWSTR Name, UINT32 Options, UINT32 Access, UINT32 Attr,
     PSECURITY_DESCRIPTOR Sd, UINT64 Allocation, PVOID *Context, FSP_FSCTL_FILE_INFO *Info),
    (Fs, Name, Options, Access, Attr, Sd, Allocation, Context, Info))

PROFILE_SAVE_STATUS(CreateEx, CallbackCreate,
    (FSP_FILE_SYSTEM *Fs, PWSTR Name, UINT32 Options, UINT32 Access, UINT32 Attr,
     PSECURITY_DESCRIPTOR Sd, UINT64 Allocation, PVOID Extra, ULONG Length,
     BOOLEAN IsReparse, PVOID *Context, FSP_FSCTL_FILE_INFO *Info),
    (Fs, Name, Options, Access, Attr, Sd, Allocation, Extra, Length, IsReparse, Context, Info))

static NTSTATUS ProfileOverwriteEx(FSP_FILE_SYSTEM *Fs, PVOID Context, UINT32 Attr,
                                   BOOLEAN Replace, UINT64 Allocation, PFILE_FULL_EA_INFORMATION Ea,
                                   ULONG Length, FSP_FSCTL_FILE_INFO *Info) {
  LONGLONG Start = Begin();
  BeginDocumentCallback(Start, Context);
  NTSTATUS R = SaveCallbacks.OverwriteEx(Fs, Context, Attr, Replace, Allocation, Ea, Length, Info);
  DocumentCopyContext = FALSE;
  Record(CallbackOverwrite, Start);
  return R;
}

static NTSTATUS ProfileOverwrite(FSP_FILE_SYSTEM *Fs, PVOID Context, UINT32 Attr,
                                 BOOLEAN Replace, UINT64 Allocation, FSP_FSCTL_FILE_INFO *Info) {
  LONGLONG Start = Begin();
  BeginDocumentCallback(Start, Context);
  NTSTATUS R = SaveCallbacks.Overwrite(Fs, Context, Attr, Replace, Allocation, Info);
  DocumentCopyContext = FALSE;
  Record(CallbackOverwrite, Start);
  return R;
}

static NTSTATUS ProfileWrite(FSP_FILE_SYSTEM *Fs, PVOID Context, PVOID Buffer,
                             UINT64 Offset, ULONG Size, BOOLEAN WriteToEnd,
                             BOOLEAN Constrained, PULONG Bytes, FSP_FSCTL_FILE_INFO *Info) {
  LONGLONG Start = Begin();
#ifdef OVL_PROFILE_SMALL_IO
  InSmallIo = Start ? 2 : 0;
#endif
  BeginDocumentCallback(Start, Context);
  NTSTATUS R = SaveCallbacks.Write(Fs, Context, Buffer, Offset, Size, WriteToEnd, Constrained, Bytes, Info);
  DocumentCopyContext = FALSE;
#ifdef OVL_PROFILE_SMALL_IO
  InSmallIo = 0;
  SmallIoEvent = NULL;
#endif
  Record(CallbackWrite, Start);
  TraceCopyFlow(Context, "Write", Offset, Size, WriteToEnd | (Constrained << 1), R);
  return R;
}

PROFILE_SAVE_STATUS(Flush, CallbackFlush,
    (FSP_FILE_SYSTEM *Fs, PVOID Context, FSP_FSCTL_FILE_INFO *Info),
    (Fs, Context, Info))

PROFILE_SAVE_STATUS(GetVolumeInfo, CallbackVolume,
    (FSP_FILE_SYSTEM *Fs, FSP_FSCTL_VOLUME_INFO *Info), (Fs, Info))

static NTSTATUS ProfileSetFileSize(FSP_FILE_SYSTEM *Fs, PVOID Context, UINT64 Size,
                                   BOOLEAN Allocate, FSP_FSCTL_FILE_INFO *Info) {
  LONGLONG Start = Begin();
  BeginDocumentCallback(Start, Context);
  NTSTATUS R = SaveCallbacks.SetFileSize(Fs, Context, Size, Allocate, Info);
  DocumentCopyContext = FALSE;
  Record(CallbackSetSize, Start);
  TraceCopyFlow(Context, "SetFileSize", 0, Size, Allocate, R);
  return R;
}

PROFILE_SAVE_STATUS(SetBasicInfo, CallbackSetBasic,
    (FSP_FILE_SYSTEM *Fs, PVOID Context, UINT32 Attr, UINT64 Created, UINT64 Accessed,
     UINT64 Written, UINT64 Changed, FSP_FSCTL_FILE_INFO *Info),
    (Fs, Context, Attr, Created, Accessed, Written, Changed, Info))

#undef PROFILE_SAVE_STATUS

static VOID ProfileCleanup(FSP_FILE_SYSTEM *Fs, PVOID Context, PCWSTR Name, ULONG Flags) {
  LONGLONG Start = Begin();
  TraceCopyFlow(Context, "Cleanup", 0, 0, Flags, STATUS_SUCCESS);
  SaveCallbacks.Cleanup(Fs, Context, Name, Flags);
  Record(CallbackCleanup, Start);
}

static VOID ProfileCloseContext(FSP_FILE_SYSTEM *Fs, PVOID Context) {
  LONGLONG Start = Begin();
  TraceCopyFlow(Context, "Close", 0, 0, 0, STATUS_SUCCESS);
  SaveCallbacks.Close(Fs, Context);
  Record(CallbackClose, Start);
}

static void *ProfileMalloc(size_t Size) {
  LONGLONG Start = (InDirectory || InOpen) ? Begin() : 0;
  void *Result = malloc(Size);
  TIMED_END(InDirectory ? EnumAllocate : OpenAllocate);
  return Result;
}

static void *ProfileCalloc(size_t Count, size_t Size) {
  LONGLONG Start = InDirectory ? Begin() : 0;
  void *Result = calloc(Count, Size);
  TIMED_END(EnumTable);
  return Result;
}

#ifdef OVL_PROFILE_DIRECTORY_PHASES
static BOOLEAN ProfileDirFill(PVOID *Buffer, FSP_FSCTL_DIR_INFO *Info, PNTSTATUS Result) {
  LONGLONG Start = InDirectory ? Now() : 0;
  BOOLEAN Ok = FspFileSystemFillDirectoryBuffer(Buffer, Info, Result);
  if (Start) {
    PhaseFillTicks += Now() - Start;
    ++PhaseFillCalls;
  }
  return Ok;
}

static VOID ProfileDirFinalize(PVOID *Buffer) {
  LONGLONG Start = InDirectory ? Now() : 0;
  FspFileSystemReleaseDirectoryBuffer(Buffer);
  if (Start) {
    Record(EnumPhaseFinalize, Start);
    PhaseFinalized = TRUE;
  }
}

static VOID ProfileDirEmit(PVOID *Directory, PCWSTR Marker, PVOID Buffer, ULONG Length, PULONG Bytes) {
  LONGLONG Start = InDirectory ? Now() : 0;
  FspFileSystemReadDirectoryBuffer(Directory, Marker, Buffer, Length, Bytes);
  Record(EnumPhaseEmit, Start);
}
#endif

static NTSTATUS ProfileDirectory(FSP_FILE_SYSTEM *Fs, PVOID Context, PWSTR Pattern,
                                  PWSTR Marker, PVOID Buffer, ULONG Size, PULONG Bytes) {
  LONGLONG Start = Begin();
  InDirectory = !!Start;
#ifdef OVL_PROFILE_DIRECTORY_PHASES
  PhaseFillCalls = PhaseFillTicks = 0;
  PhaseFinalized = FALSE;
#endif
#ifdef OVL_PROFILE_DIRECTORY_DETAIL
  memset(DetailCalls, 0, sizeof DetailCalls);
  memset(DetailTicks, 0, sizeof DetailTicks);
#endif
  NTSTATUS R = OvlReadDirectory(Fs, Context, Pattern, Marker, Buffer, Size, Bytes);
  InDirectory = FALSE;
  Record(CallbackDirectory, Start);
#ifdef OVL_PROFILE_DIRECTORY_PHASES
  if (PhaseFinalized)
    Record(EnumPhaseSnapshot, Start);
  if (PhaseFillCalls) {
    InterlockedAdd64(&Profile[EnumPhaseFill].Calls, PhaseFillCalls);
    InterlockedAdd64(&Profile[EnumPhaseFill].Ticks, PhaseFillTicks);
  }
#endif
#ifdef OVL_PROFILE_DIRECTORY_DETAIL
  for (unsigned I = 0; I < ARRAYSIZE(DetailCalls); ++I) {
    if (DetailCalls[I]) {
      InterlockedAdd64(&Profile[EnumPhaseDedup + I].Calls, DetailCalls[I]);
      InterlockedAdd64(&Profile[EnumPhaseDedup + I].Ticks, DetailTicks[I]);
    }
  }
#endif
  return R;
}

#ifdef OVL_PROFILE_NATIVE_PARENT
static OVL_QUERY_NAMED_ATTRS UnprofiledAttrQuery;

static NTSTATUS NTAPI ProfileNativeParent(POBJECT_ATTRIBUTES Object, OVL_BASIC_ATTRIBUTES *Info) {
  LONGLONG Start = Begin();
  NTSTATUS Status = UnprofiledAttrQuery(Object, Info);
  Record(InSecurityByName ? SecurityNativeParent : OpenNativeParent, Start);
  if (Start && Status == STATUS_SUCCESS)
    InterlockedIncrement64(&Profile[SuccessfulNativeParent].Calls);
  return Status;
}
#endif

#ifdef OVL_PROFILE_SAVE_APIS
static OVL_QUERY_INFO UnprofiledQueryInfo;
static OVL_QUERY_NAMED_ATTRS SaveUnprofiledAttrQuery;

/* The save comparison never enables lower batching. With that flag off,
   the root-relative no-reparse query is only used by the new upper path. */
static NTSTATUS NTAPI ProfileSaveUpperQuery(POBJECT_ATTRIBUTES Object, OVL_BASIC_ATTRIBUTES *Info) {
  LONGLONG Start = CallbackName && g_BatchUpperParents && !g_BatchLowerParents &&
                   Object->RootDirectory && (Object->Attributes & 0x1000) ? Begin() : 0;
  NTSTATUS Status = SaveUnprofiledAttrQuery(Object, Info);
  if (Start) {
    BOOL Hit = Status == STATUS_SUCCESS &&
               (Info->Attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
                   FILE_ATTRIBUTE_DIRECTORY;
    RecordNamedApi(Hit ? "upper chain hit" : "upper chain fallback", (ULONG)Status, Now() - Start);
  }
  return Status;
}

static NTSTATUS NTAPI ProfileQueryInfo(HANDLE Handle, PIO_STATUS_BLOCK Io,
                                      PVOID Info, ULONG Size, FILE_INFORMATION_CLASS Class) {
  LONGLONG Start = CallbackName ? Begin() : 0;
  NTSTATUS R = UnprofiledQueryInfo(Handle, Io, Info, Size, Class);
  if (Start)
    RecordNamedApi(Class == OVL_FILE_ALL_CLASS ? "native all-file information" :
                    "other native file information", (ULONG)R, Now() - Start);
  return R;
}
#endif

#ifdef OVL_PROFILE_SMALL_IO
static OVL_QUERY_INFO SmallIoUnderlyingQuery;
static NTSTATUS NTAPI ProfileIoQueryInfo(HANDLE H, PIO_STATUS_BLOCK Io, PVOID Info,
                                        ULONG Size, FILE_INFORMATION_CLASS Class) {
  LONGLONG Start = InSmallIo == 2 ? Begin() : 0;
  NTSTATUS R = SmallIoUnderlyingQuery(H, Io, Info, Size, Class);
  BOOL All = Class == OVL_FILE_ALL_CLASS;
  Record(All ? IoWriteAll : IoWriteOtherNative, Start);
  if (Start && All && R != STATUS_SUCCESS)
    InterlockedIncrement64(&Profile[IoWriteAllNonzero].Calls);
  return R;
}
#endif

static NTSTATUS ProfileFsCreate(PWSTR Device, const FSP_FSCTL_VOLUME_PARAMS *Params,
                                const FSP_FILE_SYSTEM_INTERFACE *Original, FSP_FILE_SYSTEM **Fs) {
  static FSP_FILE_SYSTEM_INTERFACE Wrapped;
  SaveCallbacks = Wrapped = *Original;
#ifdef OVL_PROFILE_SMALL_IO
  if (g_QueryInfo && g_QueryInfo != ProfileIoQueryInfo) {
    SmallIoUnderlyingQuery = g_QueryInfo;
    g_QueryInfo = ProfileIoQueryInfo;
  }
#endif
#ifdef OVL_PROFILE_SAVE_APIS
  if (NameReportPath && g_QueryInfo && g_QueryInfo != ProfileQueryInfo) {
    UnprofiledQueryInfo = g_QueryInfo;
    g_QueryInfo = ProfileQueryInfo;
  }
  if (NameReportPath && g_QueryNamedAttributes && g_QueryNamedAttributes != ProfileSaveUpperQuery) {
    SaveUnprofiledAttrQuery = g_QueryNamedAttributes;
    g_QueryNamedAttributes = ProfileSaveUpperQuery;
  }
#endif
  Wrapped.Open = ProfileOpen;
  Wrapped.GetSecurityByName = ProfileSecurityByName;
  Wrapped.Read = ProfileRead;
  Wrapped.ReadDirectory = ProfileDirectory;
  if (Original->Create) Wrapped.Create = ProfileCreate;
  if (Original->CreateEx) Wrapped.CreateEx = ProfileCreateEx;
  if (Original->Overwrite) Wrapped.Overwrite = ProfileOverwrite;
  if (Original->OverwriteEx) Wrapped.OverwriteEx = ProfileOverwriteEx;
  if (Original->Write) Wrapped.Write = ProfileWrite;
  if (Original->Flush) Wrapped.Flush = ProfileFlush;
  if (Original->Cleanup) Wrapped.Cleanup = ProfileCleanup;
  if (Original->Close) Wrapped.Close = ProfileCloseContext;
  if (Original->GetVolumeInfo) Wrapped.GetVolumeInfo = ProfileGetVolumeInfo;
  if (Original->SetFileSize) Wrapped.SetFileSize = ProfileSetFileSize;
  if (Original->SetBasicInfo) Wrapped.SetBasicInfo = ProfileSetBasicInfo;
#ifdef OVL_PROFILE_NATIVE_PARENT
  if (g_QueryNamedAttributes && g_QueryNamedAttributes != ProfileNativeParent) {
    UnprofiledAttrQuery = g_QueryNamedAttributes;
    g_QueryNamedAttributes = ProfileNativeParent;
  }
#endif
  return FspFileSystemCreate(Device, Params, &Wrapped, Fs);
}

static BOOL WriteNameReport(LONGLONG Frequency) {
  if (!NameReportPath)
    return TRUE;
  FILE *Report = _wfopen(NameReportPath, L"wt, ccs=UTF-8");
  if (!Report)
    return FALSE;
  AcquireSRWLockShared(&NamedLock);
  fputws(L"path,callback,api,status,calls,ticks,frequency,overflow\n", Report);
  for (unsigned I = 0; I < NamedCount; ++I) {
    const NAMED_ROW *Row = &NamedRows[I];
    fputwc(L'"', Report);
    for (PCWSTR P = Row->Path; *P; ++P) {
      if (*P == L'"')
        fputwc(L'"', Report);
      fputwc(*P, Report);
    }
    fwprintf(Report, L"\",%hs,%hs,0x%08lX,%lld,%lld,%lld,%d\n",
             BucketNames[Row->Id], Row->Api, Row->Status,
             Row->Calls, Row->Ticks, Frequency, NamedOverflow);
  }
  ReleaseSRWLockShared(&NamedLock);
  BOOL Ok = !ferror(Report);
  return fclose(Report) == 0 && Ok;
}

static DWORD WINAPI Collect(LPVOID Unused) {
  (void)Unused;
  if (WaitForSingleObject(Command, 60000) != WAIT_OBJECT_0)
    return 1;
  InterlockedExchange(&Enabled, 1);
  SetEvent(Ack);
  if (WaitForSingleObject(Command, 60000) != WAIT_OBJECT_0)
    return 2;
  if (NameReportPath)
    AcquireSRWLockExclusive(&NamedLock);
  InterlockedExchange(&Enabled, 0);
  if (NameReportPath)
    ReleaseSRWLockExclusive(&NamedLock);
  LARGE_INTEGER Frequency;
  QueryPerformanceFrequency(&Frequency);
  FILE *Report = _wfopen(ReportPath, L"wb");
  if (!Report)
    return 3;
  fputs("category,calls,ticks,frequency,bytes\n", Report);
  for (unsigned i = 0; i < BucketCount; ++i)
    fprintf(Report, "%s,%lld,%lld,%lld,%lld\n", BucketNames[i],
            InterlockedCompareExchange64(&Profile[i].Calls, 0, 0),
            InterlockedCompareExchange64(&Profile[i].Ticks, 0, 0),
            Frequency.QuadPart,
            i == CopyWrite ? InterlockedCompareExchange64(&CopyWrittenBytes, 0, 0) :
            i == DocumentCopy ? InterlockedCompareExchange64(&DocumentCopyBytes, 0, 0) : (LONG64)0);
  fclose(Report);
  if (!WriteNameReport(Frequency.QuadPart))
    return 4;
  SetEvent(Ack);
  return 0;
}

int wmain(int argc, WCHAR **argv) {
  if (argc < 4)
    return 2;
  Command = OpenEventW(SYNCHRONIZE, FALSE, argv[argc - 3]);
  Ack = OpenEventW(EVENT_MODIFY_STATE, FALSE, argv[argc - 2]);
  ReportPath = argv[argc - 1];
  int OverlayArgc = argc - 3;
  const WCHAR NameOption[] = L"--profile-names=";
  if (OverlayArgc > 1 &&
      !wcsncmp(argv[OverlayArgc - 1], NameOption, ARRAYSIZE(NameOption) - 1)) {
    NameReportPath = argv[--OverlayArgc] + ARRAYSIZE(NameOption) - 1;
    if (!*NameReportPath)
      return 2;
  }
  const WCHAR DocumentOption[] = L"--profile-document=";
  if (OverlayArgc > 1 &&
      !wcsncmp(argv[OverlayArgc - 1], DocumentOption, ARRAYSIZE(DocumentOption) - 1)) {
    DocumentTarget = argv[--OverlayArgc] + ARRAYSIZE(DocumentOption) - 1;
    if (!*DocumentTarget)
      return 2;
  }
  if (!Command || !Ack)
    return 3;
  HANDLE Thread = CreateThread(NULL, 0, Collect, NULL, 0, NULL);
  if (!Thread)
    return 4;
  CloseHandle(Thread);
  argv[OverlayArgc] = NULL;
  return OverlayMain(OverlayArgc, argv);
}
