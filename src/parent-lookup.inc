/* One lower query for an ordinary deep chain. Opening a fresh root
   avoids retaining an old backing directory across requests. */
static BOOL TryLowerParentPrefix(PWSTR Name, SIZE_T First, PSIZE_T Checked,
                                 PSIZE_T UpperChecked) {
  *UpperChecked = 0;
  PWSTR Second = wcschr(Name + First + 1, L'\\');
  PWSTR Third = Second ? wcschr(Second + 1, L'\\') : NULL;
  PWSTR Last = wcsrchr(Name, L'\\');
  if (!Third || !Last[1] || ReservedMetadataPath(Name))
    return FALSE;

  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Upper)
    return FALSE;
  SIZE_T Offset = wcslen(Upper) - wcslen(Name);
  BOOL LowerRun = FALSE;
  for (PWSTR End = Name + First; End; End = wcschr(End + 1, L'\\')) {
    /* Don't preflight a remainder too short to benefit. */
    if (!LowerRun && !Third) {
      free(Upper);
      return FALSE;
    }
    SIZE_T Length = End - Name;
    Upper[Offset + Length] = 0;
    DWORD Attr = GetFileAttributesW(Upper);
    DWORD Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    Upper[Offset + Length] = L'\\';
    if (!LowerRun && Attr != INVALID_FILE_ATTRIBUTES &&
        (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
            FILE_ATTRIBUTE_DIRECTORY) {
      *UpperChecked = Length;
      Third = wcschr(Third + 1, L'\\');
      continue;
    }
    BOOLEAN Hidden = FALSE;
    NTSTATUS Visibility = STATUS_OBJECT_NAME_NOT_FOUND;
    if (MissingPath(Error)) {
      if (LowerRun)
        Visibility = QueryWhiteoutSpan(Name, Length, &Hidden);
      else {
        /* A recreated upper directory can still hide its lower subtree. */
        *End = 0;
        Visibility = QueryLowerHiddenFrom(Name, TRUE, 0, &Hidden);
        *End = L'\\';
      }
    }
    BOOL Visible = Visibility == STATUS_SUCCESS && !Hidden;
    if (!Visible) {
      free(Upper);
      return FALSE;
    }
    LowerRun = TRUE;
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
