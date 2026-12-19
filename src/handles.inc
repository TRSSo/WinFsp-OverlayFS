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
  if (Extended) {
    PCWSTR Volume = Full + 4;
    /* A WinFsp device root is also usable without a DOS drive letter. */
    static const WCHAR DevicePrefix[] = L"GLOBALROOT\\Device\\";
    const SIZE_T PrefixLength = ARRAYSIZE(DevicePrefix) - 1;
    if (_wcsnicmp(Volume, DevicePrefix, PrefixLength) == 0)
      Volume += PrefixLength;
    if (_wcsnicmp(Volume, L"Volume{", 7) == 0) {
      PCWSTR End = wcschr(Volume + 7, L'}');
      if (End && End[1] == L'\\')
        Keep = (End - Full) + 2;
    }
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

/* The kernel volume name keeps equal names on different volumes distinct.
   Normalized names also resolve junction and drive aliases where supported. */
static PWSTR ResolveBackingRoot(HANDLE H) {
  const DWORD Flags = FILE_NAME_NORMALIZED | VOLUME_NAME_NT;
  DWORD Capacity = GetFinalPathNameByHandleW(H, NULL, 0, Flags);
  if (!Capacity)
    return NULL;
  PWSTR Name = malloc((SIZE_T)Capacity * sizeof(WCHAR));
  if (!Name)
    return NULL;
  DWORD Count = GetFinalPathNameByHandleW(H, Name, Capacity, Flags);
  if (!Count || Count >= Capacity) {
    free(Name);
    return NULL;
  }
  while (Count && Name[Count - 1] == L'\\')
    Name[--Count] = 0;
  return Name;
}

/* Normalized kernel paths from ResolveBackingRoot have no trailing separator. */
static BOOLEAN IsNestedBackingRoot(PCWSTR Parent, PCWSTR Candidate) {
  SIZE_T Length = wcslen(Parent);
  return !wcsncmp(Candidate, Parent, Length) && Candidate[Length] == L'\\';
}

/* Follow a configured backing mount, but reject a file used as its root. */
static DWORD CheckBackingRoot(PCWSTR Path, DWORD Access, PWSTR *Resolved) {
  *Resolved = NULL;
  HANDLE H = CreateFileW(Path, Access | FILE_READ_ATTRIBUTES, OVL_SHARE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return GetLastError();
  FILE_BASIC_INFO Basic;
  DWORD Error;
  if (!GetFileInformationByHandleEx(H, FileBasicInfo, &Basic, sizeof Basic))
    Error = GetLastError();
  else
    Error = (Basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? ERROR_SUCCESS : ERROR_DIRECTORY;
  if (Error == ERROR_SUCCESS)
    *Resolved = ResolveBackingRoot(H);
  CloseHandle(H);
  return Error;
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
  if (Desc->RetainedLower)
    CloseHandle(Desc->RetainedLower);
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

/* User-mode layout of the fixed FileAllInformation prefix and name tail. */
enum { OVL_FILE_ALL_CLASS = 18 };
typedef struct {
  FILE_BASIC_INFO Basic;
  struct { LARGE_INTEGER Allocation, Eof; ULONG Links; BOOLEAN DeletePending, Directory; } Standard;
  LARGE_INTEGER Index;
  ULONG Ea, Access;
  LARGE_INTEGER Position;
  ULONG Mode, Alignment, NameBytes;
  WCHAR Name[1024];
} OVL_FILE_ALL_INFO;
C_ASSERT(FIELD_OFFSET(OVL_FILE_ALL_INFO, Name) == 100);

static BOOL TryFileAllInfo(HANDLE h, FSP_FSCTL_FILE_INFO *Fi) {
  OVL_FILE_ALL_INFO Info;
  IO_STATUS_BLOCK Io = {0};
  const ULONG Prefix = FIELD_OFFSET(OVL_FILE_ALL_INFO, Name);
  /* A long name or a backing filesystem without this class uses the original
     queries. Keep reparse tag handling on that path as well. */
  if (!g_QueryInfo ||
      g_QueryInfo(h, &Io, &Info, sizeof Info, (FILE_INFORMATION_CLASS)OVL_FILE_ALL_CLASS) != STATUS_SUCCESS ||
      Io.Information < Prefix || Io.Information > sizeof Info ||
      Info.NameBytes > Io.Information - Prefix || Info.NameBytes % sizeof(WCHAR) ||
      !Info.Basic.FileAttributes || (Info.Basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
      !Info.Basic.ChangeTime.QuadPart || Info.Standard.Eof.QuadPart < 0)
    return FALSE;

  memset(Fi, 0, sizeof *Fi);
  UINT64 Size = (UINT64)Info.Standard.Eof.QuadPart;
  Fi->FileAttributes = Info.Basic.FileAttributes;
  Fi->FileSize = Size;
  Fi->AllocationSize = (Size + g_AllocUnit - 1) & ~(g_AllocUnit - 1);
  if (!(Fi->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
      Info.Standard.Allocation.QuadPart >= 0 && (UINT64)Info.Standard.Allocation.QuadPart >= Size)
    Fi->AllocationSize = (UINT64)Info.Standard.Allocation.QuadPart;
  Fi->CreationTime = (UINT64)Info.Basic.CreationTime.QuadPart;
  Fi->LastAccessTime = (UINT64)Info.Basic.LastAccessTime.QuadPart;
  Fi->LastWriteTime = (UINT64)Info.Basic.LastWriteTime.QuadPart;
  Fi->ChangeTime = (UINT64)Info.Basic.ChangeTime.QuadPart;
  Fi->IndexNumber = (UINT64)Info.Index.QuadPart;
  if (g_UpperHasEas && Info.Ea > sizeof(ULONG))
    Fi->EaSize = Info.Ea - sizeof(ULONG);
  return TRUE;
}

static NTSTATUS GetFileInfoFromHandleLegacy(HANDLE h, FSP_FSCTL_FILE_INFO *Fi) {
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

/* 从句柄获取文件信息并填充到 FSP_FSCTL_FILE_INFO 结构 */
static NTSTATUS GetFileInfoFromHandle(HANDLE h, FSP_FSCTL_FILE_INFO *Fi) {
  return TryFileAllInfo(h, Fi) ? STATUS_SUCCESS : GetFileInfoFromHandleLegacy(h, Fi);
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

static UINT32 WriteThroughOption(const OVL_DESC *Desc) {
  return Desc->WriteThrough ? FILE_WRITE_THROUGH : 0;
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

