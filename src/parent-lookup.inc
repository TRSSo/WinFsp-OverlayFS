/* One lower query for an ordinary deep chain, never a persistent root
   handle. The filesystem identification only selects when to try this;
   successful no-reparse resolution is required on the fresh handle. */
static BOOL TryLowerParentPrefix(PWSTR Name, SIZE_T First, PSIZE_T Checked,
                                 BOOL *FirstUpperDirectory) {
  *FirstUpperDirectory = FALSE;
  PCWSTR Second = wcschr(Name + First + 1, L'\\');
  PWSTR Last = wcsrchr(Name, L'\\');
  if (!Second || Last <= Second || !Last[1] || ReservedMetadataPath(Name))
    return FALSE;

  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Upper)
    return FALSE;
  SIZE_T Offset = wcslen(Upper) - wcslen(Name);
  for (PWSTR End = Name + First; End; End = wcschr(End + 1, L'\\')) {
    SIZE_T Length = End - Name;
    Upper[Offset + Length] = 0;
    DWORD Attr = GetFileAttributesW(Upper);
    DWORD Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    Upper[Offset + Length] = L'\\';
    BOOLEAN Hidden;
    *End = 0;
    BOOL Visible = MissingPath(Error) && QueryWhiteout(Name, &Hidden) == STATUS_SUCCESS && !Hidden;
    *End = L'\\';
    if (!Visible) {
      if (Length == First && Attr != INVALID_FILE_ATTRIBUTES &&
          (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
              FILE_ATTRIBUTE_DIRECTORY)
        *FirstUpperDirectory = TRUE;
      free(Upper);
      return FALSE;
    }
    if (End == Last)
      break;
  }
  free(Upper);

  PCWSTR Relative = Name + (*Name == L'\\');
  SIZE_T Length = Last - Relative;
  if (!Length || Length > USHRT_MAX / sizeof(WCHAR))
    return FALSE;
  HANDLE Root = CreateFileW(g_LowerRoot, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                            OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Root == INVALID_HANDLE_VALUE)
    return FALSE;
  UNICODE_STRING Path = {0};
  Path.Buffer = (PWSTR)Relative;
  Path.Length = Path.MaximumLength = (USHORT)(Length * sizeof(WCHAR));
  OBJECT_ATTRIBUTES Object;
  /* OBJ_DONT_REPARSE: do not follow an intermediate or final reparse point. */
  InitializeObjectAttributes(&Object, &Path, OBJ_CASE_INSENSITIVE | 0x1000, Root, NULL);
  OVL_BASIC_ATTRIBUTES Info;
  NTSTATUS Status = g_QueryNamedAttributes(&Object, &Info);
  CloseHandle(Root);
  if (Status != STATUS_SUCCESS ||
      (Info.Attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
          FILE_ATTRIBUTE_DIRECTORY)
    return FALSE;

  *Checked = Last - Name;
  return TRUE;
}
