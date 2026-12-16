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

