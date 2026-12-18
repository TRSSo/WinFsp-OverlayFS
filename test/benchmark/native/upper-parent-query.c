/* Benchmark only: compare live checks of an already existing upper chain. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <wchar.h>

typedef struct {
  LARGE_INTEGER Created, Accessed, Written, Changed;
  ULONG Attributes;
} ATTRS;
typedef NTSTATUS (NTAPI *QUERY_ATTRS)(POBJECT_ATTRIBUTES, ATTRS *);
typedef NTSTATUS (NTAPI *OPEN_PROBE)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                       PIO_STATUS_BLOCK, ULONG, ULONG);

enum { PrefixLimit = 8, Samples = 5, Iterations = 256 };
typedef enum { Walk, NativeWalk, FreshRoot, Absolute, HeldRoot, MethodCount } METHOD;
static const char *Methods[] = {"per-ancestor", "native-per-ancestor", "fresh-root", "absolute", "held-root-diagnostic"};
static QUERY_ATTRS QueryAttributes;
static LONGLONG Frequency;
static WCHAR RootPath[1024];

typedef struct {
  WCHAR Partial[PrefixLimit][1024];
  WCHAR Native[PrefixLimit][1024];
  PCWSTR Relative;
  unsigned Count;
} CHAIN;

typedef struct { BOOL Accept; ULONG Code; DWORD Attr; } RESULT;

static BOOL BuildChain(PCWSTR Root, PCWSTR Relative, CHAIN *Chain) {
  Chain->Relative = Relative;
  Chain->Count = 0;
  for (PCWSTR End = Relative;;) {
    End = wcschr(End, L'\\');
    int Count = End ? (int)(End - Relative) : (int)wcslen(Relative);
    if (Chain->Count >= PrefixLimit ||
        swprintf_s(Chain->Partial[Chain->Count], 1024, L"\\\\?\\%ls\\%.*ls", Root, Count, Relative) < 0 ||
        swprintf_s(Chain->Native[Chain->Count], 1024, L"\\??\\%ls\\%.*ls", Root, Count, Relative) < 0)
      return FALSE;
    ++Chain->Count;
    if (!End)
      break;
    ++End;
  }
  return TRUE;
}

static BOOL OrdinaryDirectory(DWORD Attr) {
  return (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY;
}

static HANDLE OpenRoot(void) {
  /* The configured upper root can itself be a mount point. Follow that
     mount to reach its filesystem; reject reparses below it in the query. */
  return CreateFileW(RootPath, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static RESULT QueryNative(PCWSTR Value, HANDLE Root, ULONG Flags) {
  USHORT Length = (USHORT)(wcslen(Value) * sizeof(WCHAR));
  UNICODE_STRING Name = {Length, Length, (PWSTR)Value};
  OBJECT_ATTRIBUTES Object = {sizeof Object, Root, &Name, Flags, NULL, NULL};
  ATTRS Info = {0};
  NTSTATUS Status = QueryAttributes(&Object, &Info);
  return (RESULT){Status == 0 && OrdinaryDirectory(Info.Attributes), (ULONG)Status,
                  Status == 0 ? Info.Attributes : INVALID_FILE_ATTRIBUTES};
}

static RESULT QueryChain(const CHAIN *Chain, METHOD Method, HANDLE Held) {
  if (Method == NativeWalk) {
    /* Like the Win32 walker, check each prefix before touching the next one.
       Allow resolution of the configured host mount, not unchecked descendants. */
    RESULT R;
    for (unsigned I = 0; I < Chain->Count; ++I) {
      R = QueryNative(Chain->Native[I], NULL, 0x40);
      if (!R.Accept)
        return R;
    }
    return R;
  }
  if (Method == Walk) {
    DWORD Attr = INVALID_FILE_ATTRIBUTES;
    for (unsigned I = 0; I < Chain->Count; ++I) {
      Attr = GetFileAttributesW(Chain->Partial[I]);
      if (Attr == INVALID_FILE_ATTRIBUTES)
        return (RESULT){FALSE, GetLastError(), Attr};
      if (!OrdinaryDirectory(Attr))
        return (RESULT){FALSE, ERROR_SUCCESS, Attr};
    }
    return (RESULT){TRUE, ERROR_SUCCESS, Attr};
  }
  HANDLE Root = Method == FreshRoot ? OpenRoot() : Method == HeldRoot ? Held : NULL;
  if (Root == INVALID_HANDLE_VALUE)
    return (RESULT){FALSE, GetLastError(), INVALID_FILE_ATTRIBUTES};
  PCWSTR Value = Method == Absolute ? Chain->Native[Chain->Count - 1] : Chain->Relative;
  RESULT R = QueryNative(Value, Root, 0x40 | 0x1000);
  if (Method == FreshRoot)
    CloseHandle(Root);
  return R;
}

int wmain(int argc, WCHAR **argv) {
  if (argc != 2 || !argv[1][0] || argv[1][1] != L':' || argv[1][2] != L'\\' ||
      swprintf_s(RootPath, ARRAYSIZE(RootPath), L"\\\\?\\%ls", argv[1]) < 0)
    return 2;
  LARGE_INTEGER Clock;
  if (!QueryPerformanceFrequency(&Clock))
    return 2;
  Frequency = Clock.QuadPart;
  QueryAttributes = (QUERY_ATTRS)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryAttributesFile");
  if (!QueryAttributes)
    return 3;
  HANDLE Held = OpenRoot();
  if (Held == INVALID_HANDLE_VALUE)
    return 4;

  puts("kind,scenario,method,round,accepted,status,attributes,mean_us");
  const struct { const char *Name; PCWSTR Path; int Ordinary; } Cases[] = {
    {"ordinary-1", L"a", TRUE}, {"ordinary-3", L"a\\b\\c", TRUE},
    {"ordinary-5", L"a\\b\\c\\d\\e", TRUE},
    {"missing", L"a\\missing\\child", FALSE}, {"file-in-path", L"a\\file\\child", FALSE},
    {"junction-final", L"junction", FALSE}, {"junction-middle", L"junction\\child", FALSE},
    {"symlink-final", L"link", FALSE}, {"symlink-middle", L"link\\child", FALSE},
    {"dangling", L"dangling\\child", FALSE},
    {"acl-readattrs-final", L"restricted", -1},
    {"acl-readattrs-ancestor", L"restricted\\child", -1},
    {"acl-traverse-final", L"restricted-traverse", -1},
    {"acl-traverse-ancestor", L"restricted-traverse\\child", -1}
  };
  CHAIN Chain[ARRAYSIZE(Cases)];
  BOOL Safe[MethodCount] = {TRUE, TRUE, TRUE, TRUE, TRUE};
  for (unsigned I = 0; I < ARRAYSIZE(Cases); ++I) {
    if (!BuildChain(argv[1], Cases[I].Path, &Chain[I]))
      return 5;
    RESULT Expected = QueryChain(&Chain[I], Walk, Held);
    if (Cases[I].Ordinary >= 0 && Expected.Accept != Cases[I].Ordinary) {
      fprintf(stderr, "Unexpected reference result for %s: accepted=%d code=0x%08lX\n",
              Cases[I].Name, Expected.Accept, Expected.Code);
      return 6;
    }
    /* Make a positive control which would succeed if the API followed links. */
    if (I == 6 || I == 8) {
      DWORD Attr = GetFileAttributesW(Chain[I].Partial[Chain[I].Count - 1]);
      if (!OrdinaryDirectory(Attr))
        return 7;
    }
    for (METHOD M = Walk; M < MethodCount; ++M) {
      RESULT R = QueryChain(&Chain[I], M, Held);
      if (R.Accept != Expected.Accept)
        Safe[M] = FALSE;
      printf("guard,%s,%s,0,%d,0x%08lX,0x%08lX,0\n",
             Cases[I].Name, Methods[M], R.Accept, R.Code, R.Attr);
    }
  }
  /* A normal attribute-by-name API is not the same as an explicit handle
     access check. Verify the deny ACE separately rather than assuming the
     current walker must fail. */
  OPEN_PROBE OpenProbe = (OPEN_PROBE)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenFile");
  if (!OpenProbe)
    return 9;
  for (unsigned I = 10; I <= 11; ++I) {
    PCWSTR Value = Chain[I].Native[Chain[I].Count - 1];
    USHORT Bytes = (USHORT)(wcslen(Value) * sizeof(WCHAR));
    UNICODE_STRING Name = {Bytes, Bytes, (PWSTR)Value};
    OBJECT_ATTRIBUTES Object = {sizeof Object, NULL, &Name, 0x40, NULL, NULL};
    IO_STATUS_BLOCK Io = {0};
    HANDLE Restricted = NULL;
    /* No FILE_OPEN_FOR_BACKUP_INTENT: check the deny ACE, not backup access. */
    NTSTATUS Status = OpenProbe(&Restricted, FILE_READ_ATTRIBUTES, &Object, &Io,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            0x1 /* FILE_DIRECTORY_FILE */);
    if (Status >= 0 && Restricted)
      CloseHandle(Restricted);
    printf("guard,acl-explicit-%s,handle,0,%d,0x%08lX,0,0\n",
           I == 10 ? "parent" : "child", Status == 0, (ULONG)Status);
  }

  HANDLE Token;
  TOKEN_PRIVILEGES Disabled = {0}, Previous = {0};
  DWORD Length = sizeof Previous;
  Disabled.PrivilegeCount = 1;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &Token))
    return 10;
  if (!LookupPrivilegeValueW(NULL, L"SeChangeNotifyPrivilege", &Disabled.Privileges[0].Luid) ||
      !AdjustTokenPrivileges(Token, FALSE, &Disabled, sizeof Previous, &Previous, &Length)) {
    CloseHandle(Token);
    return 10;
  }
  for (unsigned I = 10; I < ARRAYSIZE(Cases); ++I) {
    RESULT Expected = QueryChain(&Chain[I], Walk, Held);
    for (METHOD M = Walk; M < MethodCount; ++M) {
      RESULT R = QueryChain(&Chain[I], M, Held);
      if (R.Accept != Expected.Accept)
        Safe[M] = FALSE;
      printf("guard,no-traverse-%s,%s,0,%d,0x%08lX,0x%08lX,0\n",
             Cases[I].Name, Methods[M], R.Accept, R.Code, R.Attr);
    }
  }
  if (!AdjustTokenPrivileges(Token, FALSE, &Previous, 0, NULL, NULL)) {
    CloseHandle(Token);
    return 10;
  }
  CloseHandle(Token);

  for (unsigned I = 0; I < 3; ++I) {
    for (unsigned Round = 0; Round <= Samples; ++Round) {
      for (unsigned Slot = 0; Slot < MethodCount; ++Slot) {
        METHOD M = (METHOD)((Round + Slot) % MethodCount);
        if (!Safe[M])
          continue;
        LARGE_INTEGER Start, End;
        QueryPerformanceCounter(&Start);
        for (unsigned J = 0; J < Iterations; ++J)
          if (!QueryChain(&Chain[I], M, Held).Accept)
            return 8;
        QueryPerformanceCounter(&End);
        if (Round)
          printf("timing,%s,%s,%u,1,0x00000000,0,%.3f\n", Cases[I].Name, Methods[M], Round,
                 (End.QuadPart - Start.QuadPart) * 1000000.0 / Frequency / Iterations);
      }
    }
  }
  CloseHandle(Held);
  return 0;
}
