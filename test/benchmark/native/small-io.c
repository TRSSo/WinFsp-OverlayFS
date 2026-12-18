/* Real WinFsp-mounted traffic. Explicit NT rights avoid Win32 adding
   SYNCHRONIZE to both comparison handles. One outstanding 4 KiB I/O. */
#include <windows.h>
#include <winfsp/winfsp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { Block = 4096, Pages = 1024, Count = 768 };
typedef NTSTATUS (NTAPI *OPEN_FN)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);

static int CompareTicks(const void *A, const void *B) {
  LONGLONG a = *(const LONGLONG *)A, b = *(const LONGLONG *)B;
  return (a > b) - (a < b);
}

int wmain(int argc, WCHAR **argv) {
  if (argc != 4)
    return 2;
  BOOL Write = !wcscmp(argv[2], L"write"), Async = !wcscmp(argv[3], L"async");
  WCHAR Path[1024];
  int Len = swprintf_s(Path, ARRAYSIZE(Path), L"\\??\\%ls", argv[1]);
  OPEN_FN Open = (OPEN_FN)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
  if (Len < 0 || !Open)
    return 3;
  USHORT NameBytes = (USHORT)(Len * sizeof(WCHAR));
  UNICODE_STRING Name = {NameBytes, NameBytes, Path};
  OBJECT_ATTRIBUTES Object;
  InitializeObjectAttributes(&Object, &Name, OBJ_CASE_INSENSITIVE, NULL, NULL);
  IO_STATUS_BLOCK Io = {0};
  ACCESS_MASK Access = (Write ? FILE_WRITE_DATA : FILE_READ_DATA) |
      FILE_READ_ATTRIBUTES | (Async ? 0 : SYNCHRONIZE);
  ULONG Options = FILE_NON_DIRECTORY_FILE | FILE_NO_INTERMEDIATE_BUFFERING |
      (Async ? 0 : FILE_SYNCHRONOUS_IO_NONALERT);
  HANDLE H;
  NTSTATUS R = Open(&H, Access, &Object, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, Options, NULL, 0);
  if (R < 0) {
    fprintf(stderr, "small I/O native open: 0x%08lX\n", (ULONG)R);
    return 4;
  }
  HANDLE Event = Async ? CreateEventW(NULL, TRUE, FALSE, NULL) : NULL;
  BYTE *Buffer = VirtualAlloc(NULL, Block, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  LARGE_INTEGER Frequency;
  int Result = 0;
  if (!Buffer || (Async && !Event) || !QueryPerformanceFrequency(&Frequency)) {
    Result = 5;
    goto done;
  }
  if (Write)
    memset(Buffer, 0xA7, Block);
  LONGLONG Elapsed[Count];
  for (unsigned I = 0; I < Count; ++I) {
    OVERLAPPED Ov = {0};
    Ov.hEvent = Event;
    Ov.Offset = ((257 * I + 19) % Pages) * Block;
    DWORD Bytes = 0;
    LARGE_INTEGER A, B;
    QueryPerformanceCounter(&A);
    BOOL Ok = Write ? WriteFile(H, Buffer, Block, &Bytes, &Ov) :
                     ReadFile(H, Buffer, Block, &Bytes, &Ov);
    if (!Ok && GetLastError() == ERROR_IO_PENDING)
      Ok = GetOverlappedResult(H, &Ov, &Bytes, TRUE);
    QueryPerformanceCounter(&B);
    if (!Ok || Bytes != Block) {
      fprintf(stderr, "small I/O request %u: error=%lu bytes=%lu\n",
              I, Ok ? 0 : GetLastError(), Bytes);
      Result = 6;
      goto done;
    }
    if (!Write)
      for (unsigned J = 0; J < Block; ++J)
        if (Buffer[J]) {
          Result = 7;
          goto done;
        }
    Elapsed[I] = B.QuadPart - A.QuadPart;
  }
  qsort(Elapsed, Count, sizeof Elapsed[0], CompareTicks);
  printf("operations,p50_us,p95_us\n%d,%.3f,%.3f\n", Count,
         1000000.0 * (Elapsed[Count / 2 - 1] + Elapsed[Count / 2]) / 2 / Frequency.QuadPart,
         1000000.0 * Elapsed[(95 * Count + 99) / 100 - 1] / Frequency.QuadPart);
done:
  if (Buffer) VirtualFree(Buffer, 0, MEM_RELEASE);
  if (Event) CloseHandle(Event);
  CloseHandle(H);
  return Result;
}
