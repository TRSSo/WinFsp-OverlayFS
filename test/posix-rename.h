/* Shared by the client and the CI-only backing move adapter. */
static NTSTATUS ProbeRenameEx(HANDLE Source, HANDLE Parent, PCWSTR Leaf, ULONG Flags) {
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
  Info.Flags = Flags;
  Info.RootDirectory = Parent;
  Info.FileNameLength = (ULONG)(Length * sizeof(WCHAR));
  memcpy(Info.FileName, Leaf, Info.FileNameLength);
  IO_STATUS_BLOCK Io = {0};
  return SetInfo(Source, &Io, &Info, (ULONG)((BYTE *)Info.FileName - (BYTE *)&Info) +
                 Info.FileNameLength, (FILE_INFORMATION_CLASS)65 /* FileRenameInformationEx */);
}

static NTSTATUS ProbeRenamePathEx(HANDLE Source, PCWSTR From, PCWSTR To, ULONG Flags) {
  PCWSTR Src = wcsrchr(From, L'\\'), Dst = wcsrchr(To, L'\\');
  if (!Src || !Dst)
    return STATUS_INVALID_PARAMETER;
  if (Src - From == Dst - To && !wcsncmp(From, To, (SIZE_T)(Src - From)))
    return ProbeRenameEx(Source, NULL, Dst + 1, Flags);

  PWSTR ParentPath = StrDup(To);
  if (!ParentPath)
    return STATUS_NO_MEMORY;
  ParentPath[Dst - To] = L'\0';
  HANDLE Parent = CreateFileW(ParentPath, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  NTSTATUS R = Parent == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
  free(ParentPath);
  if (NT_SUCCESS(R)) {
    R = ProbeRenameEx(Source, Parent, Dst + 1, Flags);
    CloseHandle(Parent);
  }
  return R;
}

static NTSTATUS ProbePosixReplacePath(HANDLE Source, PCWSTR From, PCWSTR To) {
  return ProbeRenamePathEx(Source, From, To, 3 /* REPLACE | POSIX */);
}
