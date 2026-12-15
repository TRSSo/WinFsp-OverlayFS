#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

#define FILE_COUNT 2048

int wmain(int argc, WCHAR **argv) {
  BOOL Batch = argc == 2 && wcscmp(argv[1], L"batch") == 0;
  if (!Batch && !(argc == 2 && wcscmp(argv[1], L"startup") == 0))
    return 2;
  LARGE_INTEGER Frequency, Start, End;
  if (!QueryPerformanceFrequency(&Frequency) || !QueryPerformanceCounter(&Start))
    return 3;
  unsigned Count = Batch ? FILE_COUNT : 32;
  for (unsigned i = 0; i < Count; ++i) {
    unsigned Index = Batch ? i : i * (FILE_COUNT / Count);
    WCHAR Path[32];
    swprintf_s(Path, ARRAYSIZE(Path), L"files\\d%02u\\f%04u.txt", Index / 64, Index);
    HANDLE File = CreateFileW(Path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE) {
      fwprintf(stderr, L"Cannot open %ls: %lu\n", Path, GetLastError());
      return 4;
    }
    BYTE Buffer[64];
    DWORD Read = 0;
    BOOL Ok = ReadFile(File, Buffer, sizeof Buffer, &Read, NULL) &&
              Read == sizeof Buffer && Buffer[0] == (BYTE)Index &&
              Buffer[63] == (BYTE)(Index / 64);
    CloseHandle(File);
    if (!Ok) {
      fwprintf(stderr, L"Invalid contents in %ls\n", Path);
      return 5;
    }
  }
  if (!QueryPerformanceCounter(&End))
    return 6;
  if (Batch)
    printf("%lld\n", (End.QuadPart - Start.QuadPart) * 1000000 / Frequency.QuadPart);
  return 0;
}
