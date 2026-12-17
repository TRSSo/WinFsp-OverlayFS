/* Scratch benchmark only. Compare process-lifetime pinning with a root
   opened lazily for one parent walk and released before it returns. */
typedef struct {
  LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
  ULONG FileAttributes;
} BENCH_PARENT_BASIC;
typedef NTSTATUS (NTAPI *BENCH_QUERY_ATTRS)(POBJECT_ATTRIBUTES, BENCH_PARENT_BASIC *);

static INIT_ONCE BenchParentOnce = INIT_ONCE_STATIC_INIT;
#ifdef BENCH_PARENT_SCOPED
static __declspec(thread) HANDLE BenchScopedRoot;
static __declspec(thread) BOOL BenchScopedAttempted;
#else
static HANDLE BenchPinnedRoot = INVALID_HANDLE_VALUE;
#endif
static BENCH_QUERY_ATTRS BenchParentQuery;
static LONG BenchParentUsed;

static BOOL CALLBACK BenchInitParent(PINIT_ONCE Once, PVOID Parameter, PVOID *Context) {
  (void)Once; (void)Parameter; (void)Context;
  BenchParentQuery = (BENCH_QUERY_ATTRS)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                      "NtQueryAttributesFile");
#ifndef BENCH_PARENT_SCOPED
  if (BenchParentQuery)
    BenchPinnedRoot = CreateFileW(g_LowerRoot, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                                  OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
#endif
  return TRUE;
}

static HANDLE BenchRootForWalk(void) {
  InitOnceExecuteOnce(&BenchParentOnce, BenchInitParent, NULL, NULL);
#ifdef BENCH_PARENT_SCOPED
  if (!BenchScopedAttempted) {
    BenchScopedAttempted = TRUE;
    BenchScopedRoot = BenchParentQuery ?
        CreateFileW(g_LowerRoot, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                    OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL) :
        INVALID_HANDLE_VALUE;
  }
  return BenchScopedRoot;
#else
  return BenchPinnedRoot;
#endif
}

static VOID BenchEndParentWalk(void) {
#ifdef BENCH_PARENT_SCOPED
  if (BenchScopedAttempted && BenchScopedRoot != INVALID_HANDLE_VALUE)
    CloseHandle(BenchScopedRoot);
  BenchScopedAttempted = FALSE;
#endif
}

#ifndef BENCH_PARENT_BATCHED
static DWORD BenchParentAttributes(PCWSTR Name, PCWSTR Full) {
  HANDLE Root = BenchRootForWalk();
  if (Root != INVALID_HANDLE_VALUE) {
    PCWSTR Relative = Name + (*Name == L'\\');
    SIZE_T Length = wcslen(Relative);
    if (Length && Length <= USHRT_MAX / sizeof(WCHAR)) {
      UNICODE_STRING Path = {0};
      Path.Buffer = (PWSTR)Relative;
      Path.Length = Path.MaximumLength = (USHORT)(Length * sizeof(WCHAR));
      OBJECT_ATTRIBUTES Object;
      InitializeObjectAttributes(&Object, &Path, OBJ_CASE_INSENSITIVE, Root, NULL);
      BENCH_PARENT_BASIC Info;
      if (BenchParentQuery(&Object, &Info) == STATUS_SUCCESS &&
          (Info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
              FILE_ATTRIBUTE_DIRECTORY) {
        if (InterlockedCompareExchange(&BenchParentUsed, 1, 0) == 0) {
          puts("PARENT native relative directory query exercised");
          fflush(stdout);
        }
        return Info.FileAttributes;
      }
    }
  }
  return GetFileAttributesW(Full);
}

#else
/* A diagnostic alternative: the upper tree and whiteouts still take
   precedence. Only batch when every ancestor is on the lower layer.
   Any uncertainty goes through the unchanged component-by-component walk. */
static BOOL BenchTryParentPrefix(PWSTR Name, SIZE_T First, PSIZE_T Checked,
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
    DWORD Error = GetLastError();
    Upper[Offset + Length] = L'\\';
    BOOLEAN Hidden;
    *End = 0;
    BOOL Visible = Attr == INVALID_FILE_ATTRIBUTES && MissingPath(Error) &&
                   QueryWhiteout(Name, &Hidden) == STATUS_SUCCESS && !Hidden;
    *End = L'\\';
    if (!Visible) {
      /* The regular upper-directory result already answers the first
         component of the legacy walk. Do not repeat its path query. */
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
  HANDLE Root = BenchRootForWalk();
  if (Root == INVALID_HANDLE_VALUE) {
    BenchEndParentWalk();
    return FALSE;
  }
  UNICODE_STRING Path = {0};
  Path.Buffer = (PWSTR)Relative;
  Path.Length = Path.MaximumLength = (USHORT)(Length * sizeof(WCHAR));
  OBJECT_ATTRIBUTES Object;
  /* OBJ_DONT_REPARSE: the lower path must not traverse a reparse point. */
  InitializeObjectAttributes(&Object, &Path, OBJ_CASE_INSENSITIVE | 0x1000, Root, NULL);
  BENCH_PARENT_BASIC Info;
  NTSTATUS Status = BenchParentQuery(&Object, &Info);
  BenchEndParentWalk();
  if (Status != STATUS_SUCCESS ||
      (Info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
          FILE_ATTRIBUTE_DIRECTORY)
    return FALSE;

  *Checked = Last - Name;
  if (InterlockedCompareExchange(&BenchParentUsed, 1, 0) == 0) {
    puts("PARENT native relative directory query exercised");
    fflush(stdout);
  }
  return TRUE;
}
#endif
