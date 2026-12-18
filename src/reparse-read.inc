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
static NTSTATUS QueryLinkByName(PWSTR Name, BOOLEAN IsDirectory,
                                 PVOID Buffer, SIZE_T *Size, PSIZE_T Checked) {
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
    NTSTATUS R = QueryLowerHiddenFrom(Name, TRUE, Checked ? *Checked : 0, &Hidden);
    if (!NT_SUCCESS(R) || Hidden)
      return Hidden ? STATUS_OBJECT_NAME_NOT_FOUND : R;
    if (Checked)
      *Checked = wcslen(Name);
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

static NTSTATUS GetRelativeLinkByName(FSP_FILE_SYSTEM *Fs, PVOID Context,
                                      PWSTR Name, BOOLEAN IsDirectory,
                                      PVOID Buffer, SIZE_T *Size) {
  (void)Fs;
  (void)Context;
  return QueryLinkByName(Name, IsDirectory, Buffer, Size, NULL);
}

static NTSTATUS OvlResolveReparsePoints(FSP_FILE_SYSTEM *Fs, PWSTR Name,
                                        UINT32 Index, BOOLEAN ResolveLast,
                                        PIO_STATUS_BLOCK IoStatus, PVOID Buffer, SIZE_T *Size) {
  return FspFileSystemResolveReparsePoints(Fs, GetRelativeLinkByName, NULL,
                                           Name, Index, ResolveLast, IoStatus, Buffer, Size);
}

#include "parent-lookup.inc"

/* WinFsp checks the final component from its own attributes. Check any
   interior components before letting a backing open follow them. */
static NTSTATUS CheckLinkParents(PCWSTR Name, PUINT32 Index, PSIZE_T Checked) {
  *Checked = 0;
  PCWSTR First = *Name ? wcschr(Name + 1, L'\\') : NULL;
  if (!First)
    return STATUS_SUCCESS;
  if (g_BatchUpperParents && TryUpperParentChain(Name, First))
    return STATUS_SUCCESS;
  PWSTR Copy = StrDup(Name);
  if (!Copy)
    return STATUS_NO_MEMORY;
  NTSTATUS R = STATUS_SUCCESS;
  PWSTR Part = Copy + (*Copy == L'\\');
  if (g_BatchLowerParents) {
    SIZE_T UpperChecked;
    if (TryLowerParentPrefix(Copy, First - Name, Checked, &UpperChecked)) {
      free(Copy);
      return STATUS_SUCCESS;
    }
    if (UpperChecked) {
      Part = Copy + UpperChecked + 1;
      First = wcschr(Name + UpperChecked + 1, L'\\');
    }
  }
  for (PWSTR End = Copy + (First - Name); End && End[1];
       Part = End + 1, End = wcschr(Part, L'\\')) {
    *End = 0;
    R = QueryLinkByName(Copy, TRUE, NULL, NULL, Checked);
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

