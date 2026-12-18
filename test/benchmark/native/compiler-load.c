#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <string.h>

enum { MaxWorkers = 16, Files = 256, EnumRounds = 8, ReadRounds = 1 };
static const BYTE Payload[64] = {0x5a, 0xb7, 0x3f};
typedef struct {
  const WCHAR *Root;
  HANDLE Start;
  unsigned Lane, Lanes;
  BOOL Enum;
} WORKER;
static WORKER Workers[MaxWorkers];
static LONGLONG Sorted[MaxWorkers * Files * ReadRounds];

static BOOL Path(WCHAR *Buffer, const WCHAR *Root, unsigned Group, unsigned File) {
  return (File == Files ?
          swprintf_s(Buffer, 1024, L"%ls\\d%02u", Root, Group) :
          swprintf_s(Buffer, 1024, L"%ls\\d%02u\\f%03u.bin", Root, Group, File)) > 0;
}

static int Seed(const WCHAR *Root) {
  WCHAR Buffer[1024];
  for (unsigned Group = 0; Group < MaxWorkers; ++Group) {
    if (!Path(Buffer, Root, Group, Files) || !CreateDirectoryW(Buffer, NULL))
      return 2;
    for (unsigned I = 0; I < Files; ++I) {
      if (!Path(Buffer, Root, Group, I))
        return 3;
      HANDLE H = CreateFileW(Buffer, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL, NULL);
      if (H == INVALID_HANDLE_VALUE)
        return 4;
      DWORD Done;
      BOOL Ok = WriteFile(H, Payload, sizeof Payload, &Done, NULL) && Done == sizeof Payload;
      CloseHandle(H);
      if (!Ok)
        return 5;
    }
  }
  return 0;
}

static BOOL Scan(const WCHAR *Root, unsigned Group) {
  WCHAR Buffer[1024];
  if (swprintf_s(Buffer, ARRAYSIZE(Buffer), L"%ls\\d%02u\\*.bin", Root, Group) < 0)
    return FALSE;
  WIN32_FIND_DATAW D;
  HANDLE H = FindFirstFileExW(Buffer, FindExInfoBasic, &D, FindExSearchNameMatch, NULL, 0);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Seen[Files] = {0};
  unsigned Count = 0;
  BOOL Valid = TRUE;
  do {
    const WCHAR *N = D.cFileName;
    unsigned A = N[1] - L'0', B = N[2] - L'0', C = N[3] - L'0';
    unsigned I = 100 * A + 10 * B + C;
    if (N[0] != L'f' || A > 9 || B > 9 || C > 9 || I >= Files ||
        wcscmp(N + 4, L".bin") || Seen[I] ||
        D.nFileSizeHigh || D.nFileSizeLow != sizeof Payload) {
      Valid = FALSE;
      break;
    }
    Seen[I] = 1;
    ++Count;
  } while (FindNextFileW(H, &D));
  DWORD E = Valid ? GetLastError() : ERROR_INVALID_DATA;
  FindClose(H);
  return Valid && E == ERROR_NO_MORE_FILES && Count == Files;
}

static BOOL Read(const WCHAR *Root, unsigned Group, unsigned File) {
  WCHAR Buffer[1024];
  if (!Path(Buffer, Root, Group, File))
    return FALSE;
  HANDLE H = CreateFileW(Buffer, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Data[sizeof Payload];
  DWORD Done;
  BOOL Ok = ReadFile(H, Data, sizeof Data, &Done, NULL) && Done == sizeof Data &&
      !memcmp(Data, Payload, sizeof Data);
  CloseHandle(H);
  return Ok;
}

static DWORD WINAPI Worker(void *Arg) {
  WORKER *W = Arg;
  if (WaitForSingleObject(W->Start, INFINITE) != WAIT_OBJECT_0)
    return 10;
  unsigned Count = W->Enum ? EnumRounds * MaxWorkers : ReadRounds * MaxWorkers * Files;
  for (unsigned I = W->Lane; I < Count; I += W->Lanes) {
    LARGE_INTEGER A, B;
    unsigned Group = I % MaxWorkers;
    QueryPerformanceCounter(&A);
    BOOL Ok = W->Enum ? Scan(W->Root, Group) : Read(W->Root, Group, (I / MaxWorkers) % Files);
    QueryPerformanceCounter(&B);
    if (!Ok) {
      fprintf(stderr, "bad sample: lane=%u group=%u index=%u enum=%d\n", W->Lane, Group, I, W->Enum);
      return 11;
    }
    /* Main allocates all sample storage before timing. */
    Sorted[I] = B.QuadPart - A.QuadPart;
  }
  return 0;
}

static int Cmp(const void *A, const void *B) {
  LONGLONG X = *(const LONGLONG *)A, Y = *(const LONGLONG *)B;
  return (X > Y) - (X < Y);
}

int wmain(int argc, WCHAR **argv) {
  if (argc == 3 && !wcscmp(argv[1], L"seed"))
    return Seed(argv[2]);
  if (argc != 4)
    return 12;
  BOOL Enum = !wcscmp(argv[1], L"enum");
  if (!Enum && wcscmp(argv[1], L"read"))
    return 13;
  unsigned Threads = (unsigned)wcstoul(argv[3], NULL, 10);
  if (!Threads || Threads > MaxWorkers)
    return 14;
  HANDLE Start = CreateEventW(NULL, TRUE, FALSE, NULL), Handles[MaxWorkers];
  if (!Start)
    return 15;
  for (unsigned I = 0; I < Threads; ++I) {
    Workers[I].Root = argv[2];
    Workers[I].Start = Start;
    Workers[I].Lane = I;
    Workers[I].Lanes = Threads;
    Workers[I].Enum = Enum;
    Handles[I] = CreateThread(NULL, 0, Worker, &Workers[I], 0, NULL);
    if (!Handles[I])
      return 16;
  }
  LARGE_INTEGER Frequency, A, B;
  QueryPerformanceFrequency(&Frequency);
  QueryPerformanceCounter(&A);
  if (!SetEvent(Start) ||
      WaitForMultipleObjects(Threads, Handles, TRUE, INFINITE) != WAIT_OBJECT_0)
    return 17;
  QueryPerformanceCounter(&B);
  for (unsigned I = 0; I < Threads; ++I) {
    DWORD Exit = 1;
    if (!GetExitCodeThread(Handles[I], &Exit) || Exit)
      return 18;
    CloseHandle(Handles[I]);
  }
  CloseHandle(Start);
  unsigned Count = Enum ? EnumRounds * MaxWorkers : ReadRounds * MaxWorkers * Files;
  qsort(Sorted, Count, sizeof Sorted[0], Cmp);
  printf("operations,elapsed_ms,p95_us\n%u,%.3f,%.3f\n", Count,
         1000.0 * (B.QuadPart - A.QuadPart) / Frequency.QuadPart,
         1000000.0 * Sorted[(95 * Count + 99) / 100 - 1] / Frequency.QuadPart);
  return 0;
}
