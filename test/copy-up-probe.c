/* Test helper: insert a barrier/fault into CopyFileRaw only in this binary. */
#include <windows.h>

static HANDLE Ready, Resume;
static LONG Writes;
static BOOL FailSecondWrite;

static BOOL WINAPI TestWriteFile(HANDLE File, LPCVOID Buffer, DWORD Length,
                                LPDWORD Written, LPOVERLAPPED Overlapped) {
  LONG Number = InterlockedIncrement(&Writes);
  if (FailSecondWrite && Number == 2) {
    SetLastError(ERROR_WRITE_FAULT);
    return FALSE;
  }
  if (!WriteFile(File, Buffer, Length, Written, Overlapped))
    return FALSE;
  if (Number == 1) {
    SetEvent(Ready);
    if (WaitForSingleObject(Resume, 15000) != WAIT_OBJECT_0) {
      SetLastError(ERROR_TIMEOUT);
      return FALSE;
    }
  }
  return TRUE;
}

#define wmain OverlayProductionMain
#define WriteFile TestWriteFile
#include "../ovlfs.c"
#undef WriteFile
#undef wmain

int wmain(int argc, wchar_t **argv) {
  if (argc != 7)
    return 2;
  g_LowerRoot = NormalizeRootDir(argv[1]);
  g_UpperRoot = NormalizeRootDir(argv[2]);
  if (!g_LowerRoot || !g_UpperRoot ||
      !QueryPersistentAcls(g_LowerRoot, &g_LowerHasAcls))
    return 3;
  Ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, argv[4]);
  Resume = OpenEventW(SYNCHRONIZE, FALSE, argv[5]);
  if (!Ready || !Resume)
    return 4;
  FailSecondWrite = wcscmp(argv[6], L"error") == 0;
  PWSTR Src = StrCat3(g_LowerRoot, L"\\", argv[3]);
  PWSTR Dst = StrCat3(g_UpperRoot, L"\\", argv[3]);
  if (!Src || !Dst)
    return 5;
  NTSTATUS Status = CopyFileRaw(Src, GetFileAttributesW(Src), Dst);
  free(Src);
  free(Dst);
  free(g_LowerRoot);
  free(g_UpperRoot);
  CloseHandle(Ready);
  CloseHandle(Resume);
  if (FailSecondWrite ? Status != W32Err(ERROR_WRITE_FAULT) : !NT_SUCCESS(Status)) {
    fprintf(stderr, "Unexpected copy-up status: 0x%08lX\n", (ULONG)Status);
    return 6;
  }
  return 0;
}
