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

static NTSTATUS LookupStreamBase(PCWSTR Name, PCWSTR Suffix, STREAM_VIEW *View) {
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
  SIZE_T Checked;
  NTSTATUS R = CheckLinkParents(View->Rel, NULL, &Checked);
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
    R = QueryLowerHiddenFrom(View->Rel, TRUE, Checked, &Hidden);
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
  (void)Fs;
  PCWSTR Stream = StreamSuffix(Name);
  if (Stream) {
    STREAM_VIEW View = {0};
    NTSTATUS R = LookupStreamBase(Name, Stream, &View);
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
  SIZE_T Checked;
  NTSTATUS Prefix = CheckLinkParents(Name, Attributes, &Checked);
  if (Prefix != STATUS_SUCCESS)
    return Prefix;
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Upper)
    return STATUS_NO_MEMORY;
  NTSTATUS R = QueryNamedSecurity(Upper, FALSE, Attributes, Sd, Size);
  if (R != STATUS_OBJECT_NAME_NOT_FOUND && R != STATUS_OBJECT_PATH_NOT_FOUND)
    goto Done;

  BOOLEAN Hidden;
  NTSTATUS Visibility = QueryLowerHiddenFrom(Name, TRUE, Checked, &Hidden);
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

