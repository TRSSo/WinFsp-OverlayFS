/* Shared by the client and the CI-only backing move adapter. */
static NTSTATUS ProbePosixReplace(HANDLE Source, HANDLE Parent, PCWSTR Leaf) {
  typedef NTSTATUS (NTAPI *SET_INFO)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                     FILE_INFORMATION_CLASS);
  struct {
    ULONG Flags;
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[96];
  } Info = {0};
  SIZE_T Length = wcslen(Leaf);
  if (!Length || Length >= ARRAYSIZE(Info.FileName) || wcspbrk(Leaf, L"\\/"))
    return STATUS_INVALID_PARAMETER;

  SET_INFO SetInfo = (SET_INFO)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                             "NtSetInformationFile");
  if (!SetInfo)
    return STATUS_NOT_SUPPORTED;
  Info.Flags = 3; /* REPLACE_IF_EXISTS | POSIX_SEMANTICS */
  Info.RootDirectory = Parent;
  Info.FileNameLength = (ULONG)(Length * sizeof(WCHAR));
  memcpy(Info.FileName, Leaf, Info.FileNameLength);
  IO_STATUS_BLOCK Io = {0};
  return SetInfo(Source, &Io, &Info, (ULONG)((BYTE *)Info.FileName - (BYTE *)&Info) +
                 Info.FileNameLength, (FILE_INFORMATION_CLASS)65 /* FileRenameInformationEx */);
}

static NTSTATUS ProbePosixReplacePath(HANDLE Source, PCWSTR From, PCWSTR To) {
  PCWSTR Src = wcsrchr(From, L'\\'), Dst = wcsrchr(To, L'\\');
  if (!Src || !Dst)
    return STATUS_INVALID_PARAMETER;
  if (Src - From == Dst - To && !wcsncmp(From, To, (SIZE_T)(Src - From)))
    return ProbePosixReplace(Source, NULL, Dst + 1);

  PWSTR ParentPath = StrDup(To);
  if (!ParentPath)
    return STATUS_NO_MEMORY;
  ParentPath[Dst - To] = L'\0';
  HANDLE Parent = CreateFileW(ParentPath, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  NTSTATUS R = Parent == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
  free(ParentPath);
  if (NT_SUCCESS(R)) {
    R = ProbePosixReplace(Source, Parent, Dst + 1);
    CloseHandle(Parent);
  }
  return R;
}
