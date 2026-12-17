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

enum { PrefixLimit = 8, Samples = 5, Iterations = 256 };
typedef enum { Walk, FreshRoot, Absolute, HeldRoot, MethodCount } METHOD;
static const char *Methods[] = {"per-ancestor", "fresh-root", "absolute", "held-root-diagnostic"};
static QUERY_ATTRS QueryAttributes;
static LONGLONG Frequency;
static WCHAR RootPath[1024];

typedef struct {
  WCHAR Partial[PrefixLimit][1024];
  WCHAR Native[1024];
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
        swprintf_s(Chain->Partial[Chain->Count++], 1024, L"\\\\?\\%ls\\%.*ls", Root, Count, Relative) < 0)
      return FALSE;
    if (!End)
      break;
    ++End;
  }
  return swprintf_s(Chain->Native, ARRAYSIZE(Chain->Native), L"\\??\\%ls\\%ls", Root, Relative) >= 0;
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

static RESULT QueryChain(const CHAIN *Chain, METHOD Method, HANDLE Held) {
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
  PCWSTR Value = Method == Absolute ? Chain->Native : Chain->Relative;
  USHORT Length = (USHORT)(wcslen(Value) * sizeof(WCHAR));
  UNICODE_STRING Name = { Length, Length, (PWSTR)Value };
  OBJECT_ATTRIBUTES Object = {sizeof Object, Root, &Name, 0x40 | 0x1000, NULL, NULL};
  ATTRS Info = {0};
  NTSTATUS Status = QueryAttributes(&Object, &Info);
  if (Method == FreshRoot)
    CloseHandle(Root);
  return (RESULT){Status == 0 && OrdinaryDirectory(Info.Attributes), (ULONG)Status,
                  Status == 0 ? Info.Attributes : INVALID_FILE_ATTRIBUTES};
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

  const struct { const char *Name; PCWSTR Path; BOOL Ordinary; } Cases[] = {
    {"ordinary-1", L"a", TRUE}, {"ordinary-3", L"a\\b\\c", TRUE},
    {"ordinary-5", L"a\\b\\c\\d\\e", TRUE},
    {"missing", L"a\\missing\\child", FALSE}, {"file-in-path", L"a\\file\\child", FALSE},
    {"junction-final", L"junction", FALSE}, {"junction-middle", L"junction\\child", FALSE},
    {"symlink-final", L"link", FALSE}, {"symlink-middle", L"link\\child", FALSE},
    {"dangling", L"dangling\\child", FALSE}
  };
  CHAIN Chain[ARRAYSIZE(Cases)];
  BOOL Safe[MethodCount] = {TRUE, TRUE, TRUE, TRUE};
  puts("kind,scenario,method,round,accepted,status,attributes,mean_us");
  for (unsigned I = 0; I < ARRAYSIZE(Cases); ++I) {
    if (!BuildChain(argv[1], Cases[I].Path, &Chain[I]))
      return 5;
    RESULT Expected = QueryChain(&Chain[I], Walk, Held);
    if (Expected.Accept != Cases[I].Ordinary)
      return 6;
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
