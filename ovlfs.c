/*
 * ovlfs.c - WinFsp OverlayFS（upper 可写层 + lower 只读层）
 *
 * 语义:
 *   - 读: upper 优先, 其次 lower
 *   - 写: 首次以写方式打开时 copy-up 到 upper; 之后所有修改都在 upper
 *   - 删除/改名: lower 层条目用 upper 层中的 "<whiteout目录>\<名字>" 隐藏
 *   - 支持卷内相对符号链接，不转发其他重解析点
 *   - 不实现: SACL、安全审计、EA、命名流、硬链接
 *
 * 编译 (VS 开发者命令行):
 *   cl /utf-8 /O2 /W3 /I "%ProgramFiles(x86)%\WinFsp\inc" ovlfs.c /link
 * LIBPATH:"%ProgramFiles(x86)%\WinFsp\lib" winfsp-x64.lib
 *
 * 运行:
 *   ovlfs -u C:\upper -l C:\lower -m O: [-i 1000] [-t 0] [-D 1]
 */

#include <limits.h>
#include <locale.h>
#include <stdio.h>
#include <windows.h>
#include <winioctl.h>
#include <winfsp/winfsp.h>

#define OVL_NAME "OverlayFS v0.0.0"
#define OVL_DISK_DEVICE_NAME L"WinFsp.Disk"

#define OVL_MAX_COMPONENT 255
#define WHITEOUT_DIR L"\uF03Awhiteout\uF02E"
#define COPY_STAGE_DIR L"\uF03Acopy-up\uF02E"
#define ROOT_LINK_PREFIX L"\uF03Aroot-link\uF02E"
#define COPY_BUF_SIZE (1024 * 1024)
#define OVL_EA_CAPACITY (64 * 1024)
#define ALLOC_UNIT ((UINT64)512 * 8)

/* ------------------------------------------------------------------ */
/* 全局状态                                                           */
/* ------------------------------------------------------------------ */

static PWSTR g_UpperRoot;
static PWSTR g_LowerRoot;
static PWSTR g_MountRoot;
static WCHAR g_Label[ARRAYSIZE(((FSP_FSCTL_VOLUME_INFO *)0)->VolumeLabel) + 1] = L"OverlayFS";
static SRWLOCK g_LabelLock = SRWLOCK_INIT;
static UINT64 g_AllocUnit = ALLOC_UNIT;
static HANDLE g_StopEvent;
static BOOLEAN g_LowerHasAcls, g_LowerHasStreams, g_UpperHasStreams, g_LowerHasEas, g_UpperHasEas;
typedef NTSTATUS (NTAPI *OVL_QUERY_EA)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                       BOOLEAN, PVOID, ULONG, PULONG, BOOLEAN);
typedef NTSTATUS (NTAPI *OVL_SET_EA)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
static OVL_QUERY_EA g_QueryEa;
static OVL_SET_EA g_SetEa;
typedef NTSTATUS (NTAPI *OVL_QUERY_INFO)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                         FILE_INFORMATION_CLASS);
static OVL_QUERY_INFO g_QueryInfo;
typedef NTSTATUS (NTAPI *OVL_QUERY_DIRECTORY)(HANDLE, HANDLE, PVOID, PVOID,
    PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);
static OVL_QUERY_DIRECTORY g_QueryDirectory;
typedef NTSTATUS (NTAPI *OVL_NT_CREATE)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                        PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG,
                                        ULONG, ULONG, ULONG, PVOID, ULONG);
static OVL_NT_CREATE g_NtCreate;
typedef WCHAR (NTAPI *OVL_UPCASE_CHAR)(WCHAR);
static OVL_UPCASE_CHAR g_UpcaseChar;
#define OVL_SEC (OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION)
#define OVL_SHARE (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
static CRITICAL_SECTION g_CopyUpCs;
static volatile LONG g_CopyStageSequence;

typedef struct _OVL_COPYUP {
  struct _OVL_COPYUP *Next;
  PWSTR Path;
  HANDLE Event;
  NTSTATUS Status;
  LONG Refs;
} OVL_COPYUP;
static OVL_COPYUP *g_CopyUps;
static volatile LONG g_DirectoryUnlinkEpoch;

/* 每次打开实例一个描述符 (UmFileContextIsUserContext2) */
typedef struct _OVL_DESC {
  HANDLE Handle;   /* 底层 NTFS 句柄 */
  PWSTR RelName;   /* 卷内相对名, 如 L"\\dir\\file", 根为 L"" */
  PWSTR UpperPath; /* upper 层全路径(即使尚不存在) */
  PWSTR LowerPath; /* 来源 lower 层全路径, 可空 */
  PVOID DirBuffer; /* ReadDirectory 缓存 */
  BOOLEAN IsDirectory;
  BOOLEAN UpperExists;
  DWORD LowerAttributes;
  BOOLEAN IsLink;
  BOOLEAN IsStream;
  BOOLEAN StreamOnDirectory;
  BOOLEAN WriteThrough;
  UINT8 PosixDisposition;
  UINT32 GrantedAccess;
  HANDLE PosixDeleteHandle;
  HANDLE PendingRenameDirectory;
  LONG DirectoryEpoch;
} OVL_DESC;

/* ------------------------------------------------------------------ */
/* 小工具                                                             */
/* ------------------------------------------------------------------ */

/* 将 Win32 错误代码转换为 NTSTATUS 状态码 */
static NTSTATUS W32Err(DWORD e) { return FspNtStatusFromWin32(e); }

/* 复制宽字符串 */
static PWSTR StrDup(PCWSTR s) {
  SIZE_T n = (wcslen(s) + 1) * sizeof(WCHAR);
  PWSTR p = malloc(n);
  if (p)
    memcpy(p, s, n);
  return p;
}

/* 拼接两个宽字符串 */
static PWSTR StrCat2(PCWSTR a, PCWSTR b) {
  SIZE_T la = wcslen(a);
  if (la && a[la - 1] == L'\\' && *b == L'\\')
    b++;
  SIZE_T lb = wcslen(b);
  PWSTR p = malloc((la + lb + 1) * sizeof(WCHAR));
  if (p) {
    memcpy(p, a, la * sizeof(WCHAR));
    memcpy(p + la, b, (lb + 1) * sizeof(WCHAR));
  }
  return p;
}

/* 拼接三个宽字符串 */
static PWSTR StrCat3(PCWSTR a, PCWSTR b, PCWSTR c) {
  SIZE_T la = wcslen(a);
  if (la && a[la - 1] == L'\\' && *b == L'\\')
    b++;
  SIZE_T lb = wcslen(b);
  if (((lb && b[lb - 1] == L'\\') || (!lb && la && a[la - 1] == L'\\')) &&
      *c == L'\\')
    c++;
  SIZE_T lc = wcslen(c);
  PWSTR p = malloc((la + lb + lc + 1) * sizeof(WCHAR));
  if (p) {
    memcpy(p, a, la * sizeof(WCHAR));
    memcpy(p + la, b, lb * sizeof(WCHAR));
    memcpy(p + la + lb, c, (lc + 1) * sizeof(WCHAR));
  }
  return p;
}

/* Add the Win32 extended-path prefix after making the backing root absolute.
   Keep a drive/volume-root separator: it is needed to open that directory. */
static PWSTR NormalizeRootDir(PCWSTR In) {
  DWORD Capacity = GetFullPathNameW(In, 0, NULL, NULL);
  if (!Capacity)
    return NULL;
  PWSTR Full = malloc((SIZE_T)Capacity * sizeof(WCHAR));
  if (!Full)
    return NULL;
  DWORD n = GetFullPathNameW(In, Capacity, Full, NULL);
  if (!n || n >= Capacity) {
    free(Full);
    return NULL;
  }
  for (PWSTR P = Full; *P; P++)
    if (*P == L'/')
      *P = L'\\';

  BOOLEAN Extended = wcsncmp(Full, L"\\\\?\\", 4) == 0 ||
                     wcsncmp(Full, L"\\\\.\\", 4) == 0;
  SIZE_T DriveOffset = Extended ? 4 : 0;
  SIZE_T Keep = n > DriveOffset + 2 && Full[DriveOffset + 1] == L':' ? DriveOffset + 3 : 2;
  if (Extended && _wcsnicmp(Full + 4, L"Volume{", 7) == 0) {
    PCWSTR End = wcschr(Full + 4, L'}');
    if (End && End[1] == L'\\')
      Keep = (End - Full) + 2;
  }
  while (n > Keep && Full[n - 1] == L'\\')
    Full[--n] = 0;
  if (Extended)
    return Full;
  PWSTR Root = Full[0] == L'\\' && Full[1] == L'\\'
      ? StrCat2(L"\\\\?\\UNC\\", Full + 2)
      : StrCat2(L"\\\\?\\", Full);
  free(Full);
  return Root;
}

/* Canonicalize the configured DOS mount name, not any caller-supplied path. */
static PWSTR NormalizeMountRoot(PCWSTR Mount) {
  WCHAR Drive[] = L"A:\\";
  if (Mount && Mount[0] && Mount[1] == L':' && !Mount[2]) {
    Drive[0] = Mount[0];
    Mount = Drive;
  }
  PWSTR Root = Mount ? NormalizeRootDir(Mount) : NULL;
  if (Root) {
    SIZE_T Length = wcslen(Root);
    while (Length > 4 && Root[Length - 1] == L'\\')
      Root[--Length] = L'\0';
  }
  return Root;
}

static VOID ClearPosixDisposition(OVL_DESC *Desc) {
  if (Desc->PosixDeleteHandle)
    CloseHandle(Desc->PosixDeleteHandle);
  Desc->PosixDeleteHandle = NULL;
  Desc->PosixDisposition = 0;
}

/* 释放文件描述符及其关联的资源 */
static VOID FreeDesc(OVL_DESC *Desc) {
  ClearPosixDisposition(Desc);
  if (Desc->PendingRenameDirectory)
    CloseHandle(Desc->PendingRenameDirectory);
  if (Desc->Handle != INVALID_HANDLE_VALUE)
    CloseHandle(Desc->Handle);
  FspFileSystemDeleteDirectoryBuffer(&Desc->DirBuffer);
  free(Desc->RelName);
  free(Desc->UpperPath);
  free(Desc->LowerPath);
  free(Desc);
}

/* 分配并初始化一个新的文件描述符 */
static OVL_DESC *AllocDesc(PCWSTR Rel, PWSTR Upper, PWSTR Lower, HANDLE Handle,
                           BOOLEAN IsDir, BOOLEAN UpExists, DWORD LowerAttributes) {
  OVL_DESC *d = calloc(1, sizeof *d);
  PWSTR RelName = StrDup(Rel);
  if (!d || !RelName) {
    free(d);
    free(RelName);
    free(Upper);
    free(Lower);
    return 0;
  }
  d->Handle = Handle;
  d->RelName = RelName;
  d->UpperPath = Upper;
  d->LowerPath = Lower;
  d->IsDirectory = IsDir;
  d->UpperExists = UpExists;
  d->LowerAttributes = LowerAttributes;
  return d;
}

/* Private, non-name-surrogate tags: the backing filesystem stores these
   records, but cannot follow the original junction or symlink target. */
#define OPAQUE_SYMLINK_TAG 0x00004F01UL
#define OPAQUE_JUNCTION_TAG 0x00004F02UL
#define OPAQUE_NFS_TAG      0x00004F03UL
#define OPAQUE_GUID_TAG     0x00004F04UL
#define OPAQUE_HEADER REPARSE_GUID_DATA_BUFFER_HEADER_SIZE
static const GUID g_OpaqueLinkGuid = {
    0x5ff086ac, 0xbf63, 0x4c08, {0xa2, 0x20, 0x03, 0x11, 0xf1, 0x68, 0x87, 0x17}};

static DWORD VisibleLinkTag(DWORD Tag) {
  return Tag == OPAQUE_SYMLINK_TAG ? IO_REPARSE_TAG_SYMLINK :
         Tag == OPAQUE_JUNCTION_TAG ? IO_REPARSE_TAG_MOUNT_POINT :
         Tag == OPAQUE_NFS_TAG ? IO_REPARSE_TAG_NFS : Tag;
}

static BOOLEAN IsVendorLinkTag(DWORD Tag) {
  return Tag > 1 && !IsReparseTagMicrosoft(Tag) &&
         Tag != OPAQUE_SYMLINK_TAG && Tag != OPAQUE_JUNCTION_TAG &&
         Tag != OPAQUE_NFS_TAG && Tag != OPAQUE_GUID_TAG;
}

static BOOLEAN SupportedRawTag(DWORD Tag) {
  return Tag == IO_REPARSE_TAG_SYMLINK || Tag == IO_REPARSE_TAG_MOUNT_POINT ||
         Tag == IO_REPARSE_TAG_NFS || IsVendorLinkTag(Tag);
}

static BOOLEAN IsOpaqueTag(DWORD Tag) {
  return Tag == OPAQUE_GUID_TAG || VisibleLinkTag(Tag) != Tag;
}

static DWORD VisibleGuidTag(HANDLE Handle, BOOLEAN Async);

/* 从句柄获取文件信息并填充到 FSP_FSCTL_FILE_INFO 结构 */
static NTSTATUS GetFileInfoFromHandle(HANDLE h, FSP_FSCTL_FILE_INFO *Fi) {
  BY_HANDLE_FILE_INFORMATION Bh;
  memset(Fi, 0, sizeof *Fi);
  if (!GetFileInformationByHandle(h, &Bh))
    return W32Err(GetLastError());
  UINT64 Size = ((UINT64)Bh.nFileSizeHigh << 32) | Bh.nFileSizeLow;
  Fi->FileAttributes = Bh.dwFileAttributes;
  if (Bh.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    FILE_ATTRIBUTE_TAG_INFO Tag;
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &Tag, sizeof Tag))
      return W32Err(GetLastError());
    Fi->ReparseTag = Tag.ReparseTag == OPAQUE_GUID_TAG
                        ? VisibleGuidTag(h, TRUE) : VisibleLinkTag(Tag.ReparseTag);
  }
  Fi->FileSize = Size;
  Fi->AllocationSize = (Size + g_AllocUnit - 1) & ~(g_AllocUnit - 1);
  Fi->CreationTime = *(UINT64 *)&Bh.ftCreationTime;
  Fi->LastAccessTime = *(UINT64 *)&Bh.ftLastAccessTime;
  Fi->LastWriteTime = *(UINT64 *)&Bh.ftLastWriteTime;
  FILE_BASIC_INFO Basic;
  /* Some backing handles cannot supply basic information; retain the old
     fallback on those providers rather than failing unrelated operations. */
  Fi->ChangeTime = GetFileInformationByHandleEx(h, FileBasicInfo, &Basic, sizeof Basic)
                       ? (UINT64)Basic.ChangeTime.QuadPart : Fi->LastWriteTime;
  if (g_UpperHasEas && !(Bh.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    IO_STATUS_BLOCK Io = {0};
    ULONG NativeSize = 0;
    /* FileEaInformation is synchronous even on an overlapped file handle.
       WinFsp adds the native four-byte header when returning this size. */
    if (NT_SUCCESS(g_QueryInfo(h, &Io, &NativeSize, sizeof NativeSize,
                              (FILE_INFORMATION_CLASS)7)) && NativeSize > sizeof(ULONG))
      Fi->EaSize = NativeSize - sizeof(ULONG);
  }
  Fi->IndexNumber = ((UINT64)Bh.nFileIndexHigh << 32) | Bh.nFileIndexLow;
  if (!(Bh.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    FILE_STANDARD_INFO Info;
    if (GetFileInformationByHandleEx(h, FileStandardInfo, &Info, sizeof Info) &&
        Info.AllocationSize.QuadPart >= 0 &&
        (UINT64)Info.AllocationSize.QuadPart >= Size)
      Fi->AllocationSize = (UINT64)Info.AllocationSize.QuadPart;
  }
  return STATUS_SUCCESS;
}

/* Without a normalized name WinFsp upcases its internal path; a later
   lowercase-to-uppercase rename can then be mistaken for a no-op. */
static VOID SetOpenedName(HANDLE Handle, PCWSTR Relative, FSP_FSCTL_FILE_INFO *FileInfo) {
  FSP_FSCTL_OPEN_FILE_INFO *OpenInfo = FspFileSystemGetOpenFileInfo(FileInfo);
  SIZE_T Length = wcslen(Relative);
  if (!Length || Length * sizeof(WCHAR) > OpenInfo->NormalizedNameSize)
    return;
  PCWSTR Name = Relative;
  WCHAR Local[MAX_PATH];
  PWSTR Dynamic = NULL;
  if (Length > 1) {
    DWORD Flags = FILE_NAME_NORMALIZED | VOLUME_NAME_NONE;
    DWORD Count = GetFinalPathNameByHandleW(Handle, Local, ARRAYSIZE(Local), Flags);
    PWSTR Buffer = Local;
    DWORD Capacity = ARRAYSIZE(Local);
    if (Count >= Capacity && Count < 32768) {
      Capacity = Count + 1;
      Dynamic = malloc((SIZE_T)Capacity * sizeof(WCHAR));
      if (Dynamic) {
        Buffer = Dynamic;
        Count = GetFinalPathNameByHandleW(Handle, Buffer, Capacity, Flags);
      }
    }
    if (Count < Capacity && Count >= Length &&
        CompareStringOrdinal(Buffer + Count - Length, (int)Length,
                             Relative, (int)Length, TRUE) == CSTR_EQUAL)
      Name = Buffer + Count - Length;
  }
  memcpy(OpenInfo->NormalizedName, Name, Length * sizeof(WCHAR));
  OpenInfo->NormalizedNameSize = (UINT16)(Length * sizeof(WCHAR));
  free(Dynamic);
}

/* 从 WIN32_FIND_DATAW 获取文件信息并填充到 FSP_FSCTL_FILE_INFO 结构 */
static VOID GetFileInfoFromFindData(const WIN32_FIND_DATAW *Fd,
                                    FSP_FSCTL_FILE_INFO *Fi) {
  UINT64 Size = ((UINT64)Fd->nFileSizeHigh << 32) | Fd->nFileSizeLow;
  memset(Fi, 0, sizeof *Fi);
  Fi->FileAttributes = Fd->dwFileAttributes;
  if (Fd->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    Fi->ReparseTag = VisibleLinkTag(Fd->dwReserved0);
  Fi->FileSize = Size;
  Fi->AllocationSize = (Size + g_AllocUnit - 1) & ~(g_AllocUnit - 1);
  Fi->CreationTime = *(UINT64 *)&Fd->ftCreationTime;
  Fi->LastAccessTime = *(UINT64 *)&Fd->ftLastAccessTime;
  Fi->LastWriteTime = *(UINT64 *)&Fd->ftLastWriteTime;
  Fi->ChangeTime = *(UINT64 *)&Fd->ftLastWriteTime;
}

static BOOLEAN IsBackingRootPath(PCWSTR Path, PCWSTR Root) {
  if (!Root)
    return FALSE;
  SIZE_T Length = wcslen(Root);
  return !_wcsnicmp(Path, Root, Length) &&
         (!Path[Length] || (Path[Length] == L'\\' && !Path[Length + 1]));
}

/* 打开底层 NTFS 文件或目录句柄 */
static HANDLE OpenUnderlying(PCWSTR Path, BOOLEAN IsDir, UINT32 Access,
                             UINT32 CreateOptions) {
  /* A synchronous Win32 open implicitly requests SYNCHRONIZE. */
  DWORD Flags = (Access & SYNCHRONIZE) ? 0 : FILE_FLAG_OVERLAPPED;
  if (IsDir)
    Flags |= FILE_FLAG_BACKUP_SEMANTICS;
  if (CreateOptions & FILE_WRITE_THROUGH)
    Flags |= FILE_FLAG_WRITE_THROUGH;
  /* The backing root may itself be a mounted directory (e.g. MemFS).
     Open the volume root, not the host junction used to mount it. */
  if ((CreateOptions & FILE_OPEN_REPARSE_POINT) &&
      !IsBackingRootPath(Path, g_UpperRoot) && !IsBackingRootPath(Path, g_LowerRoot))
    Flags |= FILE_FLAG_OPEN_REPARSE_POINT;
  return CreateFileW(Path, Access,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                     OPEN_EXISTING, Flags, 0);
}

/* ------------------------------------------------------------------ */
/* 合并视图查找 / whiteout                                            */
/* ------------------------------------------------------------------ */

/* 在 lower 层查找指定相对路径，若存在则返回其全路径 */
static BOOLEAN MissingPath(DWORD Error) {
  return Error == ERROR_FILE_NOT_FOUND || Error == ERROR_PATH_NOT_FOUND;
}

static NTSTATUS ReadSecurity(HANDLE H, PSECURITY_DESCRIPTOR Sd, SIZE_T *Size) {
  DWORD Needed = 0;
  BOOL Ok = GetKernelObjectSecurity(H, OVL_SEC, Sd, (DWORD)*Size, &Needed);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  *Size = Needed;
  return Error == ERROR_INSUFFICIENT_BUFFER ? STATUS_BUFFER_OVERFLOW : W32Err(Error);
}

static NTSTATUS ReadPathSecurity(PCWSTR Path, PSECURITY_DESCRIPTOR Sd, SIZE_T *Size) {
  /* Read the final object itself. OpenUnderlying still follows backing roots. */
  HANDLE H = OpenUnderlying(Path, TRUE, READ_CONTROL, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = ReadSecurity(H, Sd, Size);
  CloseHandle(H);
  return R;
}

static NTSTATUS ReadLowerSecurity(PCWSTR Path, PSECURITY_DESCRIPTOR Sd, SIZE_T *Size) {
  return ReadPathSecurity(g_LowerHasAcls ? Path : g_UpperRoot, Sd, Size);
}

static NTSTATUS GetCopySecurity(PCWSTR Lower, SECURITY_DESCRIPTOR *Sd, PVOID *Backing) {
  SIZE_T Size = 0;
  NTSTATUS R = ReadLowerSecurity(Lower, NULL, &Size);
  if (R != STATUS_BUFFER_OVERFLOW)
    return R == STATUS_SUCCESS ? STATUS_INVALID_SECURITY_DESCR : R;
  PSECURITY_DESCRIPTOR Original = malloc(Size);
  if (!Original)
    return STATUS_NO_MEMORY;
  R = ReadLowerSecurity(Lower, Original, &Size);
  if (NT_SUCCESS(R)) {
    BOOL Present, Defaulted;
    PACL Dacl;
    PSID Owner, Group;
    if (!InitializeSecurityDescriptor(Sd, SECURITY_DESCRIPTOR_REVISION) ||
        !GetSecurityDescriptorOwner(Original, &Owner, &Defaulted) ||
        !SetSecurityDescriptorOwner(Sd, Owner, FALSE) ||
        !GetSecurityDescriptorGroup(Original, &Group, &Defaulted) ||
        !SetSecurityDescriptorGroup(Sd, Group, FALSE) ||
        !GetSecurityDescriptorDacl(Original, &Present, &Dacl, &Defaulted) ||
        !SetSecurityDescriptorDacl(Sd, Present, Dacl, FALSE) ||
        !SetSecurityDescriptorControl(Sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
      R = W32Err(GetLastError());
  }
  if (NT_SUCCESS(R))
    *Backing = Original;
  else
    free(Original);
  return R;
}

static BOOL QueryVolumeFlags(PCWSTR Path, PDWORD Flags) {
  HANDLE H = OpenUnderlying(Path, TRUE, FILE_READ_ATTRIBUTES, 0);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL Ok = GetVolumeInformationByHandleW(H, 0, 0, 0, 0, Flags, NULL, 0);
  CloseHandle(H);
  return Ok;
}

static BOOLEAN QueryVolumeFeatures(PCWSTR Path, BOOLEAN *HasAcls, PBOOLEAN HasStreams,
                                   PBOOLEAN HasEas) {
  DWORD Flags = 0;
  BOOL Ok = QueryVolumeFlags(Path, &Flags);
  if (Ok) {
    *HasAcls = !!(Flags & FILE_PERSISTENT_ACLS);
    if (HasStreams)
      *HasStreams = !!(Flags & FILE_NAMED_STREAMS);
    if (HasEas)
      *HasEas = !!(Flags & FILE_SUPPORTS_EXTENDED_ATTRIBUTES);
  }
  return Ok;
}

static BOOLEAN LoadEaFunctions(void) {
  HMODULE Nt = GetModuleHandleW(L"ntdll.dll");
  if (!Nt)
    return FALSE;
  g_QueryEa = (OVL_QUERY_EA)GetProcAddress(Nt, "NtQueryEaFile");
  g_SetEa = (OVL_SET_EA)GetProcAddress(Nt, "NtSetEaFile");
  g_QueryInfo = (OVL_QUERY_INFO)GetProcAddress(Nt, "NtQueryInformationFile");
  g_QueryDirectory = (OVL_QUERY_DIRECTORY)GetProcAddress(Nt, "NtQueryDirectoryFile");
  g_NtCreate = (OVL_NT_CREATE)GetProcAddress(Nt, "NtCreateFile");
  g_UpcaseChar = (OVL_UPCASE_CHAR)GetProcAddress(Nt, "RtlUpcaseUnicodeChar");
  return g_QueryEa && g_SetEa && g_QueryInfo && g_NtCreate && g_UpcaseChar;
}

static DWORD GetLowerAttributes(PCWSTR Rel, PWSTR *Path) {
  PWSTR p = StrCat2(g_LowerRoot, Rel);
  DWORD Attr = p ? GetFileAttributesW(p) : INVALID_FILE_ATTRIBUTES;
  if (Attr != INVALID_FILE_ATTRIBUTES)
    *Path = p;
  else
    free(p);
  return Attr;
}

/* A lower file remains relevant for whiteouts, but never for enumeration.
   A lower directory symlink is not a directory to merge either. */
static BOOLEAN HasLowerDirectory(const OVL_DESC *Desc) {
  return (Desc->LowerAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
         FILE_ATTRIBUTE_DIRECTORY;
}

static BOOLEAN ReservedMetadataPath(PCWSTR Path) {
  for (PCWSTR P = Path; *P;) {
    if (*P == L'\\') { ++P; continue; }
    PCWSTR End = wcschr(P, L'\\');
    SIZE_T Count = End ? (SIZE_T)(End - P) : wcslen(P);
    if ((Count == ARRAYSIZE(WHITEOUT_DIR) - 1 &&
         _wcsnicmp(P, WHITEOUT_DIR, Count) == 0) ||
        (Count == ARRAYSIZE(COPY_STAGE_DIR) - 1 &&
         _wcsnicmp(P, COPY_STAGE_DIR, Count) == 0) ||
        (Count == ARRAYSIZE(ROOT_LINK_PREFIX) - 1 &&
         _wcsnicmp(P, ROOT_LINK_PREFIX, Count) == 0))
      return TRUE;
    if (!End)
      break;
    P = End + 1;
  }
  return FALSE;
}

static PWSTR WhiteoutPathOf(PCWSTR Rel) {
  PCWSTR Slash = wcsrchr(Rel, L'\\');
  SIZE_T ParentLen = Slash ? Slash - Rel : 0;
  PCWSTR Leaf = Slash ? Slash + 1 : Rel;
  SIZE_T RootLen = wcslen(g_UpperRoot);
  SIZE_T Skip = ParentLen && g_UpperRoot[RootLen - 1] == L'\\' && *Rel == L'\\';
  SIZE_T Total = RootLen + ParentLen + ARRAYSIZE(WHITEOUT_DIR) + wcslen(Leaf) + 2;
  PWSTR p = malloc(Total * sizeof(WCHAR));
  if (!p)
    return NULL;
  wcscpy_s(p, Total, g_UpperRoot);
  wcsncat_s(p, Total, Rel + Skip, ParentLen - Skip);
  if (p[wcslen(p) - 1] != L'\\')
    wcscat_s(p, Total, L"\\");
  wcscat_s(p, Total, WHITEOUT_DIR L"\\");
  wcscat_s(p, Total, Leaf);
  return p;
}

static NTSTATUS QueryWhiteout(PCWSTR Rel, BOOLEAN *Hidden) {
  PWSTR Path = WhiteoutPathOf(Rel);
  if (!Path)
    return STATUS_NO_MEMORY;
  DWORD Attr = GetFileAttributesW(Path);
  DWORD Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
  free(Path);
  *Hidden = Attr != INVALID_FILE_ATTRIBUTES;
  return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
}

/* A directory recreated in upper keeps its entry's whiteout. Upper
   names still win, but no backing lower entry below it is visible. */
static NTSTATUS QueryLowerHidden(PCWSTR Rel, BOOLEAN IncludeLeaf, BOOLEAN *Hidden) {
  *Hidden = FALSE;
  if (!*Rel || (Rel[0] == L'\\' && !Rel[1]))
    return STATUS_SUCCESS;
  PCWSTR First = wcschr(Rel + 1, L'\\');
  if (First) {
    PWSTR Copy = StrDup(Rel);
    if (!Copy)
      return STATUS_NO_MEMORY;
    NTSTATUS R = STATUS_SUCCESS;
    for (PWSTR End = Copy + (First - Rel); End && End[1]; End = wcschr(End + 1, L'\\')) {
      *End = 0;
      R = QueryWhiteout(Copy, Hidden);
      *End = L'\\';
      if (!NT_SUCCESS(R) || *Hidden)
        break;
    }
    free(Copy);
    if (!NT_SUCCESS(R) || *Hidden)
      return R;
  }
  return IncludeLeaf ? QueryWhiteout(Rel, Hidden) : STATUS_SUCCESS;
}

/* Only symlinks that stay within this virtual volume are resolved. */
static NTSTATUS GetLinkTarget(const REPARSE_DATA_BUFFER *Data, DWORD Bytes,
                              PCWSTR *Target, SIZE_T *Characters) {
  const DWORD Header = REPARSE_DATA_BUFFER_HEADER_SIZE;
  const DWORD Start = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
  if (Bytes < Header)
    return STATUS_IO_REPARSE_DATA_INVALID;
  if (Data->ReparseTag != IO_REPARSE_TAG_SYMLINK)
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  if (Bytes < Start || Data->ReparseDataLength != Bytes - Header ||
      Header + Data->ReparseDataLength < Start)
    return STATUS_IO_REPARSE_DATA_INVALID;
  DWORD Payload = Header + Data->ReparseDataLength - Start;
  DWORD Offset = Data->SymbolicLinkReparseBuffer.SubstituteNameOffset;
  DWORD Length = Data->SymbolicLinkReparseBuffer.SubstituteNameLength;
  DWORD PrintOffset = Data->SymbolicLinkReparseBuffer.PrintNameOffset;
  DWORD PrintLength = Data->SymbolicLinkReparseBuffer.PrintNameLength;
  if (!Length || (Offset | Length | PrintOffset | PrintLength) % sizeof(WCHAR) ||
      Offset + Length > Payload || PrintOffset + PrintLength > Payload)
    return STATUS_IO_REPARSE_DATA_INVALID;
  *Target = Data->SymbolicLinkReparseBuffer.PathBuffer + Offset / sizeof(WCHAR);
  *Characters = Length / sizeof(WCHAR);
  return STATUS_SUCCESS;
}

static SIZE_T LinkParentDepth(PCWSTR Name) {
  SIZE_T Depth = 0;
  for (PCWSTR P = Name; *P; ++P)
    if (*P == L'\\' && P != Name && P[-1] != L'\\')
      ++Depth;
  return Depth;
}

static NTSTATUS ValidateLinkPath(PCWSTR Target, SIZE_T Characters, SIZE_T Depth,
                                 BOOLEAN Rooted) {
  if (!Characters || *Target == L'\\')
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  PCWSTR End = Target + Characters;
  for (PCWSTR Part = Target; Part < End;) {
    PCWSTR Next = Part;
    while (Next < End && *Next != L'\\') {
      if (!*Next || *Next == L'/' || *Next == L':')
        return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
      ++Next;
    }
    SIZE_T Count = Next - Part;
    if (Count == 2 && Part[0] == L'.' && Part[1] == L'.') {
      if (Rooted || !Depth)
        return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
      --Depth;
    } else if (Count && !(Count == 1 && Part[0] == L'.')) {
      if (Next[-1] == L'.' || Next[-1] == L' ')
        return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
      if ((Count == ARRAYSIZE(WHITEOUT_DIR) - 1 && !_wcsnicmp(Part, WHITEOUT_DIR, Count)) ||
          (Count == ARRAYSIZE(COPY_STAGE_DIR) - 1 && !_wcsnicmp(Part, COPY_STAGE_DIR, Count)) ||
          (Count == ARRAYSIZE(ROOT_LINK_PREFIX) - 1 && !_wcsnicmp(Part, ROOT_LINK_PREFIX, Count)))
        return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
      ++Depth;
    }
    Part = Next < End ? Next + 1 : End;
  }
  return STATUS_SUCCESS;
}

#define ROOT_LINK_CHARS (ARRAYSIZE(ROOT_LINK_PREFIX) - 1)

static BOOLEAN IsStoredRootLink(PCWSTR Target, SIZE_T Characters) {
  return Characters > ROOT_LINK_CHARS + 1 &&
         !memcmp(Target, ROOT_LINK_PREFIX, ROOT_LINK_CHARS * sizeof(WCHAR)) &&
         Target[ROOT_LINK_CHARS] == L'\\';
}

static NTSTATUS ValidateStoredLink(PCWSTR Name, const REPARSE_DATA_BUFFER *Data,
                                   DWORD Bytes) {
  PCWSTR Target;
  SIZE_T Characters;
  NTSTATUS R = GetLinkTarget(Data, Bytes, &Target, &Characters);
  if (!NT_SUCCESS(R))
    return R;
  if (Data->SymbolicLinkReparseBuffer.Flags != SYMLINK_FLAG_RELATIVE)
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  if (IsStoredRootLink(Target, Characters))
    return ValidateLinkPath(Target + ROOT_LINK_CHARS + 1, Characters - ROOT_LINK_CHARS - 1, 0, TRUE);
  return ValidateLinkPath(Target, Characters, LinkParentDepth(Name), FALSE);
}

typedef union {
  REPARSE_DATA_BUFFER Data;
  BYTE Bytes[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
} LINK_BUFFER;

static NTSTATUS ValidateRawLink(const REPARSE_DATA_BUFFER *Data, DWORD Size) {
  if (Size < REPARSE_DATA_BUFFER_HEADER_SIZE)
    return STATUS_IO_REPARSE_DATA_INVALID;
  if (!SupportedRawTag(Data->ReparseTag))
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  DWORD Header = IsReparseTagMicrosoft(Data->ReparseTag) ?
                 REPARSE_DATA_BUFFER_HEADER_SIZE : OPAQUE_HEADER;
  if (Size < Header || Data->ReparseDataLength != Size - Header)
    return STATUS_IO_REPARSE_DATA_INVALID;
  if (IsVendorLinkTag(Data->ReparseTag) || Data->ReparseTag == IO_REPARSE_TAG_NFS)
    return STATUS_SUCCESS;
  if (Data->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
    PCWSTR Target;
    SIZE_T Characters;
    return GetLinkTarget(Data, Size, &Target, &Characters);
  }
  if (Data->ReparseTag != IO_REPARSE_TAG_MOUNT_POINT)
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  const DWORD Start = FIELD_OFFSET(REPARSE_DATA_BUFFER, MountPointReparseBuffer.PathBuffer);
  if (Size < Start)
    return STATUS_IO_REPARSE_DATA_INVALID;
  DWORD Offset = Data->MountPointReparseBuffer.SubstituteNameOffset;
  DWORD Length = Data->MountPointReparseBuffer.SubstituteNameLength;
  DWORD PrintOffset = Data->MountPointReparseBuffer.PrintNameOffset;
  DWORD PrintLength = Data->MountPointReparseBuffer.PrintNameLength;
  if (!Length || (Offset | Length | PrintOffset | PrintLength) % sizeof(WCHAR) ||
      Offset + Length > Size - Start || PrintOffset + PrintLength > Size - Start)
    return STATUS_IO_REPARSE_DATA_INVALID;
  return STATUS_SUCCESS;
}

static NTSTATUS WrapOpaqueLink(const REPARSE_DATA_BUFFER *Data, SIZE_T Size,
                               LINK_BUFFER *Storage, SIZE_T *StoredSize) {
  if (Size > sizeof Storage->Bytes - OPAQUE_HEADER)
    return STATUS_IO_REPARSE_DATA_INVALID;
  REPARSE_GUID_DATA_BUFFER *Wrapped = (PVOID)Storage;
  memset(Wrapped, 0, OPAQUE_HEADER);
  Wrapped->ReparseTag = Data->ReparseTag == IO_REPARSE_TAG_SYMLINK ? OPAQUE_SYMLINK_TAG :
      Data->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT ? OPAQUE_JUNCTION_TAG :
      Data->ReparseTag == IO_REPARSE_TAG_NFS ? OPAQUE_NFS_TAG : OPAQUE_GUID_TAG;
  Wrapped->ReparseDataLength = (USHORT)Size;
  Wrapped->ReparseGuid = g_OpaqueLinkGuid;
  memcpy(Storage->Bytes + OPAQUE_HEADER, Data, Size);
  *StoredSize = OPAQUE_HEADER + Size;
  return STATUS_SUCCESS;
}

/* Build a relative symlink without exposing the internal storage prefix. */
static NTSTATUS BuildLink(REPARSE_DATA_BUFFER *Buffer, SIZE_T *Size,
                          PCWSTR Prefix, SIZE_T PrefixLength, SIZE_T Parents,
                          PCWSTR Target, SIZE_T Characters) {
  const DWORD Start = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
  SIZE_T Length = PrefixLength + Parents * 3 + Characters;
  SIZE_T Total = Start + (Length + 1) * sizeof(WCHAR);
  if (Total > *Size || Total > MAXIMUM_REPARSE_DATA_BUFFER_SIZE)
    return STATUS_BUFFER_TOO_SMALL;
  memset(Buffer, 0, Start);
  Buffer->ReparseTag = IO_REPARSE_TAG_SYMLINK;
  Buffer->ReparseDataLength = (USHORT)(Total - REPARSE_DATA_BUFFER_HEADER_SIZE);
  Buffer->SymbolicLinkReparseBuffer.Flags = SYMLINK_FLAG_RELATIVE;
  Buffer->SymbolicLinkReparseBuffer.SubstituteNameLength =
      Buffer->SymbolicLinkReparseBuffer.PrintNameLength = (USHORT)(Length * sizeof(WCHAR));
  PWSTR Path = Buffer->SymbolicLinkReparseBuffer.PathBuffer;
  if (PrefixLength) {
    memcpy(Path, Prefix, PrefixLength * sizeof(WCHAR));
    Path += PrefixLength;
  }
  for (SIZE_T I = 0; I < Parents; ++I, Path += 3)
    memcpy(Path, L"..\\", 3 * sizeof(WCHAR));
  memcpy(Path, Target, Characters * sizeof(WCHAR));
  Path[Characters] = L'\0';
  *Size = Total;
  return STATUS_SUCCESS;
}

static NTSTATUS ReparseControl(HANDLE Handle, BOOLEAN Async, DWORD Code,
                                PVOID Input, DWORD InputSize, PVOID Output,
                                DWORD OutputSize, PDWORD Bytes) {
  OVERLAPPED Ov = {0};
  if (Async) {
    Ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!Ov.hEvent)
      return W32Err(GetLastError());
  }
  BOOL Ok = DeviceIoControl(Handle, Code, Input, InputSize, Output, OutputSize,
                            Bytes, Async ? &Ov : NULL);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  if (Error == ERROR_IO_PENDING) {
    Ok = GetOverlappedResult(Handle, &Ov, Bytes, TRUE);
    Error = Ok ? ERROR_SUCCESS : GetLastError();
  }
  if (Ov.hEvent)
    CloseHandle(Ov.hEvent);
  return Error == ERROR_MORE_DATA || Error == ERROR_INSUFFICIENT_BUFFER
             ? STATUS_BUFFER_TOO_SMALL : W32Err(Error);
}

static NTSTATUS ReadLinkObject(HANDLE Handle, PCWSTR Name, BOOLEAN Async,
                               LINK_BUFFER *Storage, SIZE_T *Size, PBOOLEAN Opaque) {
  DWORD Bytes = 0;
  NTSTATUS R = ReparseControl(Handle, Async, FSCTL_GET_REPARSE_POINT, NULL, 0,
                              Storage, sizeof *Storage, &Bytes);
  if (!NT_SUCCESS(R))
    return R;
  if (Bytes < REPARSE_DATA_BUFFER_HEADER_SIZE)
    return STATUS_IO_REPARSE_DATA_INVALID;
  DWORD Tag = Storage->Data.ReparseTag;
  *Opaque = IsOpaqueTag(Tag);
  if (*Opaque) {
    REPARSE_GUID_DATA_BUFFER *Wrapped = (PVOID)Storage;
    if (Bytes < OPAQUE_HEADER || Wrapped->ReparseDataLength != Bytes - OPAQUE_HEADER ||
        memcmp(&Wrapped->ReparseGuid, &g_OpaqueLinkGuid, sizeof(GUID)))
      return STATUS_IO_REPARSE_DATA_INVALID;
    Bytes -= OPAQUE_HEADER;
    memmove(Storage, Storage->Bytes + OPAQUE_HEADER, Bytes);
    if (Bytes < REPARSE_DATA_BUFFER_HEADER_SIZE ||
        (Tag == OPAQUE_GUID_TAG ? !IsVendorLinkTag(Storage->Data.ReparseTag)
                               : Storage->Data.ReparseTag != VisibleLinkTag(Tag)))
      return STATUS_IO_REPARSE_DATA_INVALID;
  }
  R = ValidateRawLink(&Storage->Data, Bytes);
  if (!NT_SUCCESS(R))
    return R;
  if (!*Opaque) {
    R = ValidateStoredLink(Name, &Storage->Data, Bytes);
    if (R == STATUS_IO_REPARSE_TAG_NOT_HANDLED)
      *Opaque = TRUE;
    else if (!NT_SUCCESS(R))
      return R;
  }
  *Size = Bytes;
  return STATUS_SUCCESS;
}

static DWORD VisibleGuidTag(HANDLE Handle, BOOLEAN Async) {
  LINK_BUFFER Data;
  SIZE_T Size;
  BOOLEAN Opaque;
  NTSTATUS R = ReadLinkObject(Handle, L"\\", Async, &Data, &Size, &Opaque);
  return NT_SUCCESS(R) && IsVendorLinkTag(Data.Data.ReparseTag)
      ? Data.Data.ReparseTag : OPAQUE_GUID_TAG;
}

static VOID ResolveDirectoryGuidTag(PCWSTR Path, FSP_FSCTL_FILE_INFO *Info) {
  if (Info->ReparseTag != OPAQUE_GUID_TAG || !Path)
    return;
  HANDLE H = OpenUnderlying(Path, TRUE, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            FILE_OPEN_REPARSE_POINT);
  if (H != INVALID_HANDLE_VALUE) {
    Info->ReparseTag = VisibleGuidTag(H, FALSE);
    CloseHandle(H);
  }
}

/* Return standard absolute links to the Windows reparse path. Never open
   their host targets ourselves under the filesystem process's identity. */
static BOOLEAN CanFollowHostLink(const REPARSE_DATA_BUFFER *Data, DWORD Size) {
  PCWSTR Target;
  SIZE_T Characters;
  if (Data->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
    if (Data->SymbolicLinkReparseBuffer.Flags != 0 ||
        !NT_SUCCESS(GetLinkTarget(Data, Size, &Target, &Characters)))
      return FALSE;
  } else if (Data->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) {
    Target = Data->MountPointReparseBuffer.PathBuffer +
        Data->MountPointReparseBuffer.SubstituteNameOffset / sizeof(WCHAR);
    Characters = Data->MountPointReparseBuffer.SubstituteNameLength / sizeof(WCHAR);
  } else
    return FALSE;
  if (Characters < 7 || wcsncmp(Target, L"\\??\\", 4))
    return FALSE;
  for (SIZE_T I = 4; I < Characters; ++I)
    if (!Target[I])
      return FALSE;
  WCHAR Drive = Target[4];
  return (((Drive >= L'A' && Drive <= L'Z') || (Drive >= L'a' && Drive <= L'z')) &&
          Target[5] == L':' && Target[6] == L'\\') ||
         (Characters > 8 && !_wcsnicmp(Target + 4, L"UNC\\", 4)) ||
         (Characters > 11 && !_wcsnicmp(Target + 4, L"Volume{", 7));
}

/* Present a portable relative spelling, computed from the link's current
   location, while keeping the stored target anchored to the virtual root. */
static NTSTATUS GetVisibleLink(HANDLE Handle, PCWSTR Name, BOOLEAN Async,
                               BOOLEAN Follow, PVOID Buffer, SIZE_T *Size) {
  LINK_BUFFER Stored;
  SIZE_T StoredSize = sizeof Stored;
  BOOLEAN Opaque;
  NTSTATUS R = ReadLinkObject(Handle, Name, Async, &Stored, &StoredSize, &Opaque);
  if (!NT_SUCCESS(R))
    return R;
  if (Opaque) {
    if (Follow && !CanFollowHostLink(&Stored.Data, (DWORD)StoredSize)) {
      if (!IsVendorLinkTag(Stored.Data.ReparseTag) && Stored.Data.ReparseTag != IO_REPARSE_TAG_NFS)
        return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
      /* Skip the original tag's handler. A private tag produces Windows'
         ordinary "cannot access file" result for this data-only record. */
      if (*Size < OPAQUE_HEADER)
        return STATUS_BUFFER_TOO_SMALL;
      REPARSE_GUID_DATA_BUFFER *Blocked = Buffer;
      memset(Blocked, 0, OPAQUE_HEADER);
      Blocked->ReparseTag = OPAQUE_GUID_TAG;
      Blocked->ReparseGuid = g_OpaqueLinkGuid;
      *Size = OPAQUE_HEADER;
      return STATUS_SUCCESS;
    }
  } else {
    PCWSTR Target;
    SIZE_T Characters;
    R = GetLinkTarget(&Stored.Data, (DWORD)StoredSize, &Target, &Characters);
    if (!NT_SUCCESS(R))
      return R;
    if (IsStoredRootLink(Target, Characters))
      return BuildLink(Buffer, Size, NULL, 0, LinkParentDepth(Name),
                       Target + ROOT_LINK_CHARS + 1, Characters - ROOT_LINK_CHARS - 1);
  }
  if (StoredSize > *Size)
    return STATUS_BUFFER_TOO_SMALL;
  memcpy(Buffer, &Stored, StoredSize);
  *Size = StoredSize;
  return STATUS_SUCCESS;
}

/* Query a single component after its ancestors have been checked. */
static NTSTATUS GetRelativeLinkByName(FSP_FILE_SYSTEM *Fs, PVOID Context,
                                      PWSTR Name, BOOLEAN IsDirectory,
                                      PVOID Buffer, SIZE_T *Size) {
  (void)Fs;
  (void)Context;
  if (!*Name || (Name[0] == L'\\' && !Name[1]))
    return STATUS_NOT_A_REPARSE_POINT;
  if (ReservedMetadataPath(Name))
    return STATUS_OBJECT_NAME_NOT_FOUND;
  PWSTR Path = StrCat2(g_UpperRoot, Name);
  if (!Path)
    return STATUS_NO_MEMORY;
  DWORD Attr = GetFileAttributesW(Path);
  DWORD Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
  if (MissingPath(Error)) {
    DWORD UpperError = Error;
    free(Path);
    BOOLEAN Hidden;
    NTSTATUS R = QueryLowerHidden(Name, TRUE, &Hidden);
    if (!NT_SUCCESS(R) || Hidden)
      return Hidden ? STATUS_OBJECT_NAME_NOT_FOUND : R;
    Path = StrCat2(g_LowerRoot, Name);
    if (!Path)
      return STATUS_NO_MEMORY;
    Attr = GetFileAttributesW(Path);
    Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    /* A missing lower parent does not make a known upper parent disappear. */
    if (Error == ERROR_PATH_NOT_FOUND && UpperError == ERROR_FILE_NOT_FOUND)
      Error = ERROR_FILE_NOT_FOUND;
  }
  if (Error != ERROR_SUCCESS || !(Attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
    free(Path);
    if (Error != ERROR_SUCCESS)
      return W32Err(Error);
    /* A visible upper file wins even when lower has a directory here. */
    return IsDirectory && !(Attr & FILE_ATTRIBUTE_DIRECTORY) ?
        STATUS_NOT_A_DIRECTORY : STATUS_NOT_A_REPARSE_POINT;
  }

  HANDLE H = OpenUnderlying(Path, TRUE, SYNCHRONIZE, FILE_OPEN_REPARSE_POINT);
  Error = H == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  free(Path);
  if (Error != ERROR_SUCCESS)
    return W32Err(Error);
  union {
    REPARSE_DATA_BUFFER Data;
    BYTE Bytes[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
  } Scratch;
  SIZE_T ScratchSize = sizeof Scratch;
  NTSTATUS R = GetVisibleLink(H, Name, FALSE, TRUE, Buffer ? Buffer : &Scratch,
                                 Buffer ? Size : &ScratchSize);
  CloseHandle(H);
  return R;
}

static NTSTATUS OvlResolveReparsePoints(FSP_FILE_SYSTEM *Fs, PWSTR Name,
                                        UINT32 Index, BOOLEAN ResolveLast,
                                        PIO_STATUS_BLOCK IoStatus, PVOID Buffer, SIZE_T *Size) {
  return FspFileSystemResolveReparsePoints(Fs, GetRelativeLinkByName, NULL,
                                           Name, Index, ResolveLast, IoStatus, Buffer, Size);
}

/* WinFsp checks the final component from its own attributes. Check any
   interior components before letting a backing open follow them. */
static NTSTATUS CheckLinkParents(FSP_FILE_SYSTEM *Fs, PCWSTR Name, PUINT32 Index) {
  PCWSTR First = *Name ? wcschr(Name + 1, L'\\') : NULL;
  if (!First)
    return STATUS_SUCCESS;
  PWSTR Copy = StrDup(Name);
  if (!Copy)
    return STATUS_NO_MEMORY;
  NTSTATUS R = STATUS_SUCCESS;
  PWSTR Part = Copy + (*Copy == L'\\');
  for (PWSTR End = Copy + (First - Name); End && End[1];
       Part = End + 1, End = wcschr(Part, L'\\')) {
    *End = 0;
    R = GetRelativeLinkByName(Fs, NULL, Copy, TRUE, NULL, NULL);
    *End = L'\\';
    if (R == STATUS_NOT_A_REPARSE_POINT) {
      R = STATUS_SUCCESS;
      continue;
    }
    if (R == STATUS_NOT_A_DIRECTORY || R == STATUS_OBJECT_NAME_NOT_FOUND) {
      R = STATUS_OBJECT_PATH_NOT_FOUND;
      break;
    }
    if (NT_SUCCESS(R)) {
      if (Index)
        *Index = (UINT32)(Part - Copy);
      R = STATUS_REPARSE;
    }
    break;
  }
  free(Copy);
  return R;
}

static NTSTATUS OvlGetReparsePoint(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                   PWSTR Name, PVOID Buffer, SIZE_T *Size) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  return GetVisibleLink(Desc->Handle, Name, !(Desc->GrantedAccess & SYNCHRONIZE),
                          FALSE, Buffer, Size);
}

/* 在合并视图 (upper 优先，其次 lower) 中查找文件属性 */
static NTSTATUS QueryPathAttributes(PCWSTR Path, PDWORD Attr) {
  *Attr = GetFileAttributesW(Path);
  DWORD Error = *Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
  return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
}

/* Another open descriptor may predate a change to the reparse data. */
static NTSTATUS QueryLinkState(const OVL_DESC *Desc, PBOOLEAN Link) {
  *Link = Desc->IsLink;
  if (!Desc->UpperExists || !Desc->RelName || !Desc->RelName[0] ||
      (Desc->RelName[0] == L'\\' && !Desc->RelName[1]))
    return STATUS_SUCCESS;
  DWORD Attr;
  NTSTATUS R = QueryPathAttributes(Desc->UpperPath, &Attr);
  if (NT_SUCCESS(R)) {
    if (Attr == INVALID_FILE_ATTRIBUTES)
      return STATUS_OBJECT_NAME_NOT_FOUND;
    *Link = !!(Attr & FILE_ATTRIBUTE_REPARSE_POINT);
  }
  return R;
}

static NTSTATUS GetBackingAttributes(PCWSTR Root, PCWSTR Rel,
                                         PDWORD Attr, PWSTR *FoundPath) {
  PWSTR Path = StrCat2(Root, Rel);
  if (!Path)
    return STATUS_NO_MEMORY;
  NTSTATUS R = QueryPathAttributes(Path, Attr);
  if (NT_SUCCESS(R) && *Attr != INVALID_FILE_ATTRIBUTES && FoundPath)
    *FoundPath = Path;
  else
    free(Path);
  return R;
}

/* An absent or hidden name has INVALID_FILE_ATTRIBUTES, not an error. */
static NTSTATUS MergedLookup(PCWSTR Rel, PDWORD Attr) {
  NTSTATUS R = GetBackingAttributes(g_UpperRoot, Rel, Attr, NULL);
  if (!NT_SUCCESS(R) || *Attr != INVALID_FILE_ATTRIBUTES)
    return R;

  BOOLEAN Hidden;
  R = QueryLowerHidden(Rel, TRUE, &Hidden);
  return !NT_SUCCESS(R) || Hidden ? R : GetBackingAttributes(g_LowerRoot, Rel, Attr, NULL);
}

/* ------------------------------------------------------------------ */
/* upper 父目录惰性 copy-up                                           */
/* ------------------------------------------------------------------ */

/* Read the lower directory before creating its upper counterpart. */
static NTSTATUS CreateBackingFile(PCWSTR Path, UINT32 Options, UINT32 Access,
                                  UINT32 Attr, PSECURITY_DESCRIPTOR Sd, UINT64 Size,
                                  PVOID Ea, ULONG EaLength, ULONG Share, PHANDLE Handle);

static NTSTATUS StageDirectoryMetadata(HANDLE Source, PCWSTR Lower, PCWSTR Upper,
                                      SECURITY_ATTRIBUTES *Sa, FILE_BASIC_INFO *Basic,
                                      PBOOLEAN Handled);

static NTSTATUS CheckUpperDirectoryCollision(PCWSTR Upper) {
  DWORD Attr = GetFileAttributesW(Upper);
  if (Attr == INVALID_FILE_ATTRIBUTES)
    return W32Err(GetLastError());
  if (Attr & FILE_ATTRIBUTE_REPARSE_POINT)
    return STATUS_NOT_SUPPORTED;
  return (Attr & FILE_ATTRIBUTE_DIRECTORY) ? STATUS_SUCCESS : STATUS_OBJECT_PATH_NOT_FOUND;
}

static NTSTATUS CopyUpperDirectory(PCWSTR Lower, DWORD LowerAttr, PCWSTR Upper) {
  HANDLE Sh = CreateFileW(Lower, FILE_READ_ATTRIBUTES | (g_LowerHasEas ? FILE_READ_EA : 0),
                          OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (Sh == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  FILETIME C, A, W;
  if (!GetFileTime(Sh, &C, &A, &W)) {
    NTSTATUS R = W32Err(GetLastError());
    CloseHandle(Sh);
    return R;
  }
  FILE_BASIC_INFO Basic = {0};
  Basic.FileAttributes = LowerAttr & (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
      FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE);
  if (!Basic.FileAttributes)
    Basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  Basic.CreationTime.QuadPart = ((UINT64)C.dwHighDateTime << 32) | C.dwLowDateTime;
  Basic.LastAccessTime.QuadPart = ((UINT64)A.dwHighDateTime << 32) | A.dwLowDateTime;
  Basic.LastWriteTime.QuadPart = ((UINT64)W.dwHighDateTime << 32) | W.dwLowDateTime;

  SECURITY_DESCRIPTOR Sd;
  PVOID Backing;
  NTSTATUS R = GetCopySecurity(Lower, &Sd, &Backing);
  if (!NT_SUCCESS(R)) {
    CloseHandle(Sh);
    return R;
  }
  SECURITY_ATTRIBUTES Sa = {sizeof Sa, &Sd, FALSE};
  BOOLEAN Handled = FALSE;
  if (g_LowerHasStreams || g_LowerHasEas)
    R = StageDirectoryMetadata(Sh, Lower, Upper, &Sa, &Basic, &Handled);
  CloseHandle(Sh);
  if (Handled || !NT_SUCCESS(R)) {
    free(Backing);
    return R;
  }

  BOOL Ok = CreateDirectoryW(Upper, &Sa);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  free(Backing);
  if (!Ok)
    return (Error == ERROR_ALREADY_EXISTS || Error == ERROR_FILE_EXISTS)
        ? CheckUpperDirectoryCollision(Upper) : W32Err(Error);

  /* Keep metadata writes best effort for restrictive backing directory ACLs. */
  HANDLE Dh = CreateFileW(Upper, FILE_WRITE_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (Dh != INVALID_HANDLE_VALUE) {
    SetFileInformationByHandle(Dh, FileBasicInfo, &Basic, sizeof Basic);
    CloseHandle(Dh);
  }
  return STATUS_SUCCESS;
}

/* 确保 upper 层存在指定的目录，若不存在则从 lower 层 copy-up */
static NTSTATUS EnsureUpperDir(PCWSTR Rel) {
  PWSTR Upper = StrCat2(g_UpperRoot, Rel);
  if (!Upper)
    return STATUS_NO_MEMORY;
  DWORD Attr;
  NTSTATUS R = QueryPathAttributes(Upper, &Attr);
  if (!NT_SUCCESS(R) || Attr != INVALID_FILE_ATTRIBUTES) {
    free(Upper);
    if (!NT_SUCCESS(R))
      return R;
    if (Attr & FILE_ATTRIBUTE_REPARSE_POINT)
      return STATUS_NOT_SUPPORTED;
    return (Attr & FILE_ATTRIBUTE_DIRECTORY) ? STATUS_SUCCESS : STATUS_OBJECT_PATH_NOT_FOUND;
  }
  BOOLEAN Hidden;
  R = QueryLowerHidden(Rel, TRUE, &Hidden);
  if (!NT_SUCCESS(R) || Hidden) {
    free(Upper);
    return NT_SUCCESS(R) ? STATUS_OBJECT_PATH_NOT_FOUND : R;
  }
  PWSTR Lower = StrCat2(g_LowerRoot, Rel);
  DWORD LowerAttr;
  R = Lower ? QueryPathAttributes(Lower, &LowerAttr) : STATUS_NO_MEMORY;
  if (!NT_SUCCESS(R) || LowerAttr == INVALID_FILE_ATTRIBUTES) {
    free(Upper);
    free(Lower);
    return NT_SUCCESS(R) ? STATUS_OBJECT_PATH_NOT_FOUND : R;
  }
  R = (LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT) ? STATUS_NOT_SUPPORTED :
      !(LowerAttr & FILE_ATTRIBUTE_DIRECTORY) ? STATUS_OBJECT_PATH_NOT_FOUND :
      CopyUpperDirectory(Lower, LowerAttr, Upper);
  free(Upper);
  free(Lower);
  return R;
}

/* 确保 upper 层存在指定路径的所有父目录 */
static NTSTATUS EnsureUpperParents(PCWSTR Rel) {
  PWSTR p = StrDup(Rel);
  if (!p)
    return STATUS_NO_MEMORY;
  NTSTATUS R = STATUS_SUCCESS;
  for (PWSTR s = p + 1; *s; s++) {
    if (*s == L'\\') {
      *s = 0;
      R = EnsureUpperDir(p);
      *s = L'\\';
      if (!NT_SUCCESS(R))
        break;
    }
  }
  free(p);
  return R;
}

/* ------------------------------------------------------------------ */
/* copy-up 引擎 (同路径并发去重)                                      */
/* ------------------------------------------------------------------ */

/* Rename on the backing volume without replacing an existing entry. */
static NTSTATUS RenameUpperHandle(HANDLE Handle, PCWSTR NewPath, BOOL ReplaceIfExists) {
  DWORD NameBytes = (DWORD)(wcslen(NewPath) * sizeof(WCHAR));
  DWORD Size = FIELD_OFFSET(FILE_RENAME_INFO, FileName) + NameBytes + sizeof(WCHAR);
  FILE_RENAME_INFO *Info = calloc(1, Size);
  if (!Info)
    return STATUS_NO_MEMORY;
  Info->ReplaceIfExists = ReplaceIfExists;
  Info->FileNameLength = NameBytes;
  memcpy(Info->FileName, NewPath, NameBytes);
  BOOL Ok = SetFileInformationByHandle(Handle, FileRenameInfo, Info, Size);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  free(Info);
  return W32Err(Error);
}

static BOOLEAN RemoveEmptyUpperDirectory(PCWSTR DirPath);

static BOOLEAN IsStageName(PCWSTR Name, PCWSTR Suffix) {
  if (wcslen(Name) != 38 || wcscmp(Name + 34, Suffix) != 0)
    return FALSE;
  for (SIZE_T i = 0; i < 34; ++i) {
    WCHAR C = Name[i];
    if (i == 8 || i == 25) {
      if (C != L'-')
        return FALSE;
    } else if (!((C >= L'0' && C <= L'9') || (C >= L'a' && C <= L'f'))) {
      return FALSE;
    }
  }
  return TRUE;
}

static VOID DiscardLinkStage(HANDLE Stage);

/* A published link keeps the original caller's sharing semantics. While it is
   staged, its handle has DELETE access, so recovery must deny DELETE sharing
   when it opens a candidate. Never follow the link or remove it by pathname. */
static VOID CleanLinkStage(PCWSTR Path) {
  HANDLE H = CreateFileW(Path, DELETE | FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return;
  FILE_ATTRIBUTE_TAG_INFO Tag;
  if (GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Tag, sizeof Tag) &&
      (!(Tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
       Tag.ReparseTag == IO_REPARSE_TAG_SYMLINK || IsOpaqueTag(Tag.ReparseTag)))
    DiscardLinkStage(H);
  else
    CloseHandle(H);
}

/* Reclaim closed stages without deleting copies still holding their handles. */
static VOID CleanCopyStages(VOID) {
  PWSTR Dir = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR);
  if (!Dir)
    return;
  DWORD Attr = GetFileAttributesW(Dir);
  if (Attr != INVALID_FILE_ATTRIBUTES &&
      (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY) {
    PWSTR Pattern = StrCat2(Dir, L"\\*");
    if (Pattern) {
      WIN32_FIND_DATAW Data;
      HANDLE Find = FindFirstFileExW(Pattern, FindExInfoBasic, &Data,
                                    FindExSearchNameMatch, NULL, 0);
      if (Find != INVALID_HANDLE_VALUE) {
        do {
          BOOLEAN Directory = (Data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
          BOOLEAN LinkStage = IsStageName(Data.cFileName, L".lnk");
          if (LinkStage ? ((Data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                           !IsOpaqueTag(Data.dwReserved0) &&
                           Data.dwReserved0 != IO_REPARSE_TAG_SYMLINK)
                        : ((Data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                           !IsStageName(Data.cFileName, Directory ? L".dir" : L".tmp")))
            continue;
          PWSTR Path = StrCat3(Dir, L"\\", Data.cFileName);
          if (Path) {
            if (LinkStage)
              CleanLinkStage(Path);
            else if (Directory)
              RemoveEmptyUpperDirectory(Path);
            else
              DeleteFileW(Path);
            free(Path);
          }
        } while (FindNextFileW(Find, &Data));
        FindClose(Find);
      }
      free(Pattern);
    }
  }
  free(Dir);
}

/* Stage entries on the upper volume, outside the merged namespace. */
static NTSTATUS EnsureStageDirectory(PWSTR *PDir) {
  PWSTR Dir = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR);
  if (!Dir)
    return STATUS_NO_MEMORY;

  if (!CreateDirectoryW(Dir, NULL)) {
    DWORD Error = GetLastError();
    /* Backing filesystems can report either spelling of a name collision. */
    if (Error != ERROR_ALREADY_EXISTS && Error != ERROR_FILE_EXISTS) {
      free(Dir);
      return W32Err(Error);
    }
  }
  DWORD Attr = GetFileAttributesW(Dir);
  if (Attr == INVALID_FILE_ATTRIBUTES) {
    NTSTATUS R = W32Err(GetLastError());
    free(Dir);
    return R;
  }
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
    free(Dir);
    return STATUS_INVALID_PARAMETER;
  }

  *PDir = Dir;
  return STATUS_SUCCESS;
}

static PWSTR NewStagePath(PCWSTR Dir, PCWSTR Suffix) {
  FILETIME Time;
  GetSystemTimeAsFileTime(&Time);
  WCHAR Name[64];
  swprintf_s(Name, ARRAYSIZE(Name), L"%08lx-%08lx%08lx-%08lx%ls", GetCurrentProcessId(),
             Time.dwHighDateTime, Time.dwLowDateTime, (DWORD)InterlockedIncrement(&g_CopyStageSequence), Suffix);
  return StrCat3(Dir, L"\\", Name);
}

static NTSTATUS CreateCopyStage(SECURITY_ATTRIBUTES *Sa, HANDLE *PHandle,
                                PWSTR *PStagePath) {
  PWSTR Dir;
  NTSTATUS R = EnsureStageDirectory(&Dir);
  if (!NT_SUCCESS(R))
    return R;

  DWORD Error = ERROR_FILE_EXISTS;
  for (int i = 0; i < 16; ++i) {
    PWSTR Path = NewStagePath(Dir, L".tmp");
    if (!Path) {
      Error = ERROR_NOT_ENOUGH_MEMORY;
      break;
    }
    HANDLE H = CreateFileW(Path, GENERIC_WRITE | DELETE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, Sa,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    Error = H == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    if (H != INVALID_HANDLE_VALUE) {
      *PHandle = H;
      *PStagePath = Path;
      break;
    }
    free(Path);
    if (Error != ERROR_FILE_EXISTS && Error != ERROR_ALREADY_EXISTS)
      break;
  }
  free(Dir);
  return W32Err(Error);
}

static VOID DiscardLinkStage(HANDLE Stage) {
  FILE_DISPOSITION_INFO Disposition = {TRUE};
  SetFileInformationByHandle(Stage, FileDispositionInfo, &Disposition, sizeof Disposition);
  CloseHandle(Stage);
}

static BOOL SameOpenedObject(const OVL_DESC *Desc, HANDLE H, BOOLEAN Link);
static NTSTATUS QueryBackingEas(HANDLE Source, PVOID Buffer, ULONG Capacity, PULONG Length);
static NTSTATUS SetBackingEas(HANDLE Stage, PVOID Buffer, ULONG Length);

static NTSTATUS ReadLowerLinkEas(const OVL_DESC *Desc, PVOID *Eas, PULONG Length) {
  *Eas = NULL;
  *Length = 0;
  if (!g_LowerHasEas)
    return STATUS_SUCCESS;
  HANDLE H = OpenUnderlying(Desc->LowerPath, Desc->IsDirectory, FILE_READ_EA | SYNCHRONIZE,
                            FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = STATUS_FILE_DELETED;
  if (SameOpenedObject(Desc, H, TRUE)) {
    *Eas = malloc(OVL_EA_CAPACITY);
    R = *Eas ? QueryBackingEas(H, *Eas, OVL_EA_CAPACITY, Length) : STATUS_NO_MEMORY;
  }
  CloseHandle(H);
  return R;
}

static NTSTATUS CopyLinkStreams(HANDLE Source, PCWSTR Src, PCWSTR Stage);

static NTSTATUS StageLowerLink(const OVL_DESC *Desc, PVOID Data, DWORD Size,
                                HANDLE *Stage) {
  FILE_BASIC_INFO Basic;
  if (!GetFileInformationByHandleEx(Desc->Handle, FileBasicInfo, &Basic, sizeof Basic))
    return W32Err(GetLastError());
  Basic.ChangeTime.QuadPart = 0;
  Basic.FileAttributes &= FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
      FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE;
  if (!Basic.FileAttributes)
    Basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;

  SECURITY_DESCRIPTOR Sd;
  PVOID Backing;
  NTSTATUS R = GetCopySecurity(Desc->LowerPath, &Sd, &Backing);
  if (!NT_SUCCESS(R))
    return R;
  SECURITY_ATTRIBUTES Sa = {sizeof Sa, &Sd, FALSE};
  PWSTR Dir;
  R = EnsureStageDirectory(&Dir);
  if (!NT_SUCCESS(R)) {
    free(Backing);
    return R;
  }

  PVOID Eas;
  ULONG EaLength;
  R = ReadLowerLinkEas(Desc, &Eas, &EaLength);
  if (!NT_SUCCESS(R)) {
    free(Eas);
    free(Dir);
    free(Backing);
    return R;
  }
  HANDLE H = INVALID_HANDLE_VALUE;
  PWSTR StagePath = NULL;
  DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT |
      ((Desc->GrantedAccess & SYNCHRONIZE) ? 0 : FILE_FLAG_OVERLAPPED);
  DWORD Access = Desc->GrantedAccess | FILE_WRITE_ATTRIBUTES | DELETE |
      (EaLength ? FILE_WRITE_EA : 0);
  for (int i = 0; i < 16; ++i) {
    PWSTR Path = NewStagePath(Dir, L".lnk");
    if (!Path) {
      R = STATUS_NO_MEMORY;
      break;
    }
    if (Desc->IsDirectory) {
      R = CreateBackingFile(Path, FILE_DIRECTORY_FILE, Access, FILE_ATTRIBUTE_NORMAL,
                            &Sd, 0, NULL, 0, OVL_SHARE, &H);
    } else {
      H = CreateFileW(Path, Access, OVL_SHARE, &Sa, CREATE_NEW, Flags, NULL);
      R = H == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
    }
    if (NT_SUCCESS(R)) {
      StagePath = Path;
      break;
    }
    free(Path);
    if (R != STATUS_OBJECT_NAME_COLLISION)
      break;
  }
  free(Dir);
  free(Backing);
  if (!NT_SUCCESS(R)) {
    free(Eas);
    return R;
  }

  /* Copy streams while the destination is still an ordinary staged entry. */
  R = CopyLinkStreams(Desc->Handle, Desc->LowerPath, StagePath);
  free(StagePath);

  /* MemFS applies FileBasicInfo attributes literally. Set them before
     installing the tag so FILE_ATTRIBUTE_REPARSE_POINT is not cleared. */
  DWORD Bytes = 0;
  if (NT_SUCCESS(R) && !SetFileInformationByHandle(H, FileBasicInfo, &Basic, sizeof Basic))
    R = W32Err(GetLastError());
  if (NT_SUCCESS(R))
    R = ReparseControl(H, !(Desc->GrantedAccess & SYNCHRONIZE), FSCTL_SET_REPARSE_POINT,
                       Data, Size, NULL, 0, &Bytes);
  /* Apply link EAs after the reparse tag and before publishing the name. */
  if (NT_SUCCESS(R) && EaLength)
    R = SetBackingEas(H, Eas, EaLength);
  free(Eas);
  if (NT_SUCCESS(R))
    *Stage = H;
  else
    DiscardLinkStage(H);
  return R;
}

/* A negative length copies to EOF; a range must supply every requested byte. */
static NTSTATUS CopyBytes(HANDLE Src, HANDLE Dst, PVOID Buffer, LONGLONG Length) {
  while (Length) {
    DWORD Wanted = Length > 0 && Length < COPY_BUF_SIZE ? (DWORD)Length : COPY_BUF_SIZE;
    DWORD Got;
    if (!ReadFile(Src, Buffer, Wanted, &Got, NULL))
      return W32Err(GetLastError());
    if (!Got)
      return Length < 0 ? STATUS_SUCCESS : STATUS_END_OF_FILE;
    if (Length > 0)
      Length -= Got;
    PUINT8 Next = Buffer;
    while (Got) {
      DWORD Written;
      if (!WriteFile(Dst, Next, Got, &Written, NULL))
        return W32Err(GetLastError());
      if (!Written || Written > Got)
        return STATUS_UNEXPECTED_IO_ERROR;
      Got -= Written;
      Next += Written;
    }
  }
  return STATUS_SUCCESS;
}

static NTSTATUS CopyStreamBytes(HANDLE Src, HANDLE Dst, PVOID Buffer) {
  return CopyBytes(Src, Dst, Buffer, -1);
}

static BOOL SparseControlUnsupported(DWORD Error) {
  return Error == ERROR_INVALID_FUNCTION || Error == ERROR_NOT_SUPPORTED;
}

/* This runs only for an existing sparse data stream. If either backing
   filesystem lacks sparse support, preserve the data through the dense path. */
static NTSTATUS CopySparseBytes(HANDLE Src, HANDLE Dst, PVOID Buffer) {
  LARGE_INTEGER Size;
  if (!GetFileSizeEx(Src, &Size))
    return W32Err(GetLastError());

  FILE_ALLOCATED_RANGE_BUFFER Ranges[64];
  LONGLONG Cursor = 0;
  BOOL Sparse = FALSE;
  do {
    FILE_ALLOCATED_RANGE_BUFFER Query;
    Query.FileOffset.QuadPart = Cursor;
    Query.Length.QuadPart = Size.QuadPart - Cursor;
    DWORD Bytes = 0;
    DWORD Error = ERROR_SUCCESS;
    if (Query.Length.QuadPart &&
        !DeviceIoControl(Src, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                         Ranges, sizeof Ranges, &Bytes, NULL))
      Error = GetLastError();
    if (Error != ERROR_SUCCESS && Error != ERROR_MORE_DATA)
      return !Sparse && SparseControlUnsupported(Error) ?
             CopyStreamBytes(Src, Dst, Buffer) : W32Err(Error);
    if (Bytes > sizeof Ranges || Bytes % sizeof Ranges[0] ||
        (Error == ERROR_MORE_DATA && !Bytes))
      return STATUS_UNEXPECTED_IO_ERROR;

    if (!Sparse) {
      DWORD Ignored;
      if (!DeviceIoControl(Dst, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &Ignored, NULL)) {
        DWORD SetError = GetLastError();
        return SparseControlUnsupported(SetError) ?
               CopyStreamBytes(Src, Dst, Buffer) : W32Err(SetError);
      }
      Sparse = TRUE;
    }
    for (DWORD I = 0; I < Bytes / sizeof Ranges[0]; ++I) {
      LARGE_INTEGER Start = Ranges[I].FileOffset;
      LONGLONG Length = Ranges[I].Length.QuadPart;
      if (Start.QuadPart < Cursor || Start.QuadPart >= Size.QuadPart || Length <= 0)
        return STATUS_UNEXPECTED_IO_ERROR;
      if (Length > Size.QuadPart - Start.QuadPart)
        Length = Size.QuadPart - Start.QuadPart;
      if (!SetFilePointerEx(Src, Start, NULL, FILE_BEGIN) ||
          !SetFilePointerEx(Dst, Start, NULL, FILE_BEGIN))
        return W32Err(GetLastError());
      NTSTATUS R = CopyBytes(Src, Dst, Buffer, Length);
      if (!NT_SUCCESS(R))
        return R;
      Cursor = Start.QuadPart + Length;
    }
    if (Error != ERROR_MORE_DATA)
      break;
  } while (Cursor < Size.QuadPart);

  FILE_END_OF_FILE_INFO Eof = {Size};
  return SetFileInformationByHandle(Dst, FileEndOfFileInfo, &Eof, sizeof Eof) ?
         STATUS_SUCCESS : W32Err(GetLastError());
}

/* Only copy a native named $DATA stream of the still-open source object. */
static NTSTATUS CopyNamedStream(PCWSTR Src, PCWSTR Stage, PCWSTR Stream,
                                const BY_HANDLE_FILE_INFORMATION *Source, PVOID Buffer, BOOLEAN Link) {
  PCWSTR Suffix = Stream[0] == L':' ? wcschr(Stream + 1, L':') : NULL;
  if (!Suffix || Suffix == Stream + 1 || _wcsicmp(Suffix, L":$DATA"))
    return STATUS_IO_DEVICE_ERROR;
  for (PCWSTR P = Stream + 1; P < Suffix; ++P)
    if (*P == L'\\' || *P == L'/')
      return STATUS_IO_DEVICE_ERROR;

  PWSTR From = StrCat2(Src, Stream);
  PWSTR To = StrCat2(Stage, Stream);
  if (!From || !To) {
    free(From);
    free(To);
    return STATUS_NO_MEMORY;
  }

  HANDLE In = CreateFileW(From, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN |
                           (Link ? FILE_FLAG_BACKUP_SEMANTICS : 0), NULL);
  NTSTATUS R = In == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
  if (NT_SUCCESS(R)) {
    BY_HANDLE_FILE_INFORMATION Info;
    if (!GetFileInformationByHandle(In, &Info))
      R = W32Err(GetLastError());
    else if (Info.dwVolumeSerialNumber != Source->dwVolumeSerialNumber ||
             Info.nFileIndexHigh != Source->nFileIndexHigh ||
             Info.nFileIndexLow != Source->nFileIndexLow ||
             (!Link && (Info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)))
      R = STATUS_SHARING_VIOLATION;
    if (NT_SUCCESS(R)) {
      HANDLE Out = CreateFileW(To, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                               Link ? (FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS)
                                    : FILE_ATTRIBUTE_NORMAL, NULL);
      if (Out == INVALID_HANDLE_VALUE)
        R = W32Err(GetLastError());
      else {
        R = Info.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE ?
            CopySparseBytes(In, Out, Buffer) : CopyStreamBytes(In, Out, Buffer);
        CloseHandle(Out);
      }
    }
    CloseHandle(In);
  }
  free(From);
  free(To);
  return R;
}

/* Query the stream inventory on the same opened backing object. */
static NTSTATUS QueryBackingStreams(HANDLE Handle, PVOID *PList, PDWORD PCapacity) {
  *PList = NULL;
  *PCapacity = 0;
  PVOID List = NULL;
  for (DWORD Capacity = 4096;; Capacity *= 2) {
    PVOID NewList = realloc(List, Capacity);
    if (!NewList) {
      free(List);
      return STATUS_NO_MEMORY;
    }
    List = NewList;
    memset(List, 0, sizeof(FILE_STREAM_INFO));
    if (GetFileInformationByHandleEx(Handle, FileStreamInfo, List, Capacity)) {
      const FILE_STREAM_INFO *First = List;
      if (!First->StreamNameLength && !First->NextEntryOffset) {
        free(List);
        return STATUS_SUCCESS;
      }
      *PList = List;
      *PCapacity = Capacity;
      return STATUS_SUCCESS;
    }
    DWORD Error = GetLastError();
    if (Error == ERROR_HANDLE_EOF || Error == ERROR_NO_MORE_FILES) {
      free(List);
      return STATUS_SUCCESS;
    }
    if ((Error != ERROR_MORE_DATA && Error != ERROR_INSUFFICIENT_BUFFER) || Capacity > MAXDWORD / 2) {
      free(List);
      return W32Err(Error);
    }
  }
}

static NTSTATUS CopyStreamList(HANDLE SourceHandle, PCWSTR Src, PCWSTR Stage,
                              PVOID Buffer, const void *List, DWORD Capacity, BOOLEAN Link) {
  NTSTATUS R = STATUS_SUCCESS;
  BY_HANDLE_FILE_INFORMATION Source;
  BOOLEAN HaveIdentity = FALSE;
  const DWORD Header = FIELD_OFFSET(FILE_STREAM_INFO, StreamName);
  for (DWORD Offset = 0; NT_SUCCESS(R);) {
    if (Capacity - Offset < Header) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    const FILE_STREAM_INFO *Info = (const void *)((const BYTE *)List + Offset);
    DWORD EntrySize = Info->NextEntryOffset ? Info->NextEntryOffset : Capacity - Offset;
    DWORD NameSize = Info->StreamNameLength;
    if (EntrySize < Header || EntrySize > Capacity - Offset || !NameSize ||
        NameSize > EntrySize - Header || NameSize % sizeof(WCHAR) ||
        (Info->NextEntryOffset && EntrySize % sizeof(DWORD))) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    SIZE_T Characters = NameSize / sizeof(WCHAR);
    if (Characters != ARRAYSIZE(L"::$DATA") - 1 ||
        _wcsnicmp(Info->StreamName, L"::$DATA", Characters)) {
      if (!HaveIdentity) {
        if (!GetFileInformationByHandle(SourceHandle, &Source)) {
          R = W32Err(GetLastError());
          break;
        }
        if (!Source.nFileIndexLow && !Source.nFileIndexHigh) {
          R = STATUS_NOT_SUPPORTED;
          break;
        }
        HaveIdentity = TRUE;
      }
      PWSTR Name = malloc(NameSize + sizeof(WCHAR));
      if (!Name) {
        R = STATUS_NO_MEMORY;
        break;
      }
      memcpy(Name, Info->StreamName, NameSize);
      Name[Characters] = L'\0';
      R = CopyNamedStream(Src, Stage, Name, &Source, Buffer, Link);
      free(Name);
    }
    if (!Info->NextEntryOffset)
      break;
    Offset += EntrySize;
  }
  return R;
}

static NTSTATUS CopyNamedStreams(HANDLE Source, PCWSTR Src, PCWSTR Stage, PVOID Buffer) {
  if (!g_LowerHasStreams)
    return STATUS_SUCCESS;
  PVOID List;
  DWORD Capacity;
  NTSTATUS R = QueryBackingStreams(Source, &List, &Capacity);
  if (NT_SUCCESS(R) && List)
    R = CopyStreamList(Source, Src, Stage, Buffer, List, Capacity, FALSE);
  free(List);
  return R;
}

static NTSTATUS CopyLinkStreams(HANDLE Source, PCWSTR Src, PCWSTR Stage) {
  if (!g_LowerHasStreams)
    return STATUS_SUCCESS;
  PVOID List;
  DWORD Capacity;
  NTSTATUS R = QueryBackingStreams(Source, &List, &Capacity);
  if (NT_SUCCESS(R) && List) {
    PVOID Buffer = malloc(COPY_BUF_SIZE);
    R = Buffer ? CopyStreamList(Source, Src, Stage, Buffer, List, Capacity, TRUE) : STATUS_NO_MEMORY;
    free(Buffer);
  }
  free(List);
  return R;
}

/* A short or failing EA query never publishes a partial attribute list. */
static NTSTATUS QueryBackingEas(HANDLE Source, PVOID Buffer, ULONG Capacity, PULONG Length) {
  *Length = 0;
  IO_STATUS_BLOCK Io = {0};
  NTSTATUS R = g_QueryEa(Source, &Io, Buffer, Capacity, FALSE, NULL, 0, NULL, TRUE);
  if (R == STATUS_NO_EAS_ON_FILE || R == STATUS_NO_MORE_EAS)
    return STATUS_SUCCESS;
  if (!NT_SUCCESS(R))
    return R;
  if (Io.Information > Capacity)
    return STATUS_EA_CORRUPT_ERROR;
  *Length = (ULONG)Io.Information;
  return STATUS_SUCCESS;
}

static NTSTATUS SetBackingEas(HANDLE Stage, PVOID Buffer, ULONG Length) {
  IO_STATUS_BLOCK Io = {0};
  return g_SetEa(Stage, &Io, Buffer, Length);
}

static NTSTATUS CopyFileEas(HANDLE Source, HANDLE Stage, PVOID Buffer) {
  ULONG Length;
  NTSTATUS R = QueryBackingEas(Source, Buffer, OVL_EA_CAPACITY, &Length);
  return NT_SUCCESS(R) && Length ? SetBackingEas(Stage, Buffer, Length) : R;
}

/* Populate streams and EAs off-name. Keep the direct create path for
   lower directories that have neither. */
static NTSTATUS StageDirectoryMetadata(HANDLE Source, PCWSTR Lower, PCWSTR Upper,
                                        SECURITY_ATTRIBUTES *Sa, FILE_BASIC_INFO *Basic,
                                        PBOOLEAN Handled) {
  PVOID List = NULL, Eas = NULL, Buffer = NULL;
  DWORD Capacity = 0;
  ULONG EaLength = 0;
  PWSTR Dir = NULL, Stage = NULL;
  NTSTATUS R = STATUS_SUCCESS;
  if (g_LowerHasStreams)
    R = QueryBackingStreams(Source, &List, &Capacity);
  if (NT_SUCCESS(R) && g_LowerHasEas) {
    Eas = malloc(OVL_EA_CAPACITY);
    R = Eas ? QueryBackingEas(Source, Eas, OVL_EA_CAPACITY, &EaLength) : STATUS_NO_MEMORY;
  }
  if (!NT_SUCCESS(R) || (!List && !EaLength))
    goto done;

  *Handled = TRUE;
  if (List && !(Buffer = malloc(COPY_BUF_SIZE)))
    R = STATUS_NO_MEMORY;
  else
    R = EnsureStageDirectory(&Dir);
  HANDLE H;
  if (NT_SUCCESS(R)) {
    DWORD Access = DELETE | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE |
        (EaLength ? FILE_WRITE_EA : 0);
    for (int I = 0; I < 16; ++I) {
      free(Stage);
      Stage = NewStagePath(Dir, L".dir");
      if (!Stage) {
        R = STATUS_NO_MEMORY;
        break;
      }
      /* Protect the new stage from startup cleanup from the instant it exists. */
      R = CreateBackingFile(Stage, FILE_DIRECTORY_FILE,
                            Access, FILE_ATTRIBUTE_NORMAL, Sa->lpSecurityDescriptor,
                            0, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, &H);
      if (R != STATUS_OBJECT_NAME_COLLISION)
        break;
    }
  }
  if (NT_SUCCESS(R)) {
    R = EaLength ? SetBackingEas(H, Eas, EaLength) : STATUS_SUCCESS;
    if (NT_SUCCESS(R) && List)
      R = CopyStreamList(Source, Lower, Stage, Buffer, List, Capacity, FALSE);
    if (NT_SUCCESS(R) &&
        !SetFileInformationByHandle(H, FileBasicInfo, Basic, sizeof *Basic))
      R = W32Err(GetLastError());
    BOOLEAN Publishing = NT_SUCCESS(R);
    if (Publishing)
      R = RenameUpperHandle(H, Upper, FALSE);
    if (!NT_SUCCESS(R)) {
      DiscardLinkStage(H); /* Disposition targets the staged directory handle. */
      if (Publishing && R == STATUS_OBJECT_NAME_COLLISION)
        R = CheckUpperDirectoryCollision(Upper);
    } else
      CloseHandle(H);
  }
done:
  free(Stage);
  free(Dir);
  free(Buffer);
  free(List);
  free(Eas);
  return R;
}

/* 底层文件数据流复制 (用于 copy-up) */
static NTSTATUS CopyFileRaw(PCWSTR Src, DWORD SrcAttr, PCWSTR Dst) {
  NTSTATUS R = STATUS_SUCCESS;
  HANDLE Sh = CreateFileW(
      Src, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      0, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, 0);
  if (Sh == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  FILETIME C, A, W;
  if (!GetFileTime(Sh, &C, &A, &W)) {
    R = W32Err(GetLastError());
    CloseHandle(Sh);
    return R;
  }
  SECURITY_DESCRIPTOR Sd;
  PVOID Backing;
  R = GetCopySecurity(Src, &Sd, &Backing);
  if (!NT_SUCCESS(R)) {
    CloseHandle(Sh);
    return R;
  }
  SECURITY_ATTRIBUTES Sa = {sizeof Sa, &Sd, FALSE};
  HANDLE Dh;
  PWSTR StagePath;
  R = CreateCopyStage(&Sa, &Dh, &StagePath);
  free(Backing);
  if (!NT_SUCCESS(R)) {
    CloseHandle(Sh);
    return R;
  }
  PVOID Buf = malloc(COPY_BUF_SIZE);
  R = !Buf ? STATUS_NO_MEMORY :
      SrcAttr & FILE_ATTRIBUTE_SPARSE_FILE ? CopySparseBytes(Sh, Dh, Buf) :
                                            CopyStreamBytes(Sh, Dh, Buf);
  if (NT_SUCCESS(R) && g_LowerHasEas)
    R = CopyFileEas(Sh, Dh, Buf);
  if (NT_SUCCESS(R))
    R = CopyNamedStreams(Sh, Src, StagePath, Buf);
  free(StagePath);
  free(Buf);
  if (NT_SUCCESS(R)) {
    FILE_BASIC_INFO Info = {0};
    Info.CreationTime.QuadPart = ((UINT64)C.dwHighDateTime << 32) | C.dwLowDateTime;
    Info.LastAccessTime.QuadPart = ((UINT64)A.dwHighDateTime << 32) | A.dwLowDateTime;
    Info.LastWriteTime.QuadPart = ((UINT64)W.dwHighDateTime << 32) | W.dwLowDateTime;
    Info.FileAttributes = SrcAttr & (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
        FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE);
    if (!Info.FileAttributes)
      Info.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (!SetFileInformationByHandle(Dh, FileBasicInfo, &Info, sizeof Info))
      R = W32Err(GetLastError());
  }
  BOOLEAN Publishing = NT_SUCCESS(R);
  if (Publishing)
    R = RenameUpperHandle(Dh, Dst, FALSE);
  if (!NT_SUCCESS(R)) {
    /* Delete only our temporary file, never an entry at the final name. */
    FILE_DISPOSITION_INFO Disposition = {TRUE};
    SetFileInformationByHandle(Dh, FileDispositionInfo, &Disposition, sizeof Disposition);
    if (Publishing && R == STATUS_OBJECT_NAME_COLLISION) {
      DWORD Attr = GetFileAttributesW(Dst);
      if (Attr != INVALID_FILE_ATTRIBUTES &&
          !(Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        R = STATUS_SUCCESS;
    }
  }
  CloseHandle(Dh);
  CloseHandle(Sh);
  return R;
}

/* 将单个文件或目录从 lower 层 copy-up 到 upper 层 */
static NTSTATUS CopyUpOne(PCWSTR Lower, PCWSTR Upper) {
  DWORD LowerAttr = GetFileAttributesW(Lower);
  if (LowerAttr == INVALID_FILE_ATTRIBUTES)
    return W32Err(GetLastError());
  if (LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT)
    return STATUS_NOT_SUPPORTED;
  if (LowerAttr & FILE_ATTRIBUTE_DIRECTORY)
    return CopyUpperDirectory(Lower, LowerAttr, Upper);
  return CopyFileRaw(Lower, LowerAttr, Upper);
}

/* 释放 copy-up 引擎的引用计数并清理资源 */
static VOID CopyUpRelease(OVL_COPYUP *Cu) {
  EnterCriticalSection(&g_CopyUpCs);
  if (--Cu->Refs == 0) {
    LeaveCriticalSection(&g_CopyUpCs);
    CloseHandle(Cu->Event);
    free(Cu->Path);
    free(Cu);
    return;
  }
  LeaveCriticalSection(&g_CopyUpCs);
}

/* 并发安全的 copy-up 执行函数 (同路径并发去重) */
static NTSTATUS CopyUpPath(PCWSTR Lower, PCWSTR Upper) {
  OVL_COPYUP *Cu, **Slot;
  BOOLEAN Mine = FALSE;
  EnterCriticalSection(&g_CopyUpCs);
  for (Cu = g_CopyUps; Cu; Cu = Cu->Next)
    if (_wcsicmp(Cu->Path, Upper) == 0) {
      Cu->Refs++;
      break;
    }
  if (!Cu) {
    Cu = calloc(1, sizeof *Cu);
    if (!Cu) {
      LeaveCriticalSection(&g_CopyUpCs);
      return STATUS_NO_MEMORY;
    }
    Cu->Path = StrDup(Upper);
    Cu->Event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!Cu->Path || !Cu->Event) {
      free(Cu->Path);
      CloseHandle(Cu->Event);
      free(Cu);
      LeaveCriticalSection(&g_CopyUpCs);
      return STATUS_NO_MEMORY;
    }
    Cu->Refs = 1;
    Cu->Next = g_CopyUps;
    g_CopyUps = Cu;
    Mine = TRUE;
  }
  LeaveCriticalSection(&g_CopyUpCs);

  NTSTATUS R;
  if (Mine) {
    R = CopyUpOne(Lower, Upper);
    EnterCriticalSection(&g_CopyUpCs);
    Cu->Status = R;
    for (Slot = &g_CopyUps; *Slot != Cu; Slot = &(*Slot)->Next)
      ;
    *Slot = Cu->Next;
    LeaveCriticalSection(&g_CopyUpCs);
    SetEvent(Cu->Event);
  } else {
    WaitForSingleObject(Cu->Event, INFINITE);
    R = Cu->Status;
  }
  CopyUpRelease(Cu);
  return R;
}

/* 确保描述符指向的文件在 upper 层可写 (必要时触发 copy-up 并替换句柄) */
static NTSTATUS EnsureUpperWritable(OVL_DESC *Desc) {
  if (Desc->IsLink)
    return STATUS_NOT_SUPPORTED;
  if (Desc->UpperExists)
    return STATUS_SUCCESS;
  if (Desc->IsStream)
    return STATUS_ACCESS_DENIED; /* Writable stream handles must already be upper-backed. */
  if (!Desc->LowerPath)
    return STATUS_OBJECT_NAME_NOT_FOUND;
  NTSTATUS R = EnsureUpperParents(Desc->RelName);
  if (!NT_SUCCESS(R))
    return R;
  R = CopyUpPath(Desc->LowerPath, Desc->UpperPath);
  if (!NT_SUCCESS(R))
    return R;
  HANDLE Nh = OpenUnderlying(Desc->UpperPath, Desc->IsDirectory, Desc->GrantedAccess, 0);
  if (Nh == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  CloseHandle(Desc->Handle);
  Desc->Handle = Nh;
  Desc->UpperExists = TRUE;
  return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* whiteout / 清理                                                    */
/* ------------------------------------------------------------------ */

/* 创建 whiteout 文件以在 upper 层隐藏 lower 层的同名条目 */
static NTSTATUS EnsureWhiteoutStorage(PCWSTR Rel, PWSTR *MarkerPath) {
  *MarkerPath = NULL;
  NTSTATUS R = EnsureUpperParents(Rel);
  if (!NT_SUCCESS(R))
    return R;
  PWSTR Path = WhiteoutPathOf(Rel);
  if (!Path)
    return STATUS_NO_MEMORY;
  {
    PWSTR End = wcsrchr(Path, L'\\');
    *End = 0;
    if (!CreateDirectoryW(Path, NULL)) {
      DWORD Error = GetLastError();
      DWORD Attr = GetFileAttributesW(Path);
      if ((Error != ERROR_ALREADY_EXISTS && Error != ERROR_FILE_EXISTS) ||
          Attr == INVALID_FILE_ATTRIBUTES ||
          (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
        free(Path);
        return W32Err(Error);
      }
    }
    *End = L'\\';
  }
  *MarkerPath = Path;
  return STATUS_SUCCESS;
}

/* POSIX Cleanup cannot report a failure. Detect broken marker storage and
   an absent add-file right while SetDelete can still refuse the request.
   Do not publish the entry itself: the disposition may be cancelled. */
static NTSTATUS CheckWhiteoutWritable(PCWSTR Rel) {
  PWSTR Path;
  NTSTATUS R = EnsureWhiteoutStorage(Rel, &Path);
  if (!NT_SUCCESS(R))
    return R;
  DWORD Attr;
  R = QueryPathAttributes(Path, &Attr);
  if (NT_SUCCESS(R)) {
    if (Attr != INVALID_FILE_ATTRIBUTES) {
      if (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        R = STATUS_INVALID_PARAMETER;
    } else {
      *wcsrchr(Path, L'\\') = 0;
      HANDLE H = OpenUnderlying(Path, TRUE, FILE_ADD_FILE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 FILE_OPEN_REPARSE_POINT);
      if (H == INVALID_HANDLE_VALUE)
        R = W32Err(GetLastError());
      else {
        FILE_ATTRIBUTE_TAG_INFO Info;
        if (!GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Info, sizeof Info))
          R = W32Err(GetLastError());
        else if ((Info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
                 FILE_ATTRIBUTE_DIRECTORY)
          R = STATUS_NOT_A_DIRECTORY;
        CloseHandle(H);
      }
    }
  }
  free(Path);
  return R;
}

static NTSTATUS PrepareWhiteout(PCWSTR Rel, HANDLE *Created) {
  if (Created)
    *Created = NULL;
  PWSTR Path;
  NTSTATUS R = EnsureWhiteoutStorage(Rel, &Path);
  if (!NT_SUCCESS(R))
    return R;
  /* CREATE_NEW distinguishes a marker we own from an existing opaque marker. */
  HANDLE H = CreateFileW(Path, GENERIC_WRITE | (Created ? DELETE : 0),
                         Created ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_DELETE,
                         NULL, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, NULL);
  DWORD Error = H == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (Error == ERROR_FILE_EXISTS || Error == ERROR_ALREADY_EXISTS) {
    DWORD Attr = GetFileAttributesW(Path);
    Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() :
        (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ?
            ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
  }
  free(Path);
  if (H != INVALID_HANDLE_VALUE) {
    if (Created)
      *Created = H;
    else
      CloseHandle(H);
  }
  return W32Err(Error);
}

/* Roll back only the marker created by this operation. */
static NTSTATUS FinishWhiteout(HANDLE Marker, NTSTATUS Status) {
  if (Marker) {
    if (!NT_SUCCESS(Status)) {
      FILE_DISPOSITION_INFO Disposition = {TRUE};
      if (!SetFileInformationByHandle(Marker, FileDispositionInfo, &Disposition, sizeof Disposition))
        Status = W32Err(GetLastError());
    }
    CloseHandle(Marker);
  }
  return Status;
}

static NTSTATUS MakeWhiteout(PCWSTR Rel) {
  return PrepareWhiteout(Rel, NULL);
}

typedef NTSTATUS (*MARKER_VISITOR)(PCWSTR Dir, PCWSTR Name, PVOID Context);

static NTSTATUS ForEachMarker(PCWSTR Dir, MARKER_VISITOR Visit, PVOID Context) {
  DWORD Attr = GetFileAttributesW(Dir);
  if (Attr == INVALID_FILE_ATTRIBUTES) {
    DWORD Error = GetLastError();
    return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
  }
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
    return STATUS_INVALID_PARAMETER;
  PWSTR Pattern = StrCat2(Dir, L"\\*");
  if (!Pattern)
    return STATUS_NO_MEMORY;
  WIN32_FIND_DATAW Data;
  HANDLE Find = FindFirstFileExW(Pattern, FindExInfoBasic, &Data,
                                FindExSearchNameMatch, NULL, 0);
  DWORD Error = Find == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  free(Pattern);
  if (Find == INVALID_HANDLE_VALUE)
    return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
  NTSTATUS R = STATUS_SUCCESS;
  do {
    if (!(Data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
      R = Visit(Dir, Data.cFileName, Context);
      if (!NT_SUCCESS(R))
        break;
    }
  } while (FindNextFileW(Find, &Data));
  if (NT_SUCCESS(R) && GetLastError() != ERROR_NO_MORE_FILES)
    R = W32Err(GetLastError());
  FindClose(Find);
  return R;
}

static NTSTATUS DeleteMarker(PCWSTR Dir, PCWSTR Name, PVOID Context) {
  (void)Context;
  PWSTR Path = StrCat3(Dir, L"\\", Name);
  if (!Path)
    return STATUS_NO_MEMORY;
  BOOL Ok = DeleteFileW(Path);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  free(Path);
  return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
}

static BOOLEAN ClearWhiteouts(PCWSTR Path) {
  if (!NT_SUCCESS(ForEachMarker(Path, DeleteMarker, NULL)))
    return FALSE;
  return RemoveDirectoryW(Path) || MissingPath(GetLastError());
}

/* 递归清理 upper 目录树中的 whiteout 元数据 */
static VOID PurgeWhiteoutsRecursive(PCWSTR DirPath) {
  PWSTR Pat = StrCat2(DirPath, L"\\*");
  if (!Pat)
    return;
  WIN32_FIND_DATAW Fd;
  HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd, FindExSearchNameMatch,
                              0, FIND_FIRST_EX_LARGE_FETCH);
  free(Pat);
  if (F == INVALID_HANDLE_VALUE)
    return;
  do {
    if (Fd.cFileName[0] == L'.' &&
        (Fd.cFileName[1] == L'\0' ||
         (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
      continue;
    PWSTR Full = StrCat3(DirPath, L"\\", Fd.cFileName);
    if (!Full)
      continue;
    if (_wcsicmp(Fd.cFileName, WHITEOUT_DIR) == 0)
      ClearWhiteouts(Full);
    else if ((Fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY)
      PurgeWhiteoutsRecursive(Full);
    free(Full);
  } while (FindNextFileW(F, &Fd));
  FindClose(F);
}

/* 移除指定路径的 whiteout 文件 */
static VOID RemoveWhiteout(PCWSTR Rel) {
  PWSTR wp = WhiteoutPathOf(Rel);
  if (!wp)
    return;
  DeleteFileW(wp);
  free(wp);
}

/* 递归在 upper 层创建 whiteout 以隐藏 lower 层的目录内容 */
static NTSTATUS CreateWhiteoutsRecursive(PCWSTR Rel, PCWSTR Upper,
                                         PCWSTR Lower) {
  DWORD LowerAttr = GetFileAttributesW(Lower);
  if (LowerAttr == INVALID_FILE_ATTRIBUTES)
    return W32Err(GetLastError());
  DWORD UpperAttr = GetFileAttributesW(Upper);
  if (UpperAttr == INVALID_FILE_ATTRIBUTES) {
    return MakeWhiteout(Rel);
  } else if ((UpperAttr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY ||
             (LowerAttr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
    return STATUS_SUCCESS;

  PWSTR Pat = StrCat2(Lower, L"\\*");
  if (!Pat)
    return STATUS_NO_MEMORY;
  WIN32_FIND_DATAW Fd;
  HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd, FindExSearchNameMatch,
                              0, FIND_FIRST_EX_LARGE_FETCH);
  free(Pat);
  if (F == INVALID_HANDLE_VALUE) {
    DWORD E = GetLastError();
    if (E == ERROR_FILE_NOT_FOUND)
      return STATUS_SUCCESS;
    return W32Err(E);
  }

  NTSTATUS R = STATUS_SUCCESS;
  do {
    if (Fd.cFileName[0] == L'.' &&
        (Fd.cFileName[1] == L'\0' ||
         (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
      continue;
    PWSTR ChildRel = StrCat3(Rel, L"\\", Fd.cFileName);
    PWSTR ChildUpper = StrCat3(Upper, L"\\", Fd.cFileName);
    PWSTR ChildLower = StrCat3(Lower, L"\\", Fd.cFileName);
    if (!ChildRel || !ChildUpper || !ChildLower)
      R = STATUS_NO_MEMORY;
    else
      R = CreateWhiteoutsRecursive(ChildRel, ChildUpper, ChildLower);

    free(ChildRel);
    free(ChildUpper);
    free(ChildLower);
    if (!NT_SUCCESS(R))
      break;
  } while (FindNextFileW(F, &Fd));
  FindClose(F);
  return R;
}

/* ------------------------------------------------------------------ */
/* 名字哈希集合 (目录合并去重)                                        */
/* ------------------------------------------------------------------ */

typedef struct _NAMESET {
  PWSTR *Items;
  ULONG Count, Capacity;
} NAMESET;

/* Hash and equality must use exactly the same Windows uppercase mapping.
   Do not normalize names: combining characters are part of the filename. */
static WCHAR FoldDirectoryChar(WCHAR C) {
  if (C < 0x80)
    return C >= L'a' && C <= L'z' ? (WCHAR)(C - (L'a' - L'A')) : C;
  return g_UpcaseChar(C);
}

static ULONG NameHash(PCWSTR Name) {
  ULONG Hash = 2166136261u;
  for (; *Name; ++Name)
    Hash = (Hash ^ (USHORT)FoldDirectoryChar(*Name)) * 16777619u;
  return Hash;
}

static BOOLEAN SameDirectoryName(PCWSTR A, PCWSTR B) {
  for (; *A && *B; ++A, ++B)
    if (*A != *B && FoldDirectoryChar(*A) != FoldDirectoryChar(*B))
      return FALSE;
  return *A == *B;
}

/* 初始化名称哈希集合 (用于目录合并去重) */
static BOOLEAN NameSetInit(NAMESET *Set, ULONG Cap) {
  Set->Count = 0;
  Set->Capacity = Cap;
  Set->Items = calloc(Cap, sizeof(PWSTR));
  return Set->Items != 0;
}

/* 释放名称哈希集合占用的内存 */
static VOID NameSetFree(NAMESET *Set) {
  for (ULONG i = 0; i < Set->Capacity; i++)
    free(Set->Items[i]);
  free(Set->Items);
}

/* 向哈希集合中插入名称，返回 0 表示成功，1 表示已存在，-1 表示内存分配失败 */
static char NameSetInsert(NAMESET *Set, PCWSTR Name) {
  if ((Set->Count + 1) * 10 >= Set->Capacity * 7) {
    ULONG NewCap = Set->Capacity * 2;
    PWSTR *New = calloc(NewCap, sizeof(PWSTR));
    if (!New)
      return -1;
    for (ULONG i = 0; i < Set->Capacity; i++) {
      PWSTR e = Set->Items[i];
      if (!e)
        continue;
      ULONG j = NameHash(e) & (NewCap - 1);
      while (New[j])
        j = (j + 1) & (NewCap - 1);
      New[j] = e;
    }
    free(Set->Items);
    Set->Items = New;
    Set->Capacity = NewCap;
  }
  ULONG i = NameHash(Name) & (Set->Capacity - 1);
  for (;;) {
    PWSTR e = Set->Items[i];
    if (!e) {
      PWSTR Dup = StrDup(Name);
      if (!Dup)
        return -1;
      Set->Items[i] = Dup;
      Set->Count++;
      return 0;
    }
    if (SameDirectoryName(e, Name))
      return 1;
    i = (i + 1) & (Set->Capacity - 1);
  }
}

/* ------------------------------------------------------------------ */
/* 文件系统操作实现                                                   */
/* ------------------------------------------------------------------ */

/* 获取卷信息 (总大小、可用空间、卷标等) */
static NTSTATUS QueryUpperVolumeSpace(FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  ULARGE_INTEGER FreeAvail, Total;
  if (!GetDiskFreeSpaceExW(g_UpperRoot, &FreeAvail, &Total, NULL))
    return W32Err(GetLastError());
  memset(VolumeInfo, 0, sizeof *VolumeInfo);
  VolumeInfo->TotalSize = Total.QuadPart;
  VolumeInfo->FreeSize = FreeAvail.QuadPart;
  return STATUS_SUCCESS;
}

/* The caller holds the label lock while taking this snapshot. */
static VOID CopyVolumeLabel(FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  VolumeInfo->VolumeLabelLength = (UINT16)(wcslen(g_Label) * sizeof(WCHAR));
  memcpy(VolumeInfo->VolumeLabel, g_Label, VolumeInfo->VolumeLabelLength);
}

static NTSTATUS OvlGetVolumeInfo(FSP_FILE_SYSTEM *Fs,
                                 FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  (void)Fs;
  NTSTATUS R = QueryUpperVolumeSpace(VolumeInfo);
  if (NT_SUCCESS(R)) {
    AcquireSRWLockShared(&g_LabelLock);
    CopyVolumeLabel(VolumeInfo);
    ReleaseSRWLockShared(&g_LabelLock);
  }
  return R;
}

static NTSTATUS OvlSetVolumeLabel(FSP_FILE_SYSTEM *Fs, PWSTR VolumeLabel,
                                  FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  (void)Fs;
  /* A failing SetVolumeLabel must leave the previously visible label intact. */
  NTSTATUS R = QueryUpperVolumeSpace(VolumeInfo);
  if (NT_SUCCESS(R)) {
    AcquireSRWLockExclusive(&g_LabelLock);
    wcsncpy_s(g_Label, ARRAYSIZE(g_Label), VolumeLabel, _TRUNCATE);
    CopyVolumeLabel(VolumeInfo);
    ReleaseSRWLockExclusive(&g_LabelLock);
  }
  return R;
}

/* 判断文件或目录是否可以被删除（目录需检查合并视图是否为空） */
/* A cached absence can also mean an earlier lower attribute query failed.
   Resolve it before removing an upper name that may still hide lower data. */
static NTSTATUS ResolveMutationLower(OVL_DESC *View, PWSTR *Temporary) {
  if (Temporary)
    *Temporary = NULL;
  if (!View->UpperExists || View->LowerAttributes != INVALID_FILE_ATTRIBUTES)
    return STATUS_SUCCESS;

  BOOLEAN Hidden;
  NTSTATUS R = QueryLowerHidden(View->RelName, TRUE, &Hidden);
  if (!NT_SUCCESS(R) || Hidden)
    return R;
  PWSTR Path = StrCat2(g_LowerRoot, View->RelName);
  if (!Path)
    return STATUS_NO_MEMORY;
  R = QueryPathAttributes(Path, &View->LowerAttributes);
  if (NT_SUCCESS(R) && View->LowerAttributes != INVALID_FILE_ATTRIBUTES && Temporary)
    View->LowerPath = *Temporary = Path;
  else
    free(Path);
  return R;
}

static NTSTATUS CheckDelete(const OVL_DESC *Desc) {

  if (!Desc->IsDirectory || Desc->IsLink)
    return STATUS_SUCCESS;

  /* 检查 upper 层是否有可见条目（排除 whiteout 文件） */
  if (Desc->UpperExists) {
    PWSTR Pat = StrCat2(Desc->UpperPath, L"\\*");
    if (!Pat)
      return STATUS_NO_MEMORY;
    WIN32_FIND_DATAW Fd;
    HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd,
                                FindExSearchNameMatch, 0, 0);
    free(Pat);
    if (F == INVALID_HANDLE_VALUE) {
      DWORD E = GetLastError();
      if (E != ERROR_FILE_NOT_FOUND)
        return W32Err(E);
    } else {
      do {
        if (Fd.cFileName[0] == L'.' &&
            (Fd.cFileName[1] == L'\0' ||
             (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
          continue;
        if (_wcsicmp(Fd.cFileName, WHITEOUT_DIR) == 0)
          continue;
        FindClose(F);
        return STATUS_DIRECTORY_NOT_EMPTY;
      } while (FindNextFileW(F, &Fd));
      DWORD Error = GetLastError();
      FindClose(F);
      if (Error != ERROR_NO_MORE_FILES)
        return W32Err(Error);
    }
  }

  /* 检查 lower 层是否有未被 whiteout 隐藏的条目 */
  if (HasLowerDirectory(Desc)) {
    PWSTR Pat = StrCat2(Desc->LowerPath, L"\\*");
    if (!Pat)
      return STATUS_NO_MEMORY;
    WIN32_FIND_DATAW Fd;
    HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd,
                                FindExSearchNameMatch, 0, 0);
    free(Pat);
    if (F == INVALID_HANDLE_VALUE) {
      DWORD E = GetLastError();
      if (E != ERROR_FILE_NOT_FOUND)
        return W32Err(E);
    } else {
      do {
        if (Fd.cFileName[0] == L'.' &&
            (Fd.cFileName[1] == L'\0' ||
             (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
          continue;
        PWSTR ChildRel = StrCat3(Desc->RelName, L"\\", Fd.cFileName);
        if (!ChildRel) {
          FindClose(F);
          return STATUS_NO_MEMORY;
        }
        BOOLEAN Hidden;
        NTSTATUS R = QueryWhiteout(ChildRel, &Hidden);
        free(ChildRel);
        if (!NT_SUCCESS(R)) {
          FindClose(F);
          return R;
        }
        if (!Hidden) {
          FindClose(F);
          return STATUS_DIRECTORY_NOT_EMPTY;
        }
      } while (FindNextFileW(F, &Fd));
      DWORD Error = GetLastError();
      FindClose(F);
      if (Error != ERROR_NO_MORE_FILES)
        return W32Err(Error);
    }
  }

  return STATUS_SUCCESS;
}

/* Check the opened file, not a new occupant of the backing pathname.
   WinFsp Cleanup cannot report a later read-only rejection. */
static NTSTATUS CheckLegacyDelete(OVL_DESC *View, BOOLEAN IgnoreReadonly) {
  if (View->IsDirectory)
    return QueryLinkState(View, &View->IsLink);
  FILE_ATTRIBUTE_TAG_INFO Info;
  if (!GetFileInformationByHandleEx(View->Handle, FileAttributeTagInfo, &Info, sizeof Info))
    return W32Err(GetLastError());
  View->IsLink = !!(Info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
  return (Info.FileAttributes & FILE_ATTRIBUTE_READONLY) && !IgnoreReadonly ?
      STATUS_CANNOT_DELETE : STATUS_SUCCESS;
}

static NTSTATUS CheckLegacyDisposition(PVOID FileContext, BOOLEAN IgnoreReadonly) {
  OVL_DESC View = *(OVL_DESC *)FileContext;
  if (View.IsStream)
    return View.UpperExists ? STATUS_SUCCESS : STATUS_CANNOT_DELETE;
  PWSTR Temporary;
  NTSTATUS R = ResolveMutationLower(&View, &Temporary);
  if (NT_SUCCESS(R))
    R = CheckLegacyDelete(&View, IgnoreReadonly);
  if (NT_SUCCESS(R))
    R = CheckDelete(&View);
  free(Temporary);
  return R;
}



static NTSTATUS OvlCanDelete(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PCWSTR FileName) {
  (void)Fs;
  (void)FileName;
  return CheckLegacyDisposition(FileContext, FALSE);
}

/* Legacy delete is committed on the last cleanup, which may belong to
   a different handle than SetDelete. WinFsp does not forward the ignore
   flag in Cleanup. A pending name cannot be reused until cleanup/cancel. */
typedef struct _OVL_IGNORE_READONLY {
  struct _OVL_IGNORE_READONLY *Next;
  WCHAR Name[1];
} OVL_IGNORE_READONLY;

static OVL_IGNORE_READONLY *g_IgnoreReadonly;
static SRWLOCK g_IgnoreReadonlyLock = SRWLOCK_INIT;

static BOOLEAN TakeIgnoreReadonly(PCWSTR Name) {
  AcquireSRWLockExclusive(&g_IgnoreReadonlyLock);
  OVL_IGNORE_READONLY **Slot = &g_IgnoreReadonly;
  while (*Slot && _wcsicmp((*Slot)->Name, Name))
    Slot = &(*Slot)->Next;
  OVL_IGNORE_READONLY *Entry = *Slot;
  if (Entry)
    *Slot = Entry->Next;
  ReleaseSRWLockExclusive(&g_IgnoreReadonlyLock);
  BOOLEAN Found = Entry != NULL;
  free(Entry);
  return Found;
}

static NTSTATUS RememberIgnoreReadonly(PCWSTR Name) {
  SIZE_T Chars = wcslen(Name) + 1;
  OVL_IGNORE_READONLY *Entry = malloc(FIELD_OFFSET(OVL_IGNORE_READONLY, Name) +
                                      Chars * sizeof(WCHAR));
  if (!Entry)
    return STATUS_NO_MEMORY;
  memcpy(Entry->Name, Name, Chars * sizeof(WCHAR));
  TakeIgnoreReadonly(Name);
  AcquireSRWLockExclusive(&g_IgnoreReadonlyLock);
  Entry->Next = g_IgnoreReadonly;
  g_IgnoreReadonly = Entry;
  ReleaseSRWLockExclusive(&g_IgnoreReadonlyLock);
  return STATUS_SUCCESS;
}

/* A merged-empty directory may still contain a private whiteout directory.
   Validate its type and report when the whole directory needs to be staged. */
static NTSTATUS CheckPosixDirectoryDelete(const OVL_DESC *View, BOOLEAN *Staged) {
  if (Staged)
    *Staged = FALSE;
  NTSTATUS R = CheckDelete(View);
  if (!NT_SUCCESS(R) || !View->UpperExists)
    return R;
  PWSTR Path = StrCat2(View->UpperPath, L"\\" WHITEOUT_DIR);
  if (!Path)
    return STATUS_NO_MEMORY;
  DWORD Attr;
  R = QueryPathAttributes(Path, &Attr);
  free(Path);
  if (!NT_SUCCESS(R) || Attr == INVALID_FILE_ATTRIBUTES)
    return R;
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
    return STATUS_NOT_SUPPORTED;
  if (Staged)
    *Staged = TRUE;
  return STATUS_SUCCESS;
}

/* ReOpenFile can reject an open directory even when pathname open works.
   Do not use that fallback unless both handles identify the very same
   object, with a real file ID. The new handle pins it after verification. */
static BOOL SameOpenedObject(const OVL_DESC *Desc, HANDLE H, BOOLEAN Link) {
  BY_HANDLE_FILE_INFORMATION Old, New;
  DWORD Type = (Desc->IsDirectory ? FILE_ATTRIBUTE_DIRECTORY : 0) |
               (Link ? FILE_ATTRIBUTE_REPARSE_POINT : 0);
  return GetFileInformationByHandle(Desc->Handle, &Old) &&
         GetFileInformationByHandle(H, &New) &&
         (Old.nFileIndexHigh || Old.nFileIndexLow) &&
         Old.dwVolumeSerialNumber == New.dwVolumeSerialNumber &&
         Old.nFileIndexHigh == New.nFileIndexHigh && Old.nFileIndexLow == New.nFileIndexLow &&
         (New.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == Type;
}

static HANDLE ReopenPosixDelete(const OVL_DESC *Desc, BOOLEAN Link) {
  DWORD Options = FILE_FLAG_OPEN_REPARSE_POINT |
      (Desc->IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
  HANDLE H = ReOpenFile(Desc->Handle, DELETE | SYNCHRONIZE, OVL_SHARE, Options);
  if (H != INVALID_HANDLE_VALUE) {
    if (!Link || SameOpenedObject(Desc, H, TRUE))
      return H;
    CloseHandle(H);
  } else if (!Desc->IsDirectory && !Link)
    return H;

  H = CreateFileW(Desc->UpperPath, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                  OVL_SHARE, NULL, OPEN_EXISTING, Options, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return H;
  if (SameOpenedObject(Desc, H, Link))
    return H;
  CloseHandle(H);
  SetLastError(ERROR_ACCESS_DENIED);
  return INVALID_HANDLE_VALUE;
}

/* Extended disposition is per open. WinFsp's Cleanup request retains only
   a Delete bit, so capture the original mode in SetDelete and clear it
   on cancellation. A later legacy Delete=true does not clear POSIX mode. */
static NTSTATUS OvlSetDelete(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PCWSTR FileName,
                             BOOLEAN DeleteFile) {
  OVL_DESC *Desc = FileContext;
  if (!DeleteFile) {
    if (!Desc->IsDirectory && !Desc->IsStream)
      TakeIgnoreReadonly(FileName);
    ClearPosixDisposition(Desc);
    return STATUS_SUCCESS;
  }

  FSP_FILE_SYSTEM_OPERATION_CONTEXT *Context = Fs ? FspFileSystemGetOperationContext() : NULL;
  const FSP_FSCTL_TRANSACT_REQ *Request = Context ? Context->Request : NULL;
  ULONG Flags = Request && Request->Kind == FspFsctlTransactSetInformationKind &&
      Request->Req.SetInformation.FileInformationClass == 64 /* FileDispositionInformationEx */ ?
      Request->Req.SetInformation.Info.DispositionEx.Flags : 0;
  if (!(Flags & 2)) { /* FILE_DISPOSITION_POSIX_SEMANTICS */
    BOOLEAN IgnoreReadonly = !!(Flags & 0x10) && !Desc->IsStream && !Desc->IsDirectory;
    NTSTATUS R = CheckLegacyDisposition(FileContext, IgnoreReadonly);
    if (NT_SUCCESS(R) && IgnoreReadonly)
      R = RememberIgnoreReadonly(FileName);
    return R;
  }

  if (Desc->IsStream)
    return STATUS_NOT_SUPPORTED;
  if (!(Desc->GrantedAccess & DELETE))
    return STATUS_ACCESS_DENIED;
  FILE_ATTRIBUTE_TAG_INFO Info;
  if (!GetFileInformationByHandleEx(Desc->Handle, FileAttributeTagInfo, &Info, sizeof Info))
    return W32Err(GetLastError());
  BOOLEAN Link = !!(Info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
  DWORD Tag = VisibleLinkTag(Info.ReparseTag);
  if (Link && Tag != IO_REPARSE_TAG_SYMLINK && Tag != IO_REPARSE_TAG_MOUNT_POINT)
    return STATUS_NOT_SUPPORTED;
  if ((Info.FileAttributes & FILE_ATTRIBUTE_READONLY) && !(Flags & 0x10))
    return STATUS_CANNOT_DELETE;

  if (!Desc->UpperExists) {
    DWORD UpperAttr;
    NTSTATUS R = QueryPathAttributes(Desc->UpperPath, &UpperAttr);
    if (!NT_SUCCESS(R))
      return R;
    if (UpperAttr != INVALID_FILE_ATTRIBUTES)
      return STATUS_CANNOT_DELETE; /* An earlier lower open is not this upper object. */
  }

  OVL_DESC View = *Desc;
  PWSTR Temporary;
  NTSTATUS R = ResolveMutationLower(&View, &Temporary);
  if (NT_SUCCESS(R) && View.IsDirectory && !Link)
    R = CheckPosixDirectoryDelete(&View, NULL);
  if (NT_SUCCESS(R) && View.LowerAttributes != INVALID_FILE_ATTRIBUTES)
    R = CheckWhiteoutWritable(View.RelName);
  free(Temporary);
  if (!NT_SUCCESS(R))
    return R;

  if (Desc->UpperExists && !Desc->PosixDeleteHandle) {
    /* Acquire the handle while failures can still be returned. Never close
       the descriptor's data handle during Cleanup; paging may outlive it. */
    HANDLE H = ReopenPosixDelete(Desc, Link);
    if (H == INVALID_HANDLE_VALUE)
      return W32Err(GetLastError());
    Desc->PosixDeleteHandle = H;
  }
  Desc->PosixDisposition = (UINT8)(Flags & 0x13u); /* DELETE | POSIX | optional IGNORE_READONLY */
  return STATUS_SUCCESS;
}

/* Read attributes from the same handle; a pathname attribute lookup can
   require extra access at the backing filesystem. */
static NTSTATUS QueryNamedSecurity(PCWSTR Path, BOOLEAN Lower,
                                    PUINT32 Attributes, PSECURITY_DESCRIPTOR Sd,
                                    SIZE_T *Size) {
  BOOLEAN UseUpperPolicy = Lower && !g_LowerHasAcls;
  HANDLE H = OpenUnderlying(Path, TRUE, Size && !UseUpperPolicy ? READ_CONTROL : 0,
                            FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = STATUS_SUCCESS;
  if (Attributes) {
    BY_HANDLE_FILE_INFORMATION Info;
    if (!GetFileInformationByHandle(H, &Info))
      R = W32Err(GetLastError());
    else
      *Attributes = Info.dwFileAttributes;
  }
  if (NT_SUCCESS(R) && Size)
    R = UseUpperPolicy ? ReadPathSecurity(g_UpperRoot, Sd, Size)
                       : ReadSecurity(H, Sd, Size);
  CloseHandle(H);
  return R;
}

static PCWSTR StreamSuffix(PCWSTR Name) {
  PCWSTR Leaf = wcsrchr(Name, L'\\');
  return wcschr(Leaf ? Leaf + 1 : Name, L':');
}

typedef struct {
  PWSTR Rel;     /* main-file name */
  PWSTR Upper;
  PWSTR Lower;
  BOOLEAN IsUpper;
  BOOLEAN IsDirectory;
} STREAM_VIEW;

static VOID FreeStreamView(STREAM_VIEW *View) {
  free(View->Rel);
  free(View->Upper);
  free(View->Lower);
}

static NTSTATUS LookupStreamBase(FSP_FILE_SYSTEM *Fs, PCWSTR Name, PCWSTR Suffix,
                                  STREAM_VIEW *View) {
  if (!g_UpperHasStreams)
    return STATUS_NOT_SUPPORTED;
  PCWSTR Type = wcschr(Suffix + 1, L':');
  SIZE_T LeafSize = Type ? (SIZE_T)(Type - Suffix - 1) : wcslen(Suffix + 1);
  if (!LeafSize || LeafSize > OVL_MAX_COMPONENT ||
      (Type && _wcsicmp(Type, L":$DATA")) || wcschr(Suffix, L'/') ||
      wcschr(Suffix, L'\\'))
    return STATUS_OBJECT_NAME_INVALID;

  SIZE_T Count = (SIZE_T)(Suffix - Name);
  View->Rel = malloc((Count + 1) * sizeof(WCHAR));
  if (!View->Rel)
    return STATUS_NO_MEMORY;
  memcpy(View->Rel, Name, Count * sizeof(WCHAR));
  View->Rel[Count] = L'\0';
  if (!Count || (Count == 1 && Name[0] == L'\\') || ReservedMetadataPath(View->Rel))
    return STATUS_OBJECT_NAME_NOT_FOUND;
  NTSTATUS R = CheckLinkParents(Fs, View->Rel, NULL);
  if (R != STATUS_SUCCESS)
    return R == STATUS_REPARSE ? STATUS_OBJECT_NAME_NOT_FOUND : R;

  View->Upper = StrCat2(g_UpperRoot, View->Rel);
  if (!View->Upper)
    return STATUS_NO_MEMORY;
  DWORD Attr;
  R = QueryPathAttributes(View->Upper, &Attr);
  if (!NT_SUCCESS(R))
    return R;
  View->IsUpper = Attr != INVALID_FILE_ATTRIBUTES;
  if (!View->IsUpper) {
    BOOLEAN Hidden;
    R = QueryLowerHidden(View->Rel, TRUE, &Hidden);
    if (!NT_SUCCESS(R) || Hidden)
      return Hidden ? STATUS_OBJECT_NAME_NOT_FOUND : R;
    View->Lower = StrCat2(g_LowerRoot, View->Rel);
    if (!View->Lower)
      return STATUS_NO_MEMORY;
    R = QueryPathAttributes(View->Lower, &Attr);
    if (!NT_SUCCESS(R) || Attr == INVALID_FILE_ATTRIBUTES)
      return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_NOT_FOUND : R;
  }
  /* Let WinFsp reparse the main name, not a backing handle on the service token. */
  if (Attr & FILE_ATTRIBUTE_REPARSE_POINT)
    return STATUS_OBJECT_NAME_NOT_FOUND;
  View->IsDirectory = !!(Attr & FILE_ATTRIBUTE_DIRECTORY);
  return STATUS_SUCCESS;
}

static NTSTATUS OvlGetSecurityByName(FSP_FILE_SYSTEM *Fs, PCWSTR Name,
                                     PUINT32 Attributes, PSECURITY_DESCRIPTOR Sd,
                                     SIZE_T *Size) {
  PCWSTR Stream = StreamSuffix(Name);
  if (Stream) {
    STREAM_VIEW View = {0};
    NTSTATUS R = LookupStreamBase(Fs, Name, Stream, &View);
    if (NT_SUCCESS(R)) {
      if (!View.IsUpper && !g_LowerHasStreams)
        R = STATUS_OBJECT_NAME_NOT_FOUND;
      else {
        PWSTR Path = StrCat2(View.IsUpper ? View.Upper : View.Lower, Stream);
        R = Path ? QueryNamedSecurity(Path, !View.IsUpper, Attributes, Sd, Size)
                 : STATUS_NO_MEMORY;
        free(Path);
      }
    }
    FreeStreamView(&View);
    return R;
  }
  if (ReservedMetadataPath(Name))
    return STATUS_OBJECT_NAME_NOT_FOUND;
  NTSTATUS Prefix = CheckLinkParents(Fs, Name, Attributes);
  if (Prefix != STATUS_SUCCESS)
    return Prefix;
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Upper)
    return STATUS_NO_MEMORY;
  NTSTATUS R = QueryNamedSecurity(Upper, FALSE, Attributes, Sd, Size);
  if (R != STATUS_OBJECT_NAME_NOT_FOUND && R != STATUS_OBJECT_PATH_NOT_FOUND)
    goto Done;

  BOOLEAN Hidden;
  NTSTATUS Visibility = QueryLowerHidden(Name, TRUE, &Hidden);
  if (!NT_SUCCESS(Visibility))
    R = Visibility;
  if (!NT_SUCCESS(Visibility) || Hidden)
    goto Done;
  PWSTR Lower = StrCat2(g_LowerRoot, Name);
  if (!Lower) {
    R = STATUS_NO_MEMORY;
    goto Done;
  }
  R = QueryNamedSecurity(Lower, TRUE, Attributes, Sd, Size);
  free(Lower);

  /* Only a missing lower parent can require checking the upper parent.
     A successful lower lookup and whiteouts never need this extra I/O. */
  if (R == STATUS_OBJECT_PATH_NOT_FOUND) {
    PWSTR Last = wcsrchr(Upper, L'\\');
    if (Last) {
      if (Last >= Upper + wcslen(g_UpperRoot))
        *Last = L'\0';
      DWORD Attr = GetFileAttributesW(Upper);
      if (Attr != INVALID_FILE_ATTRIBUTES && (Attr & FILE_ATTRIBUTE_DIRECTORY))
        R = STATUS_OBJECT_NAME_NOT_FOUND;
    }
  }

Done:
  free(Upper);
  return R;
}

static NTSTATUS OvlGetSecurity(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                               PSECURITY_DESCRIPTOR Sd, SIZE_T *Size) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  return !Desc->UpperExists && !g_LowerHasAcls
             ? ReadPathSecurity(g_UpperRoot, Sd, Size)
             : ReadSecurity(Desc->Handle, Sd, Size);
}

/* A lower relative link must become a complete upper link, not a copy of
   its target. Apply the edit while staged; a failed edit or rename must
   leave the lower link visible and never adopt an existing upper entry. */
static NTSTATUS SetLowerLinkDacl(OVL_DESC *Desc, SECURITY_INFORMATION Info,
                                 PSECURITY_DESCRIPTOR Sd) {
  if (!(Desc->GrantedAccess & WRITE_DAC))
    return STATUS_ACCESS_DENIED;
  if (!(Info & DACL_SECURITY_INFORMATION) ||
      (Info & ~(DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION)))
    return STATUS_NOT_SUPPORTED;

  LINK_BUFFER Data;
  SIZE_T Size = sizeof Data;
  BOOLEAN Opaque;
  NTSTATUS R = ReadLinkObject(Desc->Handle, Desc->RelName, !(Desc->GrantedAccess & SYNCHRONIZE),
                              &Data, &Size, &Opaque);
  if (!NT_SUCCESS(R))
    return R;
  if (Opaque || Data.Data.ReparseTag != IO_REPARSE_TAG_SYMLINK ||
      Data.Data.SymbolicLinkReparseBuffer.Flags != SYMLINK_FLAG_RELATIVE)
    return STATUS_NOT_SUPPORTED;

  R = EnsureUpperParents(Desc->RelName);
  if (!NT_SUCCESS(R))
    return R;
  HANDLE H;
  R = StageLowerLink(Desc, &Data, (DWORD)Size, &H);
  if (!NT_SUCCESS(R))
    return R;
  if (!SetKernelObjectSecurity(H, Info, Sd))
    R = W32Err(GetLastError());
  if (NT_SUCCESS(R))
    R = RenameUpperHandle(H, Desc->UpperPath, FALSE);
  if (!NT_SUCCESS(R)) {
    DiscardLinkStage(H);
    return R;
  }
  CloseHandle(Desc->Handle);
  Desc->Handle = H;
  Desc->UpperExists = TRUE;
  return STATUS_SUCCESS;
}

static NTSTATUS OvlSetSecurity(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                               SECURITY_INFORMATION Info, PSECURITY_DESCRIPTOR Sd) {
  (void)Fs;
  if (Info & ~(OVL_SEC | PROTECTED_DACL_SECURITY_INFORMATION |
               UNPROTECTED_DACL_SECURITY_INFORMATION))
    return STATUS_NOT_SUPPORTED;
  OVL_DESC *Desc = FileContext;
  /* An upper handle already identifies the link itself, not its target. */
  if (Desc->IsLink && !Desc->UpperExists)
    return SetLowerLinkDacl(Desc, Info, Sd);
  if (!Desc->UpperExists) {
    NTSTATUS R = EnsureUpperWritable(Desc);
    if (!NT_SUCCESS(R))
      return R;
  }
  return SetKernelObjectSecurity(Desc->Handle, Info, Sd)
             ? STATUS_SUCCESS : W32Err(GetLastError());
}

/* Undo an unsuccessful create without removing a different entry.
   Some backing filesystems cannot reopen a directory by handle. */
static VOID RollbackCreate(OVL_DESC *Desc) {
  HANDLE H = Desc->Handle;
  DWORD Flags = FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT |
                (Desc->IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
  if (!(Desc->GrantedAccess & DELETE))
    H = ReOpenFile(H, DELETE, OVL_SHARE, Flags);
  FILE_DISPOSITION_INFO Disposition = {TRUE};
  if (H != INVALID_HANDLE_VALUE) {
    BOOL Done = SetFileInformationByHandle(H, FileDispositionInfo, &Disposition, sizeof Disposition);
    if (H != Desc->Handle)
      CloseHandle(H);
    if (Done)
      return;
  }

  /* A pathname fallback must identify the same object, and must not follow a link. */
  H = CreateFileW(Desc->UpperPath, DELETE | FILE_READ_ATTRIBUTES, OVL_SHARE, NULL,
                  OPEN_EXISTING, Flags, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return;
  BY_HANDLE_FILE_INFORMATION Original, Candidate;
  if (GetFileInformationByHandle(Desc->Handle, &Original) &&
      GetFileInformationByHandle(H, &Candidate) &&
      (Original.nFileIndexHigh || Original.nFileIndexLow) &&
      Original.dwVolumeSerialNumber == Candidate.dwVolumeSerialNumber &&
      Original.nFileIndexHigh == Candidate.nFileIndexHigh &&
      Original.nFileIndexLow == Candidate.nFileIndexLow)
    SetFileInformationByHandle(H, FileDispositionInfo, &Disposition, sizeof Disposition);
  CloseHandle(H);
}

/* Forward initial allocation and EAs as part of the backing FILE_CREATE. */
static NTSTATUS CreateBackingFile(PCWSTR Path, UINT32 Options, UINT32 Access,
                                  UINT32 Attr, PSECURITY_DESCRIPTOR Sd, UINT64 Size,
                                  PVOID Ea, ULONG EaLength, ULONG Share, PHANDLE Handle) {
  if (wcsncmp(Path, L"\\\\?\\", 4) && wcsncmp(Path, L"\\\\.\\", 4))
    return STATUS_OBJECT_PATH_SYNTAX_BAD;
  SIZE_T NameChars = wcslen(Path);
  if (NameChars > (USHRT_MAX / sizeof(WCHAR)) - 1)
    return STATUS_NAME_TOO_LONG;
  if (Size > MAXLONGLONG)
    return STATUS_INVALID_PARAMETER;

  /* NormalizeRootDir supplies an extended DOS/device prefix. Both
     spellings map to the NT DOS-device namespace, including UNC paths. */
  PWSTR NtPath = StrCat2(L"\\??\\", Path + 4);
  if (!NtPath)
    return STATUS_NO_MEMORY;
  UNICODE_STRING Name;
  Name.Length = (USHORT)(NameChars * sizeof(WCHAR));
  Name.MaximumLength = Name.Length + sizeof(WCHAR);
  Name.Buffer = NtPath;
  OBJECT_ATTRIBUTES Obj;
  InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, NULL, Sd);
  IO_STATUS_BLOCK Io = {0};
  LARGE_INTEGER Allocation;
  Allocation.QuadPart = (LONGLONG)Size;
  BOOLEAN IsDir = !!(Options & FILE_DIRECTORY_FILE);
  ULONG CreateOptions = (IsDir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
      (Options & (FILE_WRITE_THROUGH | FILE_NO_EA_KNOWLEDGE)) |
      FILE_OPEN_REPARSE_POINT;
  if (Access & SYNCHRONIZE)
    CreateOptions |= FILE_SYNCHRONOUS_IO_NONALERT;
  NTSTATUS R = g_NtCreate(Handle, Access, &Obj, &Io,
                          !IsDir && Size ? &Allocation : NULL,
                          Attr ? Attr : FILE_ATTRIBUTE_NORMAL, Share,
                          FILE_CREATE, CreateOptions, Ea, EaLength);
  free(NtPath);
  return R;
}

static NTSTATUS OpenNamedStream(FSP_FILE_SYSTEM *Fs, PCWSTR Name, PCWSTR Suffix,
                                 UINT32 Options, UINT32 Access, BOOLEAN Create,
                                 BOOLEAN Write, UINT64 Allocation,
                                 PVOID *Context, FSP_FSCTL_FILE_INFO *Info) {
  STREAM_VIEW View = {0};
  NTSTATUS R = LookupStreamBase(Fs, Name, Suffix, &View);
  HANDLE H = INVALID_HANDLE_VALUE;
  PWSTR Upper = NULL, Lower = NULL;
  if (!NT_SUCCESS(R))
    goto done;
  if (Options & FILE_DIRECTORY_FILE) {
    R = STATUS_NOT_A_DIRECTORY;
    goto done;
  }

  Upper = StrCat2(View.Upper, Suffix);
  Lower = View.Lower && g_LowerHasStreams ? StrCat2(View.Lower, Suffix) : NULL;
  if (!Upper || (View.Lower && g_LowerHasStreams && !Lower)) {
    R = STATUS_NO_MEMORY;
    goto done;
  }
  if (!View.IsUpper && (Create || Write)) {
    /* Check the stream before materializing its base on an OPEN miss or a
       CREATE collision. The upper base then owns all stream visibility. */
    if (Lower) {
      HANDLE Existing = OpenUnderlying(Lower, View.IsDirectory, SYNCHRONIZE,
                                       FILE_OPEN_REPARSE_POINT);
      DWORD Error = Existing == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
      if (Existing != INVALID_HANDLE_VALUE)
        CloseHandle(Existing);
      if (!Create && Error != ERROR_SUCCESS) {
        R = W32Err(Error);
        goto done;
      }
      if (Create && !MissingPath(Error)) {
        R = Error == ERROR_SUCCESS ? STATUS_OBJECT_NAME_COLLISION : W32Err(Error);
        goto done;
      }
    } else if (!Create) {
      R = STATUS_OBJECT_NAME_NOT_FOUND;
      goto done;
    }
    R = EnsureUpperParents(View.Rel);
    if (NT_SUCCESS(R))
      R = CopyUpPath(View.Lower, View.Upper);
    if (!NT_SUCCESS(R))
      goto done;
    View.IsUpper = TRUE;
  }

  if (!View.IsUpper && !Lower) {
    R = STATUS_OBJECT_NAME_NOT_FOUND;
    goto done;
  }
  OVL_DESC *Desc = AllocDesc(Name, Upper, Lower, INVALID_HANDLE_VALUE, FALSE,
                            View.IsUpper, INVALID_FILE_ATTRIBUTES);
  Upper = Lower = NULL; /* AllocDesc takes ownership even on failure. */
  if (!Desc) {
    R = STATUS_NO_MEMORY;
    goto done;
  }
  Desc->IsStream = TRUE;
  Desc->StreamOnDirectory = View.IsDirectory;
  Desc->WriteThrough = !!(Options & FILE_WRITE_THROUGH);
  Desc->GrantedAccess = Access;
  if (Create && Allocation) {
    R = CreateBackingFile(Desc->UpperPath, Options, Access, FILE_ATTRIBUTE_NORMAL,
                          NULL, Allocation, NULL, 0, OVL_SHARE, &H);
    if (!NT_SUCCESS(R)) {
      FreeDesc(Desc);
      goto done;
    }
  } else if (Create) {
    DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT |
        (View.IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
    if (!(Access & SYNCHRONIZE))
      Flags |= FILE_FLAG_OVERLAPPED;
    if (Options & FILE_WRITE_THROUGH)
      Flags |= FILE_FLAG_WRITE_THROUGH;
    H = CreateFileW(Desc->UpperPath, Access, OVL_SHARE, NULL, CREATE_NEW, Flags, NULL);
  } else
    H = OpenUnderlying(View.IsUpper ? Desc->UpperPath : Desc->LowerPath, View.IsDirectory, Access,
                       Options | FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE) {
    R = W32Err(GetLastError());
    FreeDesc(Desc);
    goto done;
  }

  R = GetFileInfoFromHandle(H, Info);
  if (NT_SUCCESS(R))
    Info->FileAttributes &= ~FILE_ATTRIBUTE_DIRECTORY;
  if (!NT_SUCCESS(R)) {
    CloseHandle(H);
    if (Create)
      DeleteFileW(Desc->UpperPath);
    FreeDesc(Desc);
    goto done;
  }

  Desc->Handle = H;
  SetOpenedName(H, Name, Info);
  *Context = Desc;

done:
  free(Upper);
  free(Lower);
  FreeStreamView(&View);
  return R;
}

/* 创建新文件或目录 */
static NTSTATUS OvlCreateCore(FSP_FILE_SYSTEM *Fs, PCWSTR FileName,
                          UINT32 CreateOptions, UINT32 GrantedAccess,
                          UINT32 FileAttributes,
                          PSECURITY_DESCRIPTOR SecurityDescriptor,
                          UINT64 AllocationSize, PVOID Ea, ULONG EaLength,
                          PVOID *PFileContext, FSP_FSCTL_FILE_INFO *FileInfo) {
  if (EaLength && !g_UpperHasEas)
    return STATUS_EAS_NOT_SUPPORTED;
  PCWSTR Stream = StreamSuffix(FileName);
  if (Stream)
    return EaLength ? STATUS_EAS_NOT_SUPPORTED :
        OpenNamedStream(Fs, FileName, Stream, CreateOptions, GrantedAccess,
                        TRUE, TRUE, AllocationSize, PFileContext, FileInfo);
  if (ReservedMetadataPath(FileName))
    return STATUS_ACCESS_DENIED;
  PWSTR Upper = StrCat2(g_UpperRoot, FileName);
  if (!Upper)
    return STATUS_NO_MEMORY;
  DWORD UpperAttr;
  NTSTATUS R = QueryPathAttributes(Upper, &UpperAttr);
  if (!NT_SUCCESS(R) || UpperAttr != INVALID_FILE_ATTRIBUTES) {
    free(Upper);
    return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_COLLISION : R;
  }

  BOOLEAN ParentHidden;
  R = QueryLowerHidden(FileName, FALSE, &ParentHidden);
  PWSTR Lower = NULL;
  DWORD LowerAttr = INVALID_FILE_ATTRIBUTES;
  if (NT_SUCCESS(R) && !ParentHidden) {
    Lower = StrCat2(g_LowerRoot, FileName);
    R = Lower ? QueryPathAttributes(Lower, &LowerAttr) : STATUS_NO_MEMORY;
    if (LowerAttr == INVALID_FILE_ATTRIBUTES) {
      free(Lower);
      Lower = NULL;
    }
  }
  if (NT_SUCCESS(R) && Lower) {
    /* An exact whiteout permits recreating the name as either type. Keep
       the lower attributes for files so a later delete hides it again. */
    BOOLEAN Hidden;
    R = QueryWhiteout(FileName, &Hidden);
    if (NT_SUCCESS(R) && !Hidden)
      R = STATUS_OBJECT_NAME_COLLISION;
  }
  BOOLEAN IsDir = (CreateOptions & FILE_DIRECTORY_FILE) != 0;
  if (NT_SUCCESS(R))
    R = EnsureUpperParents(FileName);
  if (!NT_SUCCESS(R)) {
    free(Upper);
    free(Lower);
    return R;
  }

  /* An exact whiteout is retained for a replacement directory. */
  if (IsDir) {
    free(Lower);
    Lower = NULL;
    LowerAttr = INVALID_FILE_ATTRIBUTES;
  }

  OVL_DESC *d = AllocDesc(FileName, Upper, Lower, INVALID_HANDLE_VALUE, IsDir, TRUE, LowerAttr);
  if (!d)
    return STATUS_NO_MEMORY;
  d->GrantedAccess = GrantedAccess;

  SECURITY_ATTRIBUTES Sa = {sizeof Sa, SecurityDescriptor, FALSE};
  DWORD Flags = FileAttributes ? FileAttributes : FILE_ATTRIBUTE_NORMAL;
  if (IsDir)
    Flags = (Flags & ~FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_DIRECTORY |
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_POSIX_SEMANTICS;
  if (CreateOptions & FILE_WRITE_THROUGH)
    Flags |= FILE_FLAG_WRITE_THROUGH;
  if (!(GrantedAccess & SYNCHRONIZE))
    Flags |= FILE_FLAG_OVERLAPPED;
  HANDLE h = INVALID_HANDLE_VALUE;
  if (EaLength || (!IsDir && AllocationSize))
    R = CreateBackingFile(Upper, CreateOptions, GrantedAccess, FileAttributes, SecurityDescriptor,
                          AllocationSize, Ea, EaLength, OVL_SHARE, &h);
  else {
    h = CreateFileW(Upper, GrantedAccess, OVL_SHARE, &Sa, CREATE_NEW, Flags, 0);
    if (h == INVALID_HANDLE_VALUE)
      R = W32Err(GetLastError());
  }
  if (!NT_SUCCESS(R)) {
    FreeDesc(d);
    return R;
  }
  d->Handle = h;

  R = GetFileInfoFromHandle(h, FileInfo);
  if (!NT_SUCCESS(R)) {
    RollbackCreate(d);
    FreeDesc(d);
    return R;
  }
  if (!IsDir)
    RemoveWhiteout(FileName);
  SetOpenedName(h, FileName, FileInfo);
  *PFileContext = d;
  return STATUS_SUCCESS;
}

static NTSTATUS OvlCreate(FSP_FILE_SYSTEM *Fs, PCWSTR FileName, UINT32 Options,
                          UINT32 Access, UINT32 Attr, PSECURITY_DESCRIPTOR Sd,
                          UINT64 Allocation, PVOID *Context,
                          FSP_FSCTL_FILE_INFO *Info) {
  return OvlCreateCore(Fs, FileName, Options, Access, Attr, Sd, Allocation, NULL, 0, Context, Info);
}

/* Preserve FILE_NO_EA_KNOWLEDGE for existing objects, before copy-up. */
static NTSTATUS CheckEaKnowledge(PCWSTR Path, BOOLEAN IsDir) {
  HANDLE H = OpenUnderlying(Path, IsDir, FILE_READ_EA | SYNCHRONIZE, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  PBYTE Buffer = malloc(OVL_EA_CAPACITY);
  ULONG Length;
  NTSTATUS R = Buffer ? QueryBackingEas(H, Buffer, OVL_EA_CAPACITY, &Length) : STATUS_NO_MEMORY;
  CloseHandle(H);
  if (NT_SUCCESS(R)) {
    for (ULONG Offset = 0; Offset < Length;) {
      const ULONG Header = FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName);
      PFILE_FULL_EA_INFORMATION Entry = (PVOID)(Buffer + Offset);
      if (Length - Offset < Header ||
          Length - Offset < Header + 1u + Entry->EaNameLength + Entry->EaValueLength) {
        R = STATUS_EA_LIST_INCONSISTENT;
        break;
      }
      if (Entry->Flags & FILE_NEED_EA) {
        R = STATUS_ACCESS_DENIED;
        break;
      }
      ULONG Next = Entry->NextEntryOffset;
      if (!Next)
        break;
      if (Next < Header || (Next & 3) || Next >= Length - Offset) {
        R = STATUS_EA_LIST_INCONSISTENT;
        break;
      }
      Offset += Next;
    }
  }
  free(Buffer);
  return R;
}

/* 打开现有文件或目录 (处理只读透传和写时复制) */
static NTSTATUS OvlOpen(FSP_FILE_SYSTEM *Fs, PCWSTR FileName,
                        UINT32 CreateOptions, UINT32 GrantedAccess,
                        PVOID *PFileContext, FSP_FSCTL_FILE_INFO *FileInfo) {
  BOOLEAN Writable =
      (GrantedAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA |
                        FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | WRITE_DAC | WRITE_OWNER)) != 0;
  PCWSTR Stream = StreamSuffix(FileName);
  if (Stream)
    return OpenNamedStream(Fs, FileName, Stream, CreateOptions, GrantedAccess,
                           FALSE, Writable || (GrantedAccess & DELETE), 0,
                           PFileContext, FileInfo);
  if (ReservedMetadataPath(FileName))
    return STATUS_OBJECT_NAME_NOT_FOUND;
  /* A path with an unresolved intermediate link must go back through
     WinFsp/Windows, never through a backing open on this process's token. */
  NTSTATUS Prefix = CheckLinkParents(Fs, FileName, NULL);
  if (Prefix != STATUS_SUCCESS)
    return Prefix == STATUS_REPARSE ? STATUS_REPARSE_POINT_NOT_RESOLVED : Prefix;
  PWSTR Upper = StrCat2(g_UpperRoot, FileName);
  if (!Upper)
    return STATUS_NO_MEMORY;

  HANDLE h = OpenUnderlying(Upper, TRUE, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
  BOOLEAN UpperExists = h != INVALID_HANDLE_VALUE;
  if (!UpperExists) {
    DWORD Error = GetLastError();
    if (!MissingPath(Error)) {
      free(Upper);
      return W32Err(Error);
    }
  }
  PWSTR Lower = 0;
  DWORD LowerAttr = INVALID_FILE_ATTRIBUTES;
  BOOLEAN Copied = FALSE;
  BOOLEAN Hidden;
  NTSTATUS R = QueryLowerHidden(FileName, TRUE, &Hidden);
  if (!NT_SUCCESS(R)) {
    if (UpperExists)
      CloseHandle(h);
    free(Upper);
    return R;
  }

  if (UpperExists) {
    if (g_UpperHasEas && (CreateOptions & FILE_NO_EA_KNOWLEDGE)) {
      R = CheckEaKnowledge(Upper, TRUE);
      if (!NT_SUCCESS(R)) {
        CloseHandle(h);
        free(Upper);
        return R;
      }
    }
    if (!Hidden)
      LowerAttr = GetLowerAttributes(FileName, &Lower);
  } else {
    if (Hidden) {
      free(Upper);
      return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    Lower = StrCat2(g_LowerRoot, FileName);
    if (!Lower) {
      free(Upper);
      return STATUS_NO_MEMORY;
    }
    /* A true file-only read can get metadata from the opened handle.
       Keep the access check and avoid backup semantics for regular files.
       On any failed open, retain the existing type check and error path. */
    if (!(g_LowerHasEas && (CreateOptions & FILE_NO_EA_KNOWLEDGE)) &&
        !Writable && (GrantedAccess & FILE_READ_ATTRIBUTES) &&
        (CreateOptions & (FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE)) == FILE_NON_DIRECTORY_FILE) {
      h = OpenUnderlying(Lower, FALSE, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
      if (h != INVALID_HANDLE_VALUE)
        goto Opened;
    }

    R = QueryPathAttributes(Lower, &LowerAttr);
    if (!NT_SUCCESS(R) || LowerAttr == INVALID_FILE_ATTRIBUTES) {
      free(Upper);
      free(Lower);
      return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_NOT_FOUND : R;
    }
    BOOLEAN IsDir = (LowerAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if ((LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT) &&
        !(CreateOptions & FILE_OPEN_REPARSE_POINT)) {
      free(Upper);
      free(Lower);
      return STATUS_REPARSE_POINT_NOT_RESOLVED;
    }

    if (g_LowerHasEas && (CreateOptions & FILE_NO_EA_KNOWLEDGE) &&
        !(LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT)) {
      R = CheckEaKnowledge(Lower, IsDir);
      if (!NT_SUCCESS(R)) {
        free(Upper);
        free(Lower);
        return R;
      }
    }

    if (Writable && !(LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT)) {
      /* 写打开 => 立即 copy-up */
      R = EnsureUpperParents(FileName);
      if (NT_SUCCESS(R))
        R = CopyUpPath(Lower, Upper);
      if (!NT_SUCCESS(R)) {
        free(Upper);
        free(Lower);
        return R;
      }
      h = OpenUnderlying(Upper, IsDir, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
      if (h == INVALID_HANDLE_VALUE) {
        R = W32Err(GetLastError());
        free(Upper);
        free(Lower);
        return R;
      }
      RemoveWhiteout(FileName);
      Copied = TRUE;
    } else {
      /* 只读打开 => 直接透传 lower 层句柄, 零拷贝 */
      h = OpenUnderlying(Lower, IsDir, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
      if (h == INVALID_HANDLE_VALUE) {
        R = W32Err(GetLastError());
        free(Upper);
        free(Lower);
        return R;
      }
    }
  }

Opened:
  R = GetFileInfoFromHandle(h, FileInfo);
  if (!NT_SUCCESS(R)) {
    CloseHandle(h);
    free(Upper);
    free(Lower);
    return R;
  }

  BOOLEAN IsDir = (FileInfo->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if ((CreateOptions & FILE_DELETE_ON_CLOSE) &&
      (FileInfo->FileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY |
                                   FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_READONLY) {
    CloseHandle(h);
    free(Upper);
    free(Lower);
    return STATUS_CANNOT_DELETE;
  }
  if (!UpperExists && LowerAttr == INVALID_FILE_ATTRIBUTES)
    LowerAttr = FileInfo->FileAttributes; /* Fast lower open used the handle. */
  OVL_DESC *d = AllocDesc(FileName, Upper, Lower, h, IsDir,
                          UpperExists || Copied, LowerAttr);
  if (!d) {
    CloseHandle(h);
    return STATUS_NO_MEMORY;
  }

  d->IsLink = (FileInfo->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  if (d->IsLink && (!(CreateOptions & FILE_OPEN_REPARSE_POINT) ||
                    !SupportedRawTag(FileInfo->ReparseTag))) {
    FreeDesc(d);
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  }
  d->WriteThrough = !!(CreateOptions & FILE_WRITE_THROUGH);
  d->GrantedAccess = GrantedAccess;
  /* FILE_NAME_NORMALIZED can follow the link; keep the link name. */
  if (d->IsLink) {
    FSP_FSCTL_OPEN_FILE_INFO *OpenInfo = FspFileSystemGetOpenFileInfo(FileInfo);
    SIZE_T Bytes = wcslen(FileName) * sizeof(WCHAR);
    if (Bytes <= OpenInfo->NormalizedNameSize) {
      memcpy(OpenInfo->NormalizedName, FileName, Bytes);
      OpenInfo->NormalizedNameSize = (UINT16)Bytes;
    }
  } else
    SetOpenedName(h, FileName, FileInfo);
  *PFileContext = d;
  return STATUS_SUCCESS;
}

/* Let the writable backing filesystem perform the actual overwrite.
   The empty relative name reopens the existing object, never a replacement
   at its former path. A failed overwrite leaves our original handle alone. */
static NTSTATUS OvlOverwriteEx(FSP_FILE_SYSTEM *Fs, PVOID Context, UINT32 Attr,
                               BOOLEAN Replace, UINT64 Allocation,
                               PFILE_FULL_EA_INFORMATION Ea, ULONG Length,
                               FSP_FSCTL_FILE_INFO *Info) {
  (void)Fs;
  OVL_DESC *Desc = Context;
  if (Length && (!g_UpperHasEas || Desc->IsStream || Desc->IsLink || Desc->IsDirectory))
    return STATUS_EAS_NOT_SUPPORTED;
  if (Allocation > MAXLONGLONG)
    return STATUS_INVALID_PARAMETER;
  NTSTATUS R = EnsureUpperWritable(Desc);
  if (!NT_SUCCESS(R))
    return R;

  UNICODE_STRING Name = {0};
  Name.Buffer = L"";
  OBJECT_ATTRIBUTES Obj;
  InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, Desc->Handle, NULL);
  IO_STATUS_BLOCK Io = {0};
  LARGE_INTEGER Size;
  Size.QuadPart = (LONGLONG)Allocation;
  ULONG Access = Desc->GrantedAccess | (Replace ? DELETE : FILE_WRITE_DATA);
  ULONG Options = FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT |
      (Desc->WriteThrough ? FILE_WRITE_THROUGH : 0);
  if (Access & SYNCHRONIZE)
    Options |= FILE_SYNCHRONOUS_IO_NONALERT;
  HANDLE H;
  R = g_NtCreate(&H, Access, &Obj, &Io, &Size, Attr, OVL_SHARE,
                 Replace ? FILE_SUPERSEDE : FILE_OVERWRITE, Options, Ea, Length);
  if (!NT_SUCCESS(R))
    return R;
  CloseHandle(Desc->Handle);
  Desc->Handle = H;
  return GetFileInfoFromHandle(H, Info);
}

static NTSTATUS OvlOverwrite(FSP_FILE_SYSTEM *Fs, PVOID Context, UINT32 Attr,
                             BOOLEAN Replace, UINT64 Allocation, FSP_FSCTL_FILE_INFO *Info) {
  return OvlOverwriteEx(Fs, Context, Attr, Replace, Allocation, NULL, 0, Info);
}

/* 删除空 upper 目录。只清理 whiteout，绝不递归删除用户文件。 */
static BOOLEAN RemoveEmptyUpperDirectory(PCWSTR DirPath) {
  PWSTR Dir = StrCat3(DirPath, L"\\", WHITEOUT_DIR);
  if (!Dir)
    return FALSE;
  BOOLEAN Ok = ClearWhiteouts(Dir);
  free(Dir);
  return Ok && RemoveDirectoryW(DirPath);
}

static NTSTATUS RenameUpperPosix(HANDLE Source, PCWSTR To, ULONG Flags);

/* Move the complete directory before clearing any child marker. A failed
   move leaves the original directory and markers in place. */
static NTSTATUS StageDirectoryRemoval(PCWSTR DirPath, HANDLE PosixHandle) {
  PWSTR Dir;
  NTSTATUS R = EnsureStageDirectory(&Dir);
  if (!NT_SUCCESS(R))
    return R;
  for (int I = 0; I < 16; ++I) {
    PWSTR Stage = NewStagePath(Dir, L".dir");
    if (!Stage) {
      R = STATUS_NO_MEMORY;
      break;
    }
    if (PosixHandle)
      R = RenameUpperPosix(PosixHandle, Stage, 2 /* POSIX, no replace */);
    else
      R = MoveFileExW(DirPath, Stage, MOVEFILE_WRITE_THROUGH) ? STATUS_SUCCESS : W32Err(GetLastError());
    if (NT_SUCCESS(R))
      RemoveEmptyUpperDirectory(Stage); /* Retry residual cleanup on mount. */
    free(Stage);
    if (R != STATUS_OBJECT_NAME_COLLISION)
      break;
  }
  free(Dir);
  return R;
}

static BOOLEAN DeleteUpperDirectory(PCWSTR DirPath) {
  PWSTR Markers = StrCat3(DirPath, L"\\", WHITEOUT_DIR);
  if (!Markers)
    return FALSE;
  DWORD Attr;
  NTSTATUS R = QueryPathAttributes(Markers, &Attr);
  free(Markers);
  if (!NT_SUCCESS(R))
    return FALSE;
  if (Attr == INVALID_FILE_ATTRIBUTES)
    return RemoveDirectoryW(DirPath);
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
    return FALSE;
  return NT_SUCCESS(StageDirectoryRemoval(DirPath, NULL));
}

static BOOLEAN CanChangeReparsePoint(const OVL_DESC *Desc, PCWSTR Name) {
  return !Desc->IsStream && Desc->UpperExists && Name[0] == L'\\' && Name[1] &&
         !ReservedMetadataPath(Name);
}

static NTSTATUS OvlSetReparsePoint(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                   PWSTR Name, PVOID Buffer, SIZE_T Size) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  if (!CanChangeReparsePoint(Desc, Name))
    return STATUS_NOT_SUPPORTED;
  if (Size > MAXIMUM_REPARSE_DATA_BUFFER_SIZE)
    return STATUS_IO_REPARSE_DATA_INVALID;
  const REPARSE_DATA_BUFFER *Original = Buffer;
  NTSTATUS R = ValidateRawLink(Original, (DWORD)Size);
  if (!NT_SUCCESS(R))
    return R;

  LINK_BUFFER Stored;
  BOOLEAN Opaque = Original->ReparseTag != IO_REPARSE_TAG_SYMLINK;
  if (Original->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT && !Desc->IsDirectory)
    return STATUS_NOT_A_DIRECTORY;
  if (!Opaque) {
    PCWSTR Target;
    SIZE_T Characters;
    R = GetLinkTarget(Original, (DWORD)Size, &Target, &Characters);
    if (!NT_SUCCESS(R))
      return R;
    DWORD Flags = Original->SymbolicLinkReparseBuffer.Flags;
    if (Flags == SYMLINK_FLAG_RELATIVE) {
      /* A single leading separator is drive-root-relative. Only a drive
         mount owns that root; a directory mount does not. */
      BOOLEAN DriveRoot = g_MountRoot && wcslen(g_MountRoot) == 6 &&
                          g_MountRoot[5] == L':' && Characters > 1 && Target[0] == L'\\';
      if (DriveRoot) {
        R = ValidateLinkPath(Target + 1, Characters - 1, 0, TRUE);
        Opaque = R == STATUS_IO_REPARSE_TAG_NOT_HANDLED;
        if (NT_SUCCESS(R)) {
          Size = sizeof Stored;
          R = BuildLink(&Stored.Data, &Size, ROOT_LINK_PREFIX L"\\",
                        ROOT_LINK_CHARS + 1, 0, Target + 1, Characters - 1);
          Buffer = &Stored;
        }
      } else {
        R = ValidateLinkPath(Target, Characters, LinkParentDepth(Name), FALSE);
        Opaque = R == STATUS_IO_REPARSE_TAG_NOT_HANDLED;
      }
    } else if (Flags == 0) {
      /* Interpret only a verified spelling beneath the configured mount.
         Everything else is kept as an opaque record, not followed. */
      PCWSTR Mounted = g_MountRoot ? g_MountRoot + 4 : NULL;
      SIZE_T Prefix = Mounted ? wcslen(Mounted) : 0;
      Opaque = !Prefix || Characters <= 4 + Prefix + 1 ||
          (wcsncmp(Target, L"\\??\\", 4) && wcsncmp(Target, L"\\\\?\\", 4)) ||
          CompareStringOrdinal(Target + 4, (int)Prefix, Mounted, (int)Prefix,
                               TRUE) != CSTR_EQUAL || Target[4 + Prefix] != L'\\';
      if (!Opaque) {
        Target += 4 + Prefix + 1;
        Characters -= 4 + Prefix + 1;
        R = ValidateLinkPath(Target, Characters, 0, TRUE);
        Opaque = R == STATUS_IO_REPARSE_TAG_NOT_HANDLED;
        if (NT_SUCCESS(R)) {
          Size = sizeof Stored;
          R = BuildLink(&Stored.Data, &Size, ROOT_LINK_PREFIX L"\\",
                        ROOT_LINK_CHARS + 1, 0, Target, Characters);
          Buffer = &Stored;
        }
      }
    } else
      return STATUS_IO_REPARSE_DATA_INVALID;
  }
  if (Opaque) {
    R = WrapOpaqueLink(Original, Size, &Stored, &Size);
    Buffer = &Stored;
  }
  if (!NT_SUCCESS(R))
    return R;

  FILE_ATTRIBUTE_TAG_INFO Tag;
  if (!GetFileInformationByHandleEx(Desc->Handle, FileAttributeTagInfo, &Tag, sizeof Tag))
    return W32Err(GetLastError());
  if (Tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    if (Tag.ReparseTag != ((REPARSE_DATA_BUFFER *)Buffer)->ReparseTag)
      return STATUS_IO_REPARSE_TAG_MISMATCH;
    if (Tag.ReparseTag == OPAQUE_GUID_TAG) {
      LINK_BUFFER Previous;
      SIZE_T PreviousSize;
      BOOLEAN WasOpaque;
      R = ReadLinkObject(Desc->Handle, Name, !(Desc->GrantedAccess & SYNCHRONIZE),
                         &Previous, &PreviousSize, &WasOpaque);
      if (!NT_SUCCESS(R))
        return R;
      if (Previous.Data.ReparseTag != Original->ReparseTag)
        return STATUS_IO_REPARSE_TAG_MISMATCH;
      const REPARSE_GUID_DATA_BUFFER *Before = (const void *)&Previous;
      const REPARSE_GUID_DATA_BUFFER *After = (const void *)Original;
      if (memcmp(&Before->ReparseGuid, &After->ReparseGuid, sizeof(GUID)))
        return STATUS_REPARSE_ATTRIBUTE_CONFLICT;
    }
  } else if (Desc->IsDirectory) {
    OVL_DESC View = *Desc;
    View.IsLink = FALSE;
    PWSTR Temporary;
    R = ResolveMutationLower(&View, &Temporary);
    if (NT_SUCCESS(R))
      R = CheckDelete(&View);
    free(Temporary);
    if (!NT_SUCCESS(R))
      return R;
  } else {
    LARGE_INTEGER Length;
    if (!GetFileSizeEx(Desc->Handle, &Length))
      return W32Err(GetLastError());
    if (Length.QuadPart)
      return STATUS_INVALID_PARAMETER;
  }

  DWORD Bytes = 0;
  R = ReparseControl(Desc->Handle, !(Desc->GrantedAccess & SYNCHRONIZE),
                     FSCTL_SET_REPARSE_POINT, Buffer, (DWORD)Size, NULL, 0, &Bytes);
  if (NT_SUCCESS(R)) {
    Desc->IsLink = TRUE;
    FspFileSystemDeleteDirectoryBuffer(&Desc->DirBuffer);
  }
  return R;
}

static NTSTATUS OvlDeleteReparsePoint(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                      PWSTR Name, PVOID Buffer, SIZE_T Size) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  if (!CanChangeReparsePoint(Desc, Name))
    return STATUS_NOT_SUPPORTED;
  if (Size < REPARSE_DATA_BUFFER_HEADER_SIZE ||
      ((REPARSE_DATA_BUFFER *)Buffer)->ReparseDataLength != 0)
    return STATUS_IO_REPARSE_DATA_INVALID;
  DWORD Requested = ((REPARSE_DATA_BUFFER *)Buffer)->ReparseTag;
  if (!SupportedRawTag(Requested))
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  BOOLEAN Vendor = IsVendorLinkTag(Requested);
  if (Size != (Vendor ? OPAQUE_HEADER : REPARSE_DATA_BUFFER_HEADER_SIZE))
    return STATUS_IO_REPARSE_DATA_INVALID;
  FILE_ATTRIBUTE_TAG_INFO Tag;
  if (!GetFileInformationByHandleEx(Desc->Handle, FileAttributeTagInfo, &Tag, sizeof Tag))
    return W32Err(GetLastError());
  if (!(Tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
    return STATUS_NOT_A_REPARSE_POINT;
  if (Vendor && Tag.ReparseTag == OPAQUE_GUID_TAG) {
    LINK_BUFFER Previous;
    SIZE_T PreviousSize;
    BOOLEAN WasOpaque;
    NTSTATUS R = ReadLinkObject(Desc->Handle, Name, !(Desc->GrantedAccess & SYNCHRONIZE),
                                 &Previous, &PreviousSize, &WasOpaque);
    if (!NT_SUCCESS(R))
      return R;
    if (Previous.Data.ReparseTag != Requested)
      return STATUS_IO_REPARSE_TAG_MISMATCH;
    const REPARSE_GUID_DATA_BUFFER *Before = (const void *)&Previous;
    const REPARSE_GUID_DATA_BUFFER *Delete = Buffer;
    if (memcmp(&Before->ReparseGuid, &Delete->ReparseGuid, sizeof(GUID)))
      return STATUS_REPARSE_ATTRIBUTE_CONFLICT;
  } else if (VisibleLinkTag(Tag.ReparseTag) != Requested)
    return STATUS_IO_REPARSE_TAG_MISMATCH;
  REPARSE_GUID_DATA_BUFFER Wrapped = {0};
  if (Tag.ReparseTag != Requested) {
    Wrapped.ReparseTag = Tag.ReparseTag;
    Wrapped.ReparseGuid = g_OpaqueLinkGuid;
    Buffer = &Wrapped;
    Size = OPAQUE_HEADER;
  }
  DWORD Bytes = 0;
  NTSTATUS R = ReparseControl(Desc->Handle, !(Desc->GrantedAccess & SYNCHRONIZE),
                              FSCTL_DELETE_REPARSE_POINT, Buffer, (DWORD)Size,
                              NULL, 0, &Bytes);
  if (NT_SUCCESS(R)) {
    Desc->IsLink = FALSE;
    FspFileSystemDeleteDirectoryBuffer(&Desc->DirBuffer);
  }
  return R;
}

/* WinFsp holds the file-node locks for last-handle cleanup. The backing
   handle itself can outlive this callback until Close. */
static VOID TrimUpperAllocation(OVL_DESC *Desc) {
  if (!Desc->UpperExists || Desc->IsDirectory || Desc->IsLink || Desc->IsStream)
    return;
  HANDLE H = Desc->Handle;
  FILE_STANDARD_INFO Info;
  if (!GetFileInformationByHandleEx(H, FileStandardInfo, &Info, sizeof Info) ||
      Info.DeletePending || Info.AllocationSize.QuadPart <= Info.EndOfFile.QuadPart)
    return;
  if (!(Desc->GrantedAccess & FILE_WRITE_DATA)) {
    /* Reopen the same object, not its pathname. The backing ACL still applies. */
    H = ReOpenFile(H, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES, OVL_SHARE,
                   FILE_FLAG_OVERLAPPED);
    if (H == INVALID_HANDLE_VALUE)
      return;
    if (!GetFileInformationByHandleEx(H, FileStandardInfo, &Info, sizeof Info)) {
      CloseHandle(H);
      return;
    }
  }
  if (!Info.DeletePending && Info.AllocationSize.QuadPart > Info.EndOfFile.QuadPart) {
    FILE_ALLOCATION_INFO Allocation = {Info.EndOfFile};
    SetFileInformationByHandle(H, FileAllocationInfo, &Allocation, sizeof Allocation);
  }
  if (H != Desc->Handle)
    CloseHandle(H);
}

static VOID DeleteEntry(const OVL_DESC *Desc, BOOLEAN IgnoreReadonly) {
  if (!NT_SUCCESS(CheckDelete(Desc)))
    return;
  if (!Desc->UpperExists) {
    if (Desc->LowerAttributes != INVALID_FILE_ATTRIBUTES)
      MakeWhiteout(Desc->RelName);
    return;
  }

  HANDLE Marker = NULL;
  if (Desc->LowerAttributes != INVALID_FILE_ATTRIBUTES &&
      !NT_SUCCESS(PrepareWhiteout(Desc->RelName, &Marker)))
    return;

  BOOL Deleted;
  if (Desc->IsDirectory) {
    Deleted = Desc->IsLink ? RemoveDirectoryW(Desc->UpperPath) :
                            DeleteUpperDirectory(Desc->UpperPath);
  } else if (IgnoreReadonly) {
    ULONG Disposition = 0x11; /* DELETE | IGNORE_READONLY, not POSIX */
    HANDLE H = Desc->GrantedAccess & DELETE ? Desc->Handle :
        ReOpenFile(Desc->Handle, DELETE, OVL_SHARE, FILE_FLAG_OPEN_REPARSE_POINT);
    Deleted = H != INVALID_HANDLE_VALUE &&
        SetFileInformationByHandle(H, FileDispositionInfoEx, &Disposition, sizeof Disposition);
    if (H != INVALID_HANDLE_VALUE && H != Desc->Handle)
      CloseHandle(H);
  } else {
    /* DeleteFileW performs native name cleanup even while a mapping retains
       the backing data handle. Never modify the target's attributes. */
    Deleted = DeleteFileW(Desc->UpperPath);
  }
  FinishWhiteout(Marker, Deleted ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL);
}


static VOID DeletePosixEntry(OVL_DESC *Desc) {
  OVL_DESC View = *Desc;
  PWSTR Temporary;
  HANDLE Marker = NULL;
  BOOLEAN Stage = FALSE;
  NTSTATUS R = ResolveMutationLower(&View, &Temporary);
  if (NT_SUCCESS(R) && View.IsDirectory) {
    FILE_ATTRIBUTE_TAG_INFO Info;
    if (!GetFileInformationByHandleEx(Desc->Handle, FileAttributeTagInfo, &Info, sizeof Info))
      R = W32Err(GetLastError());
    else if (!(Info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      R = CheckPosixDirectoryDelete(&View, &Stage);
  }
  if (NT_SUCCESS(R) && View.LowerAttributes != INVALID_FILE_ATTRIBUTES)
    R = PrepareWhiteout(View.RelName, &Marker);
  if (NT_SUCCESS(R) && View.UpperExists) {
    ULONG Disposition = Desc->PosixDisposition;
    if (!Desc->PosixDeleteHandle)
      R = STATUS_INVALID_HANDLE;
    else if (Stage)
      R = StageDirectoryRemoval(Desc->UpperPath, Desc->PosixDeleteHandle);
    else if (!SetFileInformationByHandle(Desc->PosixDeleteHandle, FileDispositionInfoEx,
                                         &Disposition, sizeof Disposition))
      R = W32Err(GetLastError());
  }
  /* Closing this same-object handle detaches the name, leaving data
     handles usable. Only then finish or roll back the whiteout. */
  ClearPosixDisposition(Desc);
  R = FinishWhiteout(Marker, R);
  free(Temporary);
  if (NT_SUCCESS(R) && Desc->IsDirectory)
    InterlockedIncrement(&g_DirectoryUnlinkEpoch);
  if (!NT_SUCCESS(R))
    fprintf(stderr, "POSIX unlink cleanup failed: %ls (0x%08lX)\n", Desc->RelName, (ULONG)R);
}

/* 清理文件上下文 (处理删除操作、whiteout 创建及底层 NTFS 维护) */
static VOID OvlCleanup(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PCWSTR FileName,
                       ULONG Flags) {
  (void)Fs;
  (void)FileName;
  OVL_DESC *Desc = FileContext;
  if (!(Flags & FspCleanupDelete)) {
    ClearPosixDisposition(Desc);
    if (Flags & FspCleanupSetAllocationSize)
      TrimUpperAllocation(Desc);
    /* A metadata-only ADS handle cannot service paging I/O. Finish backing
       cleanup now, so its implicit access-time update cannot race a later
       SetFileTime on a different handle while WinFsp queues Close. */
    if (Desc->IsStream && Desc->Handle != INVALID_HANDLE_VALUE &&
        (Desc->GrantedAccess & FILE_WRITE_ATTRIBUTES) &&
        !(Desc->GrantedAccess & ~(FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES |
                                  READ_CONTROL | SYNCHRONIZE))) {
      CloseHandle(Desc->Handle);
      Desc->Handle = INVALID_HANDLE_VALUE;
    }
    return;
  }

  if (Desc->PosixDisposition) {
    DeletePosixEntry(Desc);
    return;
  }

  if (Desc->IsStream) {
    if (Desc->UpperExists) {
      FILE_DISPOSITION_INFO Disposition = {TRUE};
      SetFileInformationByHandle(Desc->Handle, FileDispositionInfo, &Disposition,
                                 sizeof Disposition);
    }
    return; /* Never write a file whiteout for a stream. */
  }

  /* DELETE_ON_CLOSE may reach Cleanup without passing through CanDelete. */
  OVL_DESC View = *Desc;
  PWSTR Temporary;
  BOOLEAN IgnoreReadonly = !View.IsDirectory &&
      TakeIgnoreReadonly(FileName ? FileName : View.RelName);
  if (NT_SUCCESS(ResolveMutationLower(&View, &Temporary)) &&
      NT_SUCCESS(CheckLegacyDelete(&View, IgnoreReadonly)))
    DeleteEntry(&View, IgnoreReadonly);
  free(Temporary);
}

/* 关闭文件并释放描述符资源 */
static VOID OvlClose(FSP_FILE_SYSTEM *Fs, PVOID FileContext) {
  (void)Fs;
  FreeDesc(FileContext);
}

/* Requests with no SYNCHRONIZE use an overlapped handle and their own event. */
static NTSTATUS TransferData(OVL_DESC *Desc, BOOLEAN Write, PVOID Buffer,
                             UINT64 Offset, ULONG Length, PULONG Transferred) {
  OVERLAPPED Ov = {0};
  Ov.Offset = (DWORD)Offset;
  Ov.OffsetHigh = (DWORD)(Offset >> 32);
  if (!(Desc->GrantedAccess & SYNCHRONIZE)) {
    Ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!Ov.hEvent)
      return W32Err(GetLastError());
  }
  BOOL Ok = Write ? WriteFile(Desc->Handle, Buffer, Length, Transferred, &Ov)
                  : ReadFile(Desc->Handle, Buffer, Length, Transferred, &Ov);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  if (Error == ERROR_IO_PENDING) {
    Ok = GetOverlappedResult(Desc->Handle, &Ov, Transferred, TRUE);
    Error = Ok ? ERROR_SUCCESS : GetLastError();
  }
  if (Ov.hEvent)
    CloseHandle(Ov.hEvent);
  return W32Err(Error);
}

/* 读取文件数据 */
static NTSTATUS OvlRead(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PVOID Buffer,
                        UINT64 Offset, ULONG Length, PULONG PBytesTransferred) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  return TransferData(Desc, FALSE, Buffer, Offset, Length, PBytesTransferred);
}

/* 写入文件数据 */
static NTSTATUS OvlWrite(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PVOID Buffer,
                         UINT64 Offset, ULONG Length, BOOLEAN WriteToEndOfFile,
                         BOOLEAN ConstrainedIo, PULONG PBytesTransferred,
                         FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  *PBytesTransferred = 0;
  if (Length == 0)
    return GetFileInfoFromHandle(Desc->Handle, FileInfo);

  if (ConstrainedIo) {
    LARGE_INTEGER fs;
    if (!GetFileSizeEx(Desc->Handle, &fs))
      return W32Err(GetLastError());
    if (WriteToEndOfFile || Offset >= (UINT64)fs.QuadPart)
      return GetFileInfoFromHandle(Desc->Handle, FileInfo);
    UINT64 Remaining = (UINT64)fs.QuadPart - Offset;
    if (Length > Remaining)
      Length = (ULONG)Remaining;
  } else if (WriteToEndOfFile)
    Offset = (UINT64)-1; /* Let the backing filesystem resolve EOF at write time. */

  NTSTATUS R = TransferData(Desc, TRUE, Buffer, Offset, Length, PBytesTransferred);
  if (!NT_SUCCESS(R))
    return R;
  return GetFileInfoFromHandle(Desc->Handle, FileInfo);
}

/* 刷新文件缓冲区到磁盘 */
static NTSTATUS OvlFlush(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                         FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  if (!FileContext)
    return STATUS_SUCCESS; /* 卷刷新: FSD 已刷缓存 */
  OVL_DESC *Desc = FileContext;
  if (!FlushFileBuffers(Desc->Handle))
    return W32Err(GetLastError());
  return GetFileInfoFromHandle(Desc->Handle, FileInfo);
}

static BOOLEAN AddStreamRecord(PVOID Buffer, ULONG Length, PULONG Transferred,
                                PCWSTR Name, SIZE_T Characters,
                                UINT64 Size, UINT64 Allocation) {
  union {
    FSP_FSCTL_STREAM_INFO Info;
    BYTE Data[sizeof(FSP_FSCTL_STREAM_INFO) + OVL_MAX_COMPONENT * sizeof(WCHAR)];
  } Record = {0};
  if (Characters > OVL_MAX_COMPONENT)
    return FALSE;
  Record.Info.Size = (UINT16)(sizeof(FSP_FSCTL_STREAM_INFO) + Characters * sizeof(WCHAR));
  Record.Info.StreamSize = Size;
  Record.Info.StreamAllocationSize = Allocation;
  if (Characters)
    memcpy(Record.Info.StreamNameBuf, Name, Characters * sizeof(WCHAR));
  return FspFileSystemAddStreamInfo(&Record.Info, Buffer, Length, Transferred);
}

static NTSTATUS OvlGetStreamInfo(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                 PVOID Buffer, ULONG Length, PULONG Transferred) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  *Transferred = 0;
  BOOLEAN OnDirectory = Desc->IsDirectory || Desc->StreamOnDirectory;
  if (Desc->IsLink || (OnDirectory && !Desc->UpperExists && !g_LowerHasStreams)) {
    FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
    return STATUS_SUCCESS;
  }
  if (!Desc->UpperExists && !g_LowerHasStreams) {
    FSP_FSCTL_FILE_INFO Info;
    NTSTATUS R = GetFileInfoFromHandle(Desc->Handle, &Info);
    if (!NT_SUCCESS(R))
      return R;
    if (AddStreamRecord(Buffer, Length, Transferred, NULL, 0,
                        Info.FileSize, Info.AllocationSize))
      FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
    return STATUS_SUCCESS;
  }

  HANDLE H = Desc->Handle;
  if (Desc->IsStream) {
    PCWSTR Path = Desc->UpperExists ? Desc->UpperPath : Desc->LowerPath;
    PCWSTR Suffix = StreamSuffix(Path);
    if (!Suffix)
      return STATUS_OBJECT_NAME_INVALID;
    SIZE_T Count = Suffix - Path;
    PWSTR Base = malloc((Count + 1) * sizeof(WCHAR));
    if (!Base)
      return STATUS_NO_MEMORY;
    memcpy(Base, Path, Count * sizeof(WCHAR));
    Base[Count] = L'\0';
    H = OpenUnderlying(Base, OnDirectory, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_OPEN_REPARSE_POINT);
    DWORD Error = H == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(Base);
    if (Error != ERROR_SUCCESS)
      return W32Err(Error);
  }
  PVOID List;
  DWORD Capacity;
  NTSTATUS R = QueryBackingStreams(H, &List, &Capacity);
  if (H != Desc->Handle)
    CloseHandle(H);
  if (!NT_SUCCESS(R))
    return R;

  if (!List) {
    FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
    return STATUS_SUCCESS;
  }
  const DWORD Header = FIELD_OFFSET(FILE_STREAM_INFO, StreamName);
  for (DWORD Offset = 0;;) {
    if (Capacity - Offset < Header) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    const FILE_STREAM_INFO *Info = (const void *)((const BYTE *)List + Offset);
    DWORD Entry = Info->NextEntryOffset ? Info->NextEntryOffset : Capacity - Offset;
    DWORD NameSize = Info->StreamNameLength;
    if (Entry < Header || Entry > Capacity - Offset || NameSize > Entry - Header ||
        NameSize % sizeof(WCHAR) || (Info->NextEntryOffset && Entry % sizeof(DWORD))) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    const SIZE_T Decoration = ARRAYSIZE(L"::$DATA") - 1;
    SIZE_T Chars = NameSize / sizeof(WCHAR);
    if (Chars >= Decoration && (!OnDirectory || Chars > Decoration) &&
        Info->StreamName[0] == L':' &&
        !_wcsnicmp(Info->StreamName + Chars - 6, L":$DATA", 6)) {
      if (!AddStreamRecord(Buffer, Length, Transferred, Info->StreamName + 1,
                           Chars - Decoration, Info->StreamSize.QuadPart,
                           Info->StreamAllocationSize.QuadPart))
        break;
    }
    if (!Info->NextEntryOffset) {
      FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
      break;
    }
    Offset += Entry;
  }
  free(List);
  return R;
}

/* 获取文件基本信息 */
static NTSTATUS OvlGetFileInfo(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                               FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  NTSTATUS R = GetFileInfoFromHandle(Desc->Handle, FileInfo);
  if (NT_SUCCESS(R) && Desc->IsStream)
    FileInfo->FileAttributes &= ~FILE_ATTRIBUTE_DIRECTORY;
  return R;
}

/* EA calls have no per-call completion event. Reopen asynchronous
   descriptors synchronously on the same object, with only the EA right. */
static HANDLE OpenEaHandle(const OVL_DESC *Desc, DWORD Access) {
  if (Desc->GrantedAccess & SYNCHRONIZE)
    return Desc->Handle;
  return ReOpenFile(Desc->Handle, Access | SYNCHRONIZE, OVL_SHARE,
                    Desc->IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
}

static NTSTATUS OvlGetEa(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                         PFILE_FULL_EA_INFORMATION Ea, ULONG Capacity, PULONG Bytes) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  *Bytes = 0;
  if (Desc->IsLink || Desc->IsStream)
    return STATUS_INVALID_DEVICE_REQUEST;
  if (!(Desc->GrantedAccess & FILE_READ_EA))
    return STATUS_ACCESS_DENIED;
  if (!Desc->UpperExists && !g_LowerHasEas)
    return STATUS_SUCCESS;
  HANDLE H = OpenEaHandle(Desc, FILE_READ_EA);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = QueryBackingEas(H, Ea, Capacity, Bytes);
  if (H != Desc->Handle)
    CloseHandle(H);
  return R;
}

static NTSTATUS OvlSetEa(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                         PFILE_FULL_EA_INFORMATION Ea, ULONG Length,
                         FSP_FSCTL_FILE_INFO *Info) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  if (Desc->IsLink || Desc->IsStream)
    return STATUS_INVALID_DEVICE_REQUEST;
  if (!(Desc->GrantedAccess & FILE_WRITE_EA))
    return STATUS_ACCESS_DENIED;
  NTSTATUS R = EnsureUpperWritable(Desc);
  if (!NT_SUCCESS(R))
    return R;
  HANDLE H = OpenEaHandle(Desc, FILE_WRITE_EA);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  R = SetBackingEas(H, Ea, Length);
  if (H != Desc->Handle)
    CloseHandle(H);
  return NT_SUCCESS(R) ? GetFileInfoFromHandle(Desc->Handle, Info) : R;
}

/* 设置文件基本属性 (时间戳、文件属性) */
static NTSTATUS OvlSetBasicInfo(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                UINT32 FileAttributes, UINT64 CreationTime,
                                UINT64 LastAccessTime, UINT64 LastWriteTime,
                                UINT64 ChangeTime,
                                FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  NTSTATUS R = EnsureUpperWritable(Desc);
  if (!NT_SUCCESS(R))
    return R;

  if (FileAttributes != INVALID_FILE_ATTRIBUTES || CreationTime || LastAccessTime ||
      LastWriteTime || ChangeTime) {
    FILE_BASIC_INFO Basic = {0};
    Basic.FileAttributes = FileAttributes != INVALID_FILE_ATTRIBUTES
                               ? (FileAttributes ? FileAttributes : FILE_ATTRIBUTE_NORMAL)
                               : 0;
    Basic.CreationTime.QuadPart = (LONGLONG)CreationTime;
    Basic.LastAccessTime.QuadPart = (LONGLONG)LastAccessTime;
    Basic.LastWriteTime.QuadPart = (LONGLONG)LastWriteTime;
    Basic.ChangeTime.QuadPart = (LONGLONG)ChangeTime;
    if (!SetFileInformationByHandle(Desc->Handle, FileBasicInfo, &Basic, sizeof Basic))
      return W32Err(GetLastError());
  }
  return GetFileInfoFromHandle(Desc->Handle, FileInfo);
}

/* 设置文件大小或分配大小 */
static NTSTATUS OvlSetFileSize(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                               UINT64 NewSize, BOOLEAN SetAllocationSize,
                               FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  NTSTATUS R = EnsureUpperWritable(Desc);
  if (!NT_SUCCESS(R))
    return R;

  if (SetAllocationSize) {
    FILE_ALLOCATION_INFO AllocInfo;
    AllocInfo.AllocationSize.QuadPart = (LONGLONG)NewSize;
    if (!SetFileInformationByHandle(Desc->Handle, FileAllocationInfo,
                                    &AllocInfo, sizeof(AllocInfo)))
      return W32Err(GetLastError());
  } else {
    FILE_END_OF_FILE_INFO EofInfo;
    EofInfo.EndOfFile.QuadPart = (LONGLONG)NewSize;
    if (!SetFileInformationByHandle(Desc->Handle, FileEndOfFileInfo, &EofInfo,
                                    sizeof(EofInfo)))
      return W32Err(GetLastError());
  }

  return GetFileInfoFromHandle(Desc->Handle, FileInfo);
}

/* Do not interpret an atomic reparse buffer as an EA list. */
static NTSTATUS OvlCreateEx(FSP_FILE_SYSTEM *Fs, PWSTR Name, UINT32 Options,
                            UINT32 Access, UINT32 Attr, PSECURITY_DESCRIPTOR Sd,
                            UINT64 Allocation, PVOID Extra, ULONG Length,
                            BOOLEAN IsReparse, PVOID *Context,
                            FSP_FSCTL_FILE_INFO *Info) {
  if (IsReparse && Length)
    return STATUS_NOT_SUPPORTED;
  return OvlCreateCore(Fs, Name, Options, Access, Attr, Sd, Allocation, Extra, Length, Context, Info);
}

/* 递归将 lower 层的目录树 copy-up 到 upper 层 (用于 Rename 前的准备) */
static NTSTATUS EnsureUpperRecursive(PCWSTR Rel) {
  PWSTR Lower = StrCat2(g_LowerRoot, Rel);
  if (!Lower)
    return STATUS_NO_MEMORY;
  DWORD LowerAttr = GetFileAttributesW(Lower);
  if (LowerAttr == INVALID_FILE_ATTRIBUTES) {
    DWORD Error = GetLastError();
    free(Lower);
    return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
  }

  BOOLEAN Hidden;
  NTSTATUS R = QueryWhiteout(Rel, &Hidden);
  if (!NT_SUCCESS(R) || Hidden) {
    free(Lower);
    return R;
  }

  PWSTR Upper = StrCat2(g_UpperRoot, Rel);
  if (!Upper) {
    free(Lower);
    return STATUS_NO_MEMORY;
  }
  DWORD UpperAttr = GetFileAttributesW(Upper);
  if (UpperAttr == INVALID_FILE_ATTRIBUTES) {
    DWORD Error = GetLastError();
    if (!MissingPath(Error)) {
      free(Upper);
      free(Lower);
      return W32Err(Error);
    }
    if (!(LowerAttr & FILE_ATTRIBUTE_DIRECTORY)) {
      R = CopyUpPath(Lower, Upper);
      free(Upper);
      free(Lower);
      return R;
    }
  } else {
    if ((UpperAttr & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !(UpperAttr & FILE_ATTRIBUTE_DIRECTORY) ||
        !(LowerAttr & FILE_ATTRIBUTE_DIRECTORY)) {
      free(Upper);
      free(Lower);
      return STATUS_SUCCESS;
    }
  }

  /* An existing upper directory already owns the directory metadata.
     Only copy its lower children; do not publish a stage over an open dir. */
  if (UpperAttr == INVALID_FILE_ATTRIBUTES) {
    R = CopyUpPath(Lower, Upper);
    if (!NT_SUCCESS(R)) {
      free(Upper);
      free(Lower);
      return R;
    }
  }

  PWSTR Pat = StrCat2(Lower, L"\\*");
  if (!Pat) {
    free(Upper);
    free(Lower);
    return STATUS_NO_MEMORY;
  }
  WIN32_FIND_DATAW Fd;
  HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd, FindExSearchNameMatch,
                              0, FIND_FIRST_EX_LARGE_FETCH);
  free(Pat);
  if (F == INVALID_HANDLE_VALUE) {
    free(Upper);
    free(Lower);
    DWORD E = GetLastError();
    if (E == ERROR_FILE_NOT_FOUND)
      return STATUS_SUCCESS;
    return W32Err(E);
  }

  do {
    if (Fd.cFileName[0] == L'.' &&
        (Fd.cFileName[1] == L'\0' ||
         (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
      continue;
    PWSTR ChildRel = StrCat3(Rel, L"\\", Fd.cFileName);
    if (!ChildRel) {
      R = STATUS_NO_MEMORY;
      break;
    }
    R = EnsureUpperRecursive(ChildRel);
    free(ChildRel);
    if (!NT_SUCCESS(R))
      break;
  } while (FindNextFileW(F, &Fd));
  if (NT_SUCCESS(R) && GetLastError() != ERROR_NO_MORE_FILES)
    R = W32Err(GetLastError());
  FindClose(F);

  free(Upper);
  free(Lower);
  return R;
}


/* The Rename callback exposes only ReplaceIfExists; the extended request
   retains POSIX and IGNORE_READONLY separately. Never add either flag. */
static ULONG NativeRenameFlags(FSP_FILE_SYSTEM *Fs, BOOLEAN ReplaceIfExists) {
  if (!Fs)
    return 0;
  FSP_FILE_SYSTEM_OPERATION_CONTEXT *Context = FspFileSystemGetOperationContext();
  if (!Context || !Context->Request ||
      Context->Request->Kind != FspFsctlTransactSetInformationKind ||
      Context->Request->Req.SetInformation.FileInformationClass != 65 /* FileRenameInformationEx */)
    return 0;
  ULONG Flags = Context->Request->Req.SetInformation.Info.RenameEx.Flags;
  if (!ReplaceIfExists)
    return Flags & 2u; /* POSIX, without ever adding REPLACE to the request */
  return (Flags & 1u) && (Flags & 0x42u) ? Flags & 0x43u : 0;
}

/* Rename the already-open source, not another object reopened by pathname. */
static NTSTATUS RenameUpperPosix(HANDLE Source, PCWSTR To, ULONG Flags) {
  typedef NTSTATUS (NTAPI *SET_INFO)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                     FILE_INFORMATION_CLASS);
  typedef struct {
    ULONG Flags;
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[1];
  } OVL_RENAME_EX;
  PCWSTR Dst = wcsrchr(To, L'\\');
  if (!Dst || !Dst[1])
    return STATUS_INVALID_PARAMETER;
  SET_INFO SetInfo = (SET_INFO)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                             "NtSetInformationFile");
  if (!SetInfo)
    return STATUS_NOT_SUPPORTED;
  SIZE_T Bytes = wcslen(Dst + 1) * sizeof(WCHAR);
  if (Bytes > OVL_MAX_COMPONENT * sizeof(WCHAR))
    return STATUS_NAME_TOO_LONG;
  ULONG Size = FIELD_OFFSET(OVL_RENAME_EX, FileName) + (ULONG)Bytes;
  if (Size < sizeof(OVL_RENAME_EX))
    Size = sizeof(OVL_RENAME_EX);
  OVL_RENAME_EX *Info = calloc(1, Size);
  if (!Info)
    return STATUS_NO_MEMORY;
  Info->Flags = Flags;
  Info->FileNameLength = (ULONG)Bytes;
  memcpy(Info->FileName, Dst + 1, Bytes);

  /* Anchor the destination even for a logical same-directory rename:
     the open source may have been moved directly on the backing filesystem. */
  SIZE_T ParentLen = (SIZE_T)(Dst - To), RootLen = wcslen(g_UpperRoot);
  PWSTR Parent = StrDup(To);
  NTSTATUS R = STATUS_NO_MEMORY;
  if (Parent) {
    Parent[ParentLen] = 0;
    PCWSTR ParentPath = RootLen == ParentLen + 1 && g_UpperRoot[ParentLen] == L'\\' &&
                                !_wcsnicmp(Parent, g_UpperRoot, ParentLen) ? g_UpperRoot : Parent;
    HANDLE H = OpenUnderlying(ParentPath, TRUE, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              FILE_OPEN_REPARSE_POINT);
    R = H == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
    free(Parent);
    if (H != INVALID_HANDLE_VALUE) {
      Info->RootDirectory = H;
      FILE_ATTRIBUTE_TAG_INFO Attr;
      if (!GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Attr, sizeof Attr))
        R = W32Err(GetLastError());
      else if (Attr.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        R = STATUS_REPARSE_POINT_NOT_RESOLVED;
      else if (!(Attr.FileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        R = STATUS_NOT_A_DIRECTORY;
    }
  }
  if (NT_SUCCESS(R)) {
    IO_STATUS_BLOCK Io = {0};
    R = SetInfo(Source, &Io, Info, Size, (FILE_INFORMATION_CLASS)65);
  }
  if (Info->RootDirectory)
    CloseHandle(Info->RootDirectory);
  free(Info);
  return R;
}

static NTSTATUS CompareDirectoryHandles(HANDLE Expected, HANDLE Current) {
  BY_HANDLE_FILE_INFORMATION Before, Now;
  NTSTATUS R = STATUS_SUCCESS;
  if (!GetFileInformationByHandle(Expected, &Before) || !GetFileInformationByHandle(Current, &Now))
    R = W32Err(GetLastError());
  else if (!(Before.nFileIndexHigh || Before.nFileIndexLow) ||
           Before.dwVolumeSerialNumber != Now.dwVolumeSerialNumber ||
           Before.nFileIndexHigh != Now.nFileIndexHigh || Before.nFileIndexLow != Now.nFileIndexLow)
    R = STATUS_FILE_DELETED;
  return R;
}

static NTSTATUS CheckUpperDirectoryIdentity(const OVL_DESC *Desc) {
  HANDLE Current = OpenUnderlying(Desc->UpperPath, TRUE, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   FILE_OPEN_REPARSE_POINT);
  if (Current == INVALID_HANDLE_VALUE) {
    DWORD Error = GetLastError();
    return MissingPath(Error) ? STATUS_FILE_DELETED : W32Err(Error);
  }
  NTSTATUS R = CompareDirectoryHandles(Desc->Handle, Current);
  CloseHandle(Current);
  return R;
}

static NTSTATUS BindRenameDirectory(OVL_DESC *Desc) {
  if (!Desc->PendingRenameDirectory) {
    if (!Desc->LowerPath)
      return STATUS_OBJECT_NAME_NOT_FOUND;
    NTSTATUS R = EnsureUpperParents(Desc->RelName);
    if (NT_SUCCESS(R))
      R = CopyUpPath(Desc->LowerPath, Desc->UpperPath);
    if (!NT_SUCCESS(R))
      return R;
  }
  HANDLE H = OpenUnderlying(Desc->UpperPath, TRUE, Desc->GrantedAccess, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE) {
    NTSTATUS R = W32Err(GetLastError());
    /* Keep a witness to a published copy if the requested open was denied. */
    if (!Desc->PendingRenameDirectory) {
      HANDLE Witness = OpenUnderlying(Desc->UpperPath, TRUE, FILE_READ_ATTRIBUTES,
                                      FILE_OPEN_REPARSE_POINT);
      if (Witness != INVALID_HANDLE_VALUE)
        Desc->PendingRenameDirectory = Witness;
    }
    return R;
  }
  if (Desc->PendingRenameDirectory) {
    NTSTATUS R = CompareDirectoryHandles(Desc->PendingRenameDirectory, H);
    if (!NT_SUCCESS(R)) {
      CloseHandle(H);
      return R;
    }
    CloseHandle(Desc->PendingRenameDirectory);
    Desc->PendingRenameDirectory = NULL;
  }
  CloseHandle(Desc->Handle);
  Desc->Handle = H;
  Desc->UpperExists = TRUE;
  return STATUS_SUCCESS;
}

/* 重命名文件或目录 (处理跨层移动及 whiteout 更新) */
static NTSTATUS OvlRename(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                          PCWSTR FileName, PCWSTR NewFileName,
                          BOOLEAN ReplaceIfExists) {
  OVL_DESC *Desc = FileContext;

  if (Desc->IsStream || StreamSuffix(NewFileName))
    return STATUS_NOT_SUPPORTED;
  if (ReservedMetadataPath(NewFileName))
    return STATUS_ACCESS_DENIED;
  if (wcscmp(FileName, NewFileName) == 0)
    return STATUS_SUCCESS;
  BOOLEAN Link;
  NTSTATUS R = QueryLinkState(Desc, &Link);
  if (!NT_SUCCESS(R))
    return R;
  LINK_BUFFER LinkData, OpaqueStage;
  PVOID StageData = &LinkData;
  SIZE_T LinkSize = sizeof LinkData;
  BOOLEAN StagedLink = Link && !Desc->UpperExists;
  if (Link) {
    BOOLEAN Opaque;
    R = ReadLinkObject(Desc->Handle, FileName, !(Desc->GrantedAccess & SYNCHRONIZE),
                       &LinkData, &LinkSize, &Opaque);
    if (NT_SUCCESS(R)) {
      if (!Opaque)
        R = ValidateStoredLink(NewFileName, &LinkData.Data, (DWORD)LinkSize);
      else if (StagedLink) {
        R = WrapOpaqueLink(&LinkData.Data, LinkSize, &OpaqueStage, &LinkSize);
        StageData = &OpaqueStage;
      }
    }
    if (!NT_SUCCESS(R))
      return R;
  }
  BOOLEAN CaseOnly = CompareStringOrdinal(FileName, -1, NewFileName, -1,
                                           TRUE) == CSTR_EQUAL;
  if (!CaseOnly) {
    DWORD TAttr;
    R = MergedLookup(NewFileName, &TAttr);
    if (!NT_SUCCESS(R))
      return R;
    if (TAttr != INVALID_FILE_ATTRIBUTES) {
      if (!ReplaceIfExists || Link)
        return STATUS_OBJECT_NAME_COLLISION;
      if (Desc->IsDirectory || (TAttr & FILE_ATTRIBUTE_DIRECTORY))
        return STATUS_ACCESS_DENIED;
    }
  }

  OVL_DESC Source = *Desc;
  R = CaseOnly ? STATUS_SUCCESS : ResolveMutationLower(&Source, NULL);
  if (!NT_SUCCESS(R))
    return R;
  ULONG ExtendedFlags = CaseOnly || Link ? 0 : NativeRenameFlags(Fs, ReplaceIfExists);
  if (!Link && !Desc->UpperExists && !Desc->PendingRenameDirectory) {
    /* Path-based copy-up must not adopt an upper entry the handle never opened. */
    DWORD Attr;
    R = QueryPathAttributes(Desc->UpperPath, &Attr);
    if (NT_SUCCESS(R) && Attr != INVALID_FILE_ATTRIBUTES)
      R = STATUS_FILE_DELETED;
  } else if (!CaseOnly && !Link && Desc->IsDirectory && Desc->UpperExists &&
             HasLowerDirectory(&Source)) {
    /* The recursive copy walks the old path even for a legacy rename. */
    R = CheckUpperDirectoryIdentity(Desc);
  }
  if (!NT_SUCCESS(R))
    return R;
  /* An upper destination can hide a lower entry from the collision check.
     Resolve the metadata that the renamed handle will need before moving. */
  BOOLEAN LowerHidden;
  PWSTR NewLower = NULL;
  DWORD NewLowerAttr = INVALID_FILE_ATTRIBUTES;
  R = QueryLowerHidden(NewFileName, Desc->IsDirectory, &LowerHidden);
  if (NT_SUCCESS(R) && !LowerHidden)
    R = GetBackingAttributes(g_LowerRoot, NewFileName, &NewLowerAttr, &NewLower);
  if (NT_SUCCESS(R))
    R = EnsureUpperParents(NewFileName);
  if (!NT_SUCCESS(R)) {
    free(NewLower);
    return R;
  }

  PWSTR NewUpper = StrCat2(g_UpperRoot, NewFileName);
  PWSTR RelName = StrDup(NewFileName);
  if (!NewUpper || !RelName) {
    free(NewLower);
    free(NewUpper);
    free(RelName);
    return STATUS_NO_MEMORY;
  }

  /* 先把 Lower 中混合的文件全部递归 Copy-Up 到 Upper，避免 Rename 时丢失 */
  if (!Link && Source.LowerAttributes != INVALID_FILE_ATTRIBUTES &&
      (!Desc->UpperExists || (!CaseOnly && Desc->IsDirectory && HasLowerDirectory(&Source)))) {
    /* Bind a lower handle to its own copy so the final move and retries
       do not reopen a potentially different file at the old pathname. */
    if (!Desc->UpperExists)
      R = Desc->IsDirectory ? BindRenameDirectory(Desc) : EnsureUpperWritable(Desc);
    if (!CaseOnly && NT_SUCCESS(R) && Desc->IsDirectory)
      R = EnsureUpperRecursive(Desc->RelName);
    if (!NT_SUCCESS(R)) {
      free(NewLower);
      free(NewUpper);
      free(RelName);
      return R;
    }
  }

  /* Acquire the replacement handle before the name or whiteout is published. */
  HANDLE UpperHandle = INVALID_HANDLE_VALUE;
  if (StagedLink) {
    R = StageLowerLink(Desc, StageData, (DWORD)LinkSize, &UpperHandle);
  } else if (!Desc->UpperExists) {
    UpperHandle = OpenUnderlying(Desc->UpperPath, Desc->IsDirectory, Desc->GrantedAccess, 0);
    if (UpperHandle == INVALID_HANDLE_VALUE)
      R = W32Err(GetLastError());
  }

  /* The fully prepared upper source still wins while its marker is created.
     A failed native move must discard only the marker created by this move. */
  HANDLE SourceMarker = NULL;
  BOOLEAN HideSource = StagedLink || (Source.LowerAttributes != INVALID_FILE_ATTRIBUTES && !CaseOnly);
  if (NT_SUCCESS(R) && HideSource)
    R = PrepareWhiteout(Desc->RelName, &SourceMarker);
  if (NT_SUCCESS(R)) {
    /* Merged directories still require pathname-based copy-up and marker handling. */
    BOOLEAN NativeSource = !Desc->IsDirectory ||
        (!ReplaceIfExists && Desc->UpperExists && Source.LowerAttributes == INVALID_FILE_ATTRIBUTES);
    ULONG NativeFlags = NativeSource ? ExtendedFlags : 0;
    if (CaseOnly || Link) {
      R = RenameUpperHandle(StagedLink ? UpperHandle : Desc->Handle, NewUpper, FALSE);
    } else if (NativeFlags) {
      R = RenameUpperPosix(UpperHandle != INVALID_HANDLE_VALUE ? UpperHandle : Desc->Handle,
                            NewUpper, NativeFlags);
    } else if (Desc->UpperExists && NativeSource) {
      /* Move the opened upper object, not a new occupant of its old name. */
      R = RenameUpperHandle(Desc->Handle, NewUpper, ReplaceIfExists);
    } else if (!MoveFileExW(Desc->UpperPath, NewUpper,
                            (ReplaceIfExists ? MOVEFILE_REPLACE_EXISTING : 0) |
                                MOVEFILE_WRITE_THROUGH)) {
      R = W32Err(GetLastError());
    }
  }
  R = FinishWhiteout(SourceMarker, R);
  if (!NT_SUCCESS(R)) {
    if (UpperHandle != INVALID_HANDLE_VALUE) {
      if (StagedLink)
        DiscardLinkStage(UpperHandle);
      else
        CloseHandle(UpperHandle);
    }
    free(NewLower);
    free(NewUpper);
    free(RelName);
    return R;
  }

  if (UpperHandle != INVALID_HANDLE_VALUE) {
    CloseHandle(Desc->Handle);
    Desc->Handle = UpperHandle;
    Desc->UpperExists = TRUE;
  }

  if (HideSource && !Link)
    PurgeWhiteoutsRecursive(NewUpper);
  if (!Desc->IsDirectory && !(StagedLink && CaseOnly))
    RemoveWhiteout(NewFileName);

  free(Desc->UpperPath);
  Desc->UpperPath = NewUpper;

  free(Desc->RelName);
  Desc->RelName = RelName;

  free(Desc->LowerPath);
  Desc->LowerPath = NewLower;
  Desc->LowerAttributes = NewLowerAttr;
  Desc->IsLink = Link;
  if (!Link && Desc->IsDirectory && !CaseOnly && HasLowerDirectory(Desc))
    CreateWhiteoutsRecursive(Desc->RelName, Desc->UpperPath, Desc->LowerPath);

  return STATUS_SUCCESS;
}

static NTSTATUS CollectMarker(PCWSTR Dir, PCWSTR Name, PVOID Context) {
  (void)Dir;
  return NameSetInsert(Context, Name) == -1 ? STATUS_NO_MEMORY : STATUS_SUCCESS;
}

/* 枚举 upper 或 lower 层的目录内容并填充目录缓冲区 (处理 whiteout 过滤) */
static NTSTATUS FillLayerEntry(PCWSTR DirPath, PCWSTR Name, const FSP_FSCTL_FILE_INFO *Info,
                               BOOLEAN IsUpper, PBOOLEAN HasMarkers, NAMESET *Set,
                               PVOID *PDirBuf, PNTSTATUS PResult) {
  if (_wcsicmp(Name, COPY_STAGE_DIR) == 0)
    return STATUS_SUCCESS;
  if (_wcsicmp(Name, WHITEOUT_DIR) == 0) {
    *HasMarkers = IsUpper;
    return STATUS_SUCCESS;
  }
  char Seen = NameSetInsert(Set, Name);
  if (Seen == -1)
    return STATUS_NO_MEMORY;
  if (Seen == 1)
    return STATUS_SUCCESS;

  UINT8 DiBuf[FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) +
              MAX_PATH * sizeof(WCHAR)];
  FSP_FSCTL_DIR_INFO *Di = (PVOID)DiBuf;
  memset(Di, 0, sizeof DiBuf);
  SIZE_T Len = wcslen(Name);
  Di->Size = (UINT16)(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + Len * sizeof(WCHAR));
  Di->FileInfo = *Info;
  if (Di->FileInfo.ReparseTag == OPAQUE_GUID_TAG) {
    PWSTR Child = StrCat3(DirPath, L"\\", Name);
    ResolveDirectoryGuidTag(Child, &Di->FileInfo);
    free(Child);
  }
  memcpy(Di->FileNameBuf, Name, Len * sizeof(WCHAR));
  return FspFileSystemFillDirectoryBuffer(PDirBuf, Di, PResult) ? STATUS_SUCCESS : *PResult;
}

static NTSTATUS EnumLegacyLayer(PCWSTR DirPath, BOOLEAN IsUpper, PBOOLEAN HasMarkers,
                                NAMESET *Set, PVOID *PDirBuf, PNTSTATUS PResult) {
  PWSTR Pat = StrCat2(DirPath, L"\\*");
  if (!Pat)
    return STATUS_NO_MEMORY;
  WIN32_FIND_DATAW Fd;
  HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd, FindExSearchNameMatch,
                              0, FIND_FIRST_EX_LARGE_FETCH);
  free(Pat);
  if (F == INVALID_HANDLE_VALUE) {
    DWORD E = GetLastError();
    return E == ERROR_FILE_NOT_FOUND ? STATUS_SUCCESS : W32Err(E);
  }
  NTSTATUS R;
  do {
    FSP_FSCTL_FILE_INFO Info;
    GetFileInfoFromFindData(&Fd, &Info);
    R = FillLayerEntry(DirPath, Fd.cFileName, &Info, IsUpper, HasMarkers, Set, PDirBuf, PResult);
    if (!NT_SUCCESS(R))
      break;
  } while (FindNextFileW(F, &Fd));
  if (NT_SUCCESS(R) && GetLastError() != ERROR_NO_MORE_FILES)
    R = W32Err(GetLastError());
  FindClose(F);
  return R;
}

/* The two full-directory classes share the prefix through EaSize. IDs
   remain the backing volume's IDs, just like GetFileInfoFromHandle. */
C_ASSERT(FIELD_OFFSET(FILE_FULL_DIR_INFO, EaSize) == FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, EaSize));

static VOID GetFileInfoFromFullDir(const FILE_FULL_DIR_INFO *Entry, BOOLEAN WithId,
                                  FSP_FSCTL_FILE_INFO *Info) {
  memset(Info, 0, sizeof *Info);
  Info->FileAttributes = Entry->FileAttributes;
  if (WithId)
    Info->IndexNumber = ((const FILE_ID_BOTH_DIR_INFO *)Entry)->FileId.QuadPart;
  /* Full-directory information uses EaSize for a reparse tag. */
  if (Info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    Info->ReparseTag = VisibleLinkTag(Entry->EaSize);
  else if (Entry->EaSize > sizeof(ULONG))
    /* WinFsp adds the native EA-list header on output. */
    Info->EaSize = Entry->EaSize - sizeof(ULONG);
  Info->FileSize = Entry->EndOfFile.QuadPart;
  Info->AllocationSize = Entry->AllocationSize.QuadPart >= 0
      ? (UINT64)Entry->AllocationSize.QuadPart
      : (Info->FileSize + g_AllocUnit - 1) & ~(g_AllocUnit - 1);
  Info->CreationTime = Entry->CreationTime.QuadPart;
  Info->LastAccessTime = Entry->LastAccessTime.QuadPart;
  Info->LastWriteTime = Entry->LastWriteTime.QuadPart;
  Info->ChangeTime = Entry->ChangeTime.QuadPart;
}

static NTSTATUS EnumBulkLayer(PCWSTR DirPath, BOOLEAN IsUpper, PBOOLEAN HasMarkers,
                              NAMESET *Set, PVOID *PDirBuf, PNTSTATUS PResult,
                              PBOOLEAN Unsupported) {
  HANDLE H = OpenUnderlying(DirPath, TRUE, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  const DWORD Capacity = 64 * 1024;
  BYTE *Buffer = malloc(Capacity);
  if (!Buffer) {
    CloseHandle(H);
    return STATUS_NO_MEMORY;
  }
  NTSTATUS R = STATUS_SUCCESS;
  BOOLEAN WithId = TRUE, Restart = TRUE;
  while (NT_SUCCESS(R)) {
    FILE_INFO_BY_HANDLE_CLASS Class = WithId
        ? (Restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo)
        : (Restart ? FileFullDirectoryRestartInfo : FileFullDirectoryInfo);
    if (!GetFileInformationByHandleEx(H, Class, Buffer, Capacity)) {
      DWORD Error = GetLastError();
      if (Restart && (Error == ERROR_INVALID_PARAMETER ||
                      Error == ERROR_INVALID_FUNCTION || Error == ERROR_NOT_SUPPORTED)) {
        if (WithId) {
          WithId = FALSE;
          continue;
        }
        *Unsupported = TRUE;
      } else if (Error != ERROR_NO_MORE_FILES && Error != ERROR_FILE_NOT_FOUND) {
        R = W32Err(Error);
      }
      break;
    }
    Restart = FALSE;
    const DWORD Header = WithId ? FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName)
                                : FIELD_OFFSET(FILE_FULL_DIR_INFO, FileName);
    for (DWORD Offset = 0;;) {
      DWORD Remaining = Capacity - Offset;
      if (Remaining < Header) {
        R = STATUS_IO_DEVICE_ERROR;
        break;
      }
      const FILE_FULL_DIR_INFO *Entry = (PVOID)(Buffer + Offset);
      DWORD EntrySize = Entry->NextEntryOffset ? Entry->NextEntryOffset : Remaining;
      DWORD NameBytes = Entry->FileNameLength;
      if (EntrySize < Header || EntrySize > Remaining ||
          (Entry->NextEntryOffset && (EntrySize % 8 || EntrySize == Remaining)) ||
          !NameBytes || NameBytes > EntrySize - Header ||
          NameBytes % sizeof(WCHAR) || NameBytes >= MAX_PATH * sizeof(WCHAR)) {
        R = STATUS_IO_DEVICE_ERROR;
        break;
      }
      WCHAR Name[MAX_PATH];
      memcpy(Name, Buffer + Offset + Header, NameBytes);
      Name[NameBytes / sizeof(WCHAR)] = 0;
      FSP_FSCTL_FILE_INFO Info;
      GetFileInfoFromFullDir(Entry, WithId, &Info);
      R = FillLayerEntry(DirPath, Name, &Info, IsUpper, HasMarkers, Set, PDirBuf, PResult);
      if (!NT_SUCCESS(R) || !Entry->NextEntryOffset)
        break;
      Offset += EntrySize;
    }
  }
  free(Buffer);
  CloseHandle(H);
  return R;
}

static NTSTATUS OvlEnumLayer(PCWSTR DirPath, BOOLEAN IsUpper, NAMESET *Set,
                             PVOID *PDirBuf, PNTSTATUS PResult) {
  BOOLEAN HasMarkers = FALSE, Unsupported = FALSE;
  NTSTATUS R = EnumBulkLayer(DirPath, IsUpper, &HasMarkers, Set, PDirBuf, PResult, &Unsupported);
  if (Unsupported)
    R = EnumLegacyLayer(DirPath, IsUpper, &HasMarkers, Set, PDirBuf, PResult);
  if (NT_SUCCESS(R) && HasMarkers) {
    PWSTR MarkerDir = StrCat3(DirPath, L"\\", WHITEOUT_DIR);
    if (!MarkerDir)
      return STATUS_NO_MEMORY;
    R = ForEachMarker(MarkerDir, CollectMarker, Set);
    free(MarkerDir);
  }
  return R;
}

/* A deleted directory was empty in the merged view. Its still-open handle
   must not resolve entries through a replacement pathname. Recheck only
   after a POSIX directory unlink; the ordinary mount never bumps this epoch. */
static NTSTATUS CheckDirectoryGeneration(OVL_DESC *Desc) {
  LONG Epoch = InterlockedCompareExchange(&g_DirectoryUnlinkEpoch, 0, 0);
  if (Desc->DirectoryEpoch == Epoch)
    return STATUS_SUCCESS;
  if (!Desc->UpperExists) {
    BOOLEAN Hidden;
    NTSTATUS R = QueryLowerHidden(Desc->RelName, TRUE, &Hidden);
    if (!NT_SUCCESS(R) || Hidden)
      return Hidden && NT_SUCCESS(R) ? STATUS_FILE_DELETED : R;
    DWORD Attr;
    R = QueryPathAttributes(Desc->UpperPath, &Attr);
    if (!NT_SUCCESS(R))
      return R;
    if (Attr != INVALID_FILE_ATTRIBUTES && !(Attr & FILE_ATTRIBUTE_DIRECTORY))
      return STATUS_FILE_DELETED;
  } else {
    NTSTATUS R = CheckUpperDirectoryIdentity(Desc);
    if (!NT_SUCCESS(R))
      return R;
  }
  Desc->DirectoryEpoch = Epoch;
  return STATUS_SUCCESS;
}

/* 读取目录内容 (合并 upper 和 lower 层并去重) */
static NTSTATUS OvlReadDirectory(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                 PWSTR Pattern, PWSTR Marker, PVOID Buffer,
                                 ULONG Length, PULONG PBytesTransferred) {
  (void)Fs;
  (void)Pattern; /* FSD 自行做通配符匹配 */
  OVL_DESC *Desc = FileContext;
  BOOLEAN Reset = (0 == Marker), Link;
  NTSTATUS R = CheckDirectoryGeneration(Desc);
  if (!NT_SUCCESS(R))
    return R == STATUS_FILE_DELETED ? STATUS_NO_MORE_FILES : R;
  R = QueryLinkState(Desc, &Link);
  if (!NT_SUCCESS(R) || Link)
    return Link ? STATUS_NOT_SUPPORTED : R;

  /* TRUE means populate while locked; FALSE/STATUS_SUCCESS means reuse. */
  if (FspFileSystemAcquireDirectoryBuffer(&Desc->DirBuffer, Reset, &R)) {
    NAMESET Set;
    if (!NameSetInit(&Set, 256)) {
      R = STATUS_NO_MEMORY;
    } else {
      if (Desc->UpperExists)
        R = OvlEnumLayer(Desc->UpperPath, TRUE, &Set, &Desc->DirBuffer, &R);
      if (NT_SUCCESS(R) && HasLowerDirectory(Desc))
        R = OvlEnumLayer(Desc->LowerPath, FALSE, &Set, &Desc->DirBuffer, &R);
      NameSetFree(&Set);
    }
    FspFileSystemReleaseDirectoryBuffer(&Desc->DirBuffer);
    /* WinFsp serializes QueryDirectory on the file node. Discard the
       partial snapshot so a retry with a marker will rebuild it. */
    if (!NT_SUCCESS(R))
      FspFileSystemDeleteDirectoryBuffer(&Desc->DirBuffer);
  }
  if (!NT_SUCCESS(R))
    return R;

  FspFileSystemReadDirectoryBuffer(&Desc->DirBuffer, Marker, Buffer, Length,
                                   PBytesTransferred);
  return STATUS_SUCCESS;
}

static BOOLEAN FullDirClassUnsupported(NTSTATUS Status) {
  return Status == STATUS_NOT_SUPPORTED || Status == STATUS_INVALID_INFO_CLASS ||
         Status == STATUS_INVALID_DEVICE_REQUEST || Status == STATUS_INVALID_PARAMETER;
}

static NTSTATUS QueryExactLayer(PCWSTR Root, PCWSTR ParentName, PCWSTR FileName,
                                FSP_FSCTL_DIR_INFO *DirInfo) {
  PWSTR Parent = StrCat2(Root, ParentName);
  if (!Parent)
    return STATUS_NO_MEMORY;
  SIZE_T Bytes = wcslen(FileName) * sizeof(WCHAR);
  if (!Bytes || Bytes >= MAX_PATH * sizeof(WCHAR)) {
    free(Parent);
    return STATUS_OBJECT_NAME_INVALID;
  }
  WCHAR Name[MAX_PATH];
  FSP_FSCTL_FILE_INFO Info;
  NTSTATUS R = STATUS_NOT_SUPPORTED;
  if (g_QueryDirectory) {
    HANDLE H = OpenUnderlying(Parent, TRUE, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_OPEN_REPARSE_POINT);
    if (H == INVALID_HANDLE_VALUE) {
      R = W32Err(GetLastError());
      free(Parent);
      return R;
    }
    UNICODE_STRING Exact = {(USHORT)Bytes, (USHORT)(Bytes + sizeof(WCHAR)), (PWSTR)FileName};
    FILE_FULL_DIR_INFO *Entry;
    UINT64 Buffer[(FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName) + MAX_PATH * sizeof(WCHAR) + 7) / 8];
    Entry = (PVOID)Buffer;
    IO_STATUS_BLOCK Io = {0};
    BOOLEAN WithId = TRUE;
    R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                          (FILE_INFORMATION_CLASS)37 /* FileIdBothDirectoryInformation */,
                          TRUE, &Exact, TRUE);
    if (FullDirClassUnsupported(R)) {
      WithId = FALSE;
      Io.Information = 0;
      R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                            (FILE_INFORMATION_CLASS)2 /* FileFullDirectoryInformation */,
                            TRUE, &Exact, TRUE);
    }
    CloseHandle(H);
    if (NT_SUCCESS(R)) {
      DWORD Header = WithId ? FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName)
                            : FIELD_OFFSET(FILE_FULL_DIR_INFO, FileName);
      if (Io.Information < Header || !Entry->FileNameLength ||
          Entry->FileNameLength % sizeof(WCHAR) ||
          Entry->FileNameLength >= sizeof Name ||
          Entry->FileNameLength > Io.Information - Header) {
        free(Parent);
        return STATUS_IO_DEVICE_ERROR;
      }
      Bytes = Entry->FileNameLength;
      memcpy(Name, (PBYTE)Buffer + Header, Bytes);
      Name[Bytes / sizeof(WCHAR)] = 0;
      GetFileInfoFromFullDir(Entry, WithId, &Info);
    }
  }
  if (FullDirClassUnsupported(R)) {
    PWSTR Child = StrCat3(Parent, L"\\", FileName);
    if (!Child) {
      free(Parent);
      return STATUS_NO_MEMORY;
    }
    WIN32_FIND_DATAW Fd;
    HANDLE F = FindFirstFileExW(Child, FindExInfoBasic, &Fd, FindExSearchNameMatch, NULL, 0);
    DWORD Error = F == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(Child);
    if (F != INVALID_HANDLE_VALUE) {
      FindClose(F);
      wcscpy_s(Name, ARRAYSIZE(Name), Fd.cFileName);
      Bytes = wcslen(Name) * sizeof(WCHAR);
      GetFileInfoFromFindData(&Fd, &Info);
    }
    R = W32Err(Error);
  }
  if (R == STATUS_NO_SUCH_FILE || R == STATUS_NO_MORE_FILES)
    R = STATUS_OBJECT_NAME_NOT_FOUND;
  if (NT_SUCCESS(R)) {
    memset(DirInfo, 0, FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf));
    DirInfo->Size = (UINT16)(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + Bytes);
    DirInfo->FileInfo = Info;
    if (Info.ReparseTag == OPAQUE_GUID_TAG) {
      PWSTR Child = StrCat3(Parent, L"\\", Name);
      ResolveDirectoryGuidTag(Child, &DirInfo->FileInfo);
      free(Child);
    }
    memcpy(DirInfo->FileNameBuf, Name, Bytes);
  }
  free(Parent);
  return R;
}

/* 通过文件名获取目录项信息 (快速路径) */
static NTSTATUS OvlGetDirInfoByName(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                    PCWSTR FileName,
                                    FSP_FSCTL_DIR_INFO *DirInfo) {
  (void)Fs;
  OVL_DESC *Parent = FileContext;
  BOOLEAN Link;
  NTSTATUS R = CheckDirectoryGeneration(Parent);
  if (!NT_SUCCESS(R))
    return R == STATUS_FILE_DELETED ? STATUS_OBJECT_NAME_NOT_FOUND : R;
  R = QueryLinkState(Parent, &Link);
  if (!NT_SUCCESS(R))
    return R;
  if (Link || ReservedMetadataPath(FileName))
    return STATUS_OBJECT_NAME_NOT_FOUND;
  R = QueryExactLayer(g_UpperRoot, Parent->RelName, FileName, DirInfo);
  if (R != STATUS_OBJECT_NAME_NOT_FOUND && R != STATUS_OBJECT_PATH_NOT_FOUND)
    return R;

  PWSTR ChildRel = StrCat3(Parent->RelName, L"\\", FileName);
  if (!ChildRel)
    return STATUS_NO_MEMORY;
  BOOLEAN Hidden;
  R = QueryLowerHidden(ChildRel, TRUE, &Hidden);
  free(ChildRel);
  if (!NT_SUCCESS(R) || Hidden)
    return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_NOT_FOUND : R;
  R = QueryExactLayer(g_LowerRoot, Parent->RelName, FileName, DirInfo);
  return R == STATUS_OBJECT_PATH_NOT_FOUND ? STATUS_OBJECT_NAME_NOT_FOUND : R;
}

/* 分发器停止时的回调函数 (触发主线程退出) */
static VOID OvlDispatcherStopped(FSP_FILE_SYSTEM *Fs, BOOLEAN Normally) {
  (void)Fs;
  (void)Normally;
  SetEvent(g_StopEvent);
}

/* ------------------------------------------------------------------ */
/* 主程序                                                             */
/* ------------------------------------------------------------------ */

/* 控制台控制事件处理函数 (处理 Ctrl+C、关闭控制台等事件) */
static BOOL WINAPI CtrlHandler(DWORD Type) {
  switch (Type) {
  case CTRL_C_EVENT:
  case CTRL_BREAK_EVENT:
  case CTRL_CLOSE_EVENT:
  case CTRL_LOGOFF_EVENT:
  case CTRL_SHUTDOWN_EVENT:
    SetEvent(g_StopEvent);
    return TRUE;
  }
  return FALSE;
}

/* 打印程序使用帮助信息 */
static VOID Usage(void) {
  fprintf(stderr, "WinFsp " OVL_NAME "\n"
                  "用法: ovlfs -u <顶层目录> -l <底层目录> [选项]\n"
                  "选项:\n"
                  "  -m <挂载点>   盘符或目录 (默认为自动选择)\n"
                  "  -i <毫秒>     内核元数据缓存超时 (默认值 1000)\n"
                  "  --posix       启用受支持的 POSIX 删除/替换 (默认关闭)\n"
                  "  -t <线程数>   分发线程数 (默认值 0)\n"
                  "  -d <级别>     调试日志级别\n"
                  "  -D <文件>     调试日志文件 (标准错误用 -)\n");
}

/* 程序主入口，解析参数、初始化 WinFsp 并启动文件系统 */
int wmain(int argc, wchar_t **argv) {
  setlocale(LC_ALL, ".UTF-8");
  SetConsoleCP(CP_UTF8);
  SetConsoleOutputCP(CP_UTF8);

  PWSTR UpperArg = 0, LowerArg = 0, MountPoint = 0, DebugLogFile = 0;
  ULONG InfoTimeout = 1000, Threads = 0, DebugLog = 0;
  BOOLEAN EnablePosix = FALSE;

  for (int i = 1; i < argc; i++) {
    if (wcscmp(argv[i], L"--posix") == 0) {
      EnablePosix = TRUE;
    } else if (wcscmp(argv[i], L"-h") == 0) {
      Usage();
      return 0;
    } else if (i + 1 >= argc) {
      Usage();
      return 2;
    } else if (wcscmp(argv[i], L"-u") == 0)
      UpperArg = argv[++i];
    else if (wcscmp(argv[i], L"-l") == 0)
      LowerArg = argv[++i];
    else if (wcscmp(argv[i], L"-m") == 0)
      MountPoint = argv[++i];
    else if (wcscmp(argv[i], L"-i") == 0)
      InfoTimeout = _wtoi(argv[++i]);
    else if (wcscmp(argv[i], L"-t") == 0)
      Threads = _wtoi(argv[++i]);
    else if (wcscmp(argv[i], L"-d") == 0)
      DebugLog = _wtoi(argv[++i]);
    else if (wcscmp(argv[i], L"-D") == 0)
      DebugLogFile = argv[++i];
    else {
      Usage();
      return 2;
    }
  }
  if (!UpperArg || !LowerArg) {
    Usage();
    return 2;
  }

  if (DebugLogFile) {
    HANDLE LogHandle = INVALID_HANDLE_VALUE;
    if (wcscmp(DebugLogFile, L"-") == 0)
      LogHandle = GetStdHandle(STD_ERROR_HANDLE);
    else
      LogHandle = CreateFileW(DebugLogFile, GENERIC_WRITE, FILE_SHARE_READ, 0,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);

    if (LogHandle != INVALID_HANDLE_VALUE && LogHandle != NULL) {
      FspDebugLogSetHandle(LogHandle);
    } else {
      fprintf(stderr, "无法打开日志文件: %ls (错误码: %lu)\n", DebugLogFile,
              GetLastError());
      return 1;
    }
  }

  g_UpperRoot = NormalizeRootDir(UpperArg);
  if (!g_UpperRoot) {
    fprintf(stderr, "无效的顶层目录\n");
    return 1;
  }
  {
    HANDLE h = CreateFileW(g_UpperRoot, FILE_ADD_FILE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "顶层目录不存在或不可写: %ls\n", g_UpperRoot);
      return 1;
    }
    CloseHandle(h);
  }

  g_LowerRoot = NormalizeRootDir(LowerArg);
  if (!g_LowerRoot) {
    fprintf(stderr, "无效的底层目录: %ls\n", LowerArg);
    return 1;
  }
  if (GetFileAttributesW(g_LowerRoot) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "底层目录不存在: %ls\n", g_LowerRoot);
    return 1;
  }

  BOOLEAN UpperHasAcls = FALSE;
  if (!QueryVolumeFeatures(g_UpperRoot, &UpperHasAcls, &g_UpperHasStreams, &g_UpperHasEas) || !UpperHasAcls ||
      !QueryVolumeFeatures(g_LowerRoot, &g_LowerHasAcls, &g_LowerHasStreams, &g_LowerHasEas)) {
    fprintf(stderr, "Unable to determine volume ACL support, or upper lacks ACL support\n");
    return 1;
  }

  if (!LoadEaFunctions()) {
    fprintf(stderr, "Unable to load native file operations\n");
    return 1;
  }

  if (EnablePosix) {
    DWORD Flags = 0;
    if (!QueryVolumeFlags(g_UpperRoot, &Flags) || !(Flags & 0x400u)) {
      /* FILE_SUPPORTS_POSIX_UNLINK_RENAME */
      fprintf(stderr, "--posix requires POSIX unlink/rename support on the upper volume\n");
      return 1;
    }
  }

  CleanCopyStages();
  InitializeCriticalSection(&g_CopyUpCs);
  g_StopEvent = CreateEventW(0, TRUE, FALSE, 0);

  /* WinFsp 卷参数 */
  FSP_FSCTL_VOLUME_PARAMS Vp;
  memset(&Vp, 0, sizeof Vp);
  Vp.Version = sizeof Vp;
  Vp.SectorSize = 512;
  Vp.SectorsPerAllocationUnit = 8; /* 4KB 分配单元 */
  Vp.MaxComponentLength = OVL_MAX_COMPONENT;
  GetSystemTimeAsFileTime((FILETIME *)&Vp.VolumeCreationTime);
  Vp.VolumeSerialNumber =
      (UINT32)(GetTickCount64() >> 8) ^ GetCurrentProcessId();
  Vp.FileInfoTimeout = InfoTimeout; /* 内核元数据缓存 */
  Vp.CaseSensitiveSearch = 0;
  Vp.CasePreservedNames = 1;
  Vp.UnicodeOnDisk = 1;
  Vp.PersistentAcls = 1;
  Vp.ReparsePoints = 1;
  Vp.ReparsePointsAccessCheck = 1;
  Vp.NamedStreams = g_UpperHasStreams;
  Vp.HardLinks = 0;
  Vp.ExtendedAttributes = g_UpperHasEas;
  Vp.ReadOnlyVolume = 0;
  Vp.PostCleanupWhenModifiedOnly = 1; /* 减少无用 Cleanup */
  Vp.PassQueryDirectoryPattern = 0;
  Vp.PassQueryDirectoryFileName = 1; /* 启用 GetDirInfoByName 快路径 */
  Vp.FlushAndPurgeOnCleanup = 0;
  Vp.DeviceControl = 0;
  Vp.UmFileContextIsUserContext2 = 1; /* 每打开实例一个描述符 */
  Vp.AllowOpenInKernelMode = 0;
  Vp.SupportsPosixUnlinkRename = EnablePosix;
  /* SetDelete must observe both extended requests and their cancellation. */
  Vp.PostDispositionWhenNecessaryOnly = !EnablePosix;
  wcscpy_s(Vp.FileSystemName,
           sizeof Vp.FileSystemName / sizeof Vp.FileSystemName[0], g_Label);

  static FSP_FILE_SYSTEM_INTERFACE Iface;
  memset(&Iface, 0, sizeof Iface);
  Iface.GetVolumeInfo = OvlGetVolumeInfo;
  Iface.SetVolumeLabel = OvlSetVolumeLabel;
  Iface.GetSecurityByName = OvlGetSecurityByName;
  Iface.ResolveReparsePoints = OvlResolveReparsePoints;
  Iface.GetReparsePoint = OvlGetReparsePoint;
  Iface.SetReparsePoint = OvlSetReparsePoint;
  Iface.DeleteReparsePoint = OvlDeleteReparsePoint;
  Iface.GetSecurity = OvlGetSecurity;
  Iface.SetSecurity = OvlSetSecurity;
  Iface.Create = OvlCreate;
  Iface.Open = OvlOpen;
  Iface.Overwrite = OvlOverwrite;
  Iface.CreateEx = OvlCreateEx;
  Iface.OverwriteEx = OvlOverwriteEx;
  Iface.GetEa = OvlGetEa;
  Iface.SetEa = OvlSetEa;
  Iface.Cleanup = OvlCleanup;
  Iface.Close = OvlClose;
  Iface.Read = OvlRead;
  Iface.Write = OvlWrite;
  Iface.Flush = OvlFlush;
  Iface.GetFileInfo = OvlGetFileInfo;
  Iface.GetStreamInfo = OvlGetStreamInfo;
  Iface.SetBasicInfo = OvlSetBasicInfo;
  Iface.SetFileSize = OvlSetFileSize;
  Iface.CanDelete = OvlCanDelete;
  Iface.SetDelete = OvlSetDelete;
  Iface.Rename = OvlRename;
  Iface.ReadDirectory = OvlReadDirectory;
  Iface.GetDirInfoByName = OvlGetDirInfoByName;
  Iface.DispatcherStopped = OvlDispatcherStopped;

  NTSTATUS R = FspFileSystemPreflight(OVL_DISK_DEVICE_NAME, MountPoint);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Preflight 失败: %08lX\n", R);
    return 1;
  }
  FSP_FILE_SYSTEM *FileSystem;
  R = FspFileSystemCreate(OVL_DISK_DEVICE_NAME, &Vp, &Iface, &FileSystem);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Create 失败: %08lX\n", R);
    return 1;
  }
  if (DebugLog)
    FspFileSystemSetDebugLog(FileSystem, DebugLog);
  R = FspFileSystemSetMountPoint(FileSystem, MountPoint);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "挂载失败: %08lX\n", R);
    return 1;
  }
  g_MountRoot = NormalizeMountRoot(FspFileSystemMountPoint(FileSystem));
  R = FspFileSystemStartDispatcher(FileSystem, Threads);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "启动分发器失败: %08lX\n", R);
    return 1;
  }

  SetConsoleCtrlHandler(CtrlHandler, TRUE);
  printf(OVL_NAME " 已挂载: %ls (顶层: %ls, 底层: %ls)\n",
         FspFileSystemMountPoint(FileSystem), g_UpperRoot, g_LowerRoot);
  fflush(stdout);

  WaitForSingleObject(g_StopEvent, INFINITE);

  FspFileSystemStopDispatcher(FileSystem);
  free(g_MountRoot);
  FspFileSystemRemoveMountPoint(FileSystem);
  FspFileSystemDelete(FileSystem);
  printf(OVL_NAME " 已卸载\n");
  return 0;
}
