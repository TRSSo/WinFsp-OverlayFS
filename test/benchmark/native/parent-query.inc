/* Scratch benchmark only. Hold the lower root for this experiment; pinning
   a directory does not establish production semantics for root replacement. */
typedef struct {
  LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
  ULONG FileAttributes;
} BENCH_PARENT_BASIC;
typedef NTSTATUS (NTAPI *BENCH_QUERY_ATTRS)(POBJECT_ATTRIBUTES, BENCH_PARENT_BASIC *);

static INIT_ONCE BenchParentOnce = INIT_ONCE_STATIC_INIT;
static HANDLE BenchParentRoot = INVALID_HANDLE_VALUE;
static BENCH_QUERY_ATTRS BenchParentQuery;
static LONG BenchParentUsed;

static BOOL CALLBACK BenchInitParent(PINIT_ONCE Once, PVOID Parameter, PVOID *Context) {
  (void)Once; (void)Parameter; (void)Context;
  BenchParentQuery = (BENCH_QUERY_ATTRS)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                      "NtQueryAttributesFile");
  if (BenchParentQuery)
    BenchParentRoot = CreateFileW(g_LowerRoot, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                                  OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  return TRUE;
}

static DWORD BenchParentAttributes(PCWSTR Name, PCWSTR Full) {
  InitOnceExecuteOnce(&BenchParentOnce, BenchInitParent, NULL, NULL);
  if (BenchParentRoot != INVALID_HANDLE_VALUE) {
    PCWSTR Relative = Name + (*Name == L'\\');
    SIZE_T Length = wcslen(Relative);
    if (Length && Length <= USHRT_MAX / sizeof(WCHAR)) {
      UNICODE_STRING Path = {0};
      Path.Buffer = (PWSTR)Relative;
      Path.Length = Path.MaximumLength = (USHORT)(Length * sizeof(WCHAR));
      OBJECT_ATTRIBUTES Object;
      InitializeObjectAttributes(&Object, &Path, OBJ_CASE_INSENSITIVE, BenchParentRoot, NULL);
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
