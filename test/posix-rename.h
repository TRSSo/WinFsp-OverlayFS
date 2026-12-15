/* Shared by the client and the CI-only backing move adapter. */
static NTSTATUS ProbePosixReplace(HANDLE Source, PCWSTR Leaf) {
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
  Info.FileNameLength = (ULONG)(Length * sizeof(WCHAR));
  memcpy(Info.FileName, Leaf, Info.FileNameLength);
  IO_STATUS_BLOCK Io = {0};
  return SetInfo(Source, &Io, &Info, (ULONG)((BYTE *)Info.FileName - (BYTE *)&Info) +
                 Info.FileNameLength, (FILE_INFORMATION_CLASS)65 /* FileRenameInformationEx */);
}
