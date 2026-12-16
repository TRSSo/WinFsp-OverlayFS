/* Time real writable opens (copy-up), not process startup, hashing or flush. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <wchar.h>

enum { MaxWorkers = 4 };
typedef struct {
  HANDLE Start, Ready;
  WCHAR Path[1024];
  LONGLONG Length;
  DWORD Error;
} COPY_JOB;

static DWORD WINAPI CopyWorker(LPVOID Context) {
  COPY_JOB *Job = Context;
  if (!SetEvent(Job->Ready)) {
    Job->Error = GetLastError();
    return 1;
  }
  if (WaitForSingleObject(Job->Start, 15000) != WAIT_OBJECT_0) {
    Job->Error = ERROR_TIMEOUT;
    return 1;
  }
  HANDLE File = CreateFileW(Job->Path, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE) {
    Job->Error = GetLastError();
    return 1;
  }
  LARGE_INTEGER Size, Offset;
  Offset.QuadPart = Job->Length - 1;
  BYTE Marker = 0xA5;
  DWORD Written = 0;
  if (!GetFileSizeEx(File, &Size))
    Job->Error = GetLastError();
  else if (Size.QuadPart != Job->Length)
    Job->Error = ERROR_INVALID_DATA;
  else if (!SetFilePointerEx(File, Offset, NULL, FILE_BEGIN) ||
           !WriteFile(File, &Marker, 1, &Written, NULL))
    Job->Error = GetLastError();
  else if (Written != 1)
    Job->Error = ERROR_WRITE_FAULT;
  if (!CloseHandle(File) && !Job->Error)
    Job->Error = GetLastError();
  return Job->Error != ERROR_SUCCESS;
}

static BOOL ReadMemory(HANDLE Process, PROCESS_MEMORY_COUNTERS_EX *Memory) {
  return K32GetProcessMemoryInfo(Process, (PROCESS_MEMORY_COUNTERS *)Memory, sizeof *Memory);
}

int wmain(int argc, WCHAR **argv) {
  if (argc != 4)
    return 2;
  WCHAR *End;
  DWORD Pid = wcstoul(argv[3], &End, 10);
  BOOL Parallel = !wcscmp(argv[2], L"parallel");
  if (!Pid || *End || (!Parallel && wcscmp(argv[2], L"serial")))
    return 2;
  HANDLE Server = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, Pid);
  HANDLE Start = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!Server || !Start)
    return 3;
  COPY_JOB Jobs[MaxWorkers] = {0};
  HANDLE Threads[MaxWorkers], Ready[MaxWorkers];
  DWORD Count = Parallel ? MaxWorkers : 1;
  for (DWORD i = 0; i < Count; ++i) {
    DWORD Index = Parallel ? i + 1 : 0;
    Jobs[i].Start = Start;
    Jobs[i].Length = (Parallel ? 32LL : 64LL) * 1024 * 1024;
    if (swprintf_s(Jobs[i].Path, ARRAYSIZE(Jobs[i].Path), L"%ls\\large-%u.bin", argv[1], Index) < 0)
      return 3;
    Ready[i] = Jobs[i].Ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    Threads[i] = Ready[i] ? CreateThread(NULL, 0, CopyWorker, &Jobs[i], 0, NULL) : NULL;
    if (!Threads[i])
      return 3;
  }
  PROCESS_MEMORY_COUNTERS_EX Idle, Peak;
  LARGE_INTEGER Frequency, t0, t1;
  if (WaitForMultipleObjects(Count, Ready, TRUE, 15000) != WAIT_OBJECT_0 ||
      !ReadMemory(Server, &Idle) || !QueryPerformanceFrequency(&Frequency) ||
      !QueryPerformanceCounter(&t0) || !SetEvent(Start) ||
      WaitForMultipleObjects(Count, Threads, TRUE, 90000) != WAIT_OBJECT_0 ||
      !QueryPerformanceCounter(&t1) || !ReadMemory(Server, &Peak)) {
    fwprintf(stderr, L"Could not complete or measure the copy-up batch: %lu\n", GetLastError());
    return 4;
  }
  for (DWORD i = 0; i < Count; ++i) {
    if (Jobs[i].Error) {
      fwprintf(stderr, L"Copy-up failed for %ls: %lu\n", Jobs[i].Path, Jobs[i].Error);
      return 5;
    }
    CloseHandle(Ready[i]);
    CloseHandle(Threads[i]);
  }
  CloseHandle(Start);
  CloseHandle(Server);
  puts("microseconds,idle_commit,peak_commit,idle_working_set,peak_working_set");
  printf("%lld,%llu,%llu,%llu,%llu\n",
         (t1.QuadPart - t0.QuadPart) * 1000000 / Frequency.QuadPart,
         (unsigned long long)Idle.PrivateUsage, (unsigned long long)Peak.PeakPagefileUsage,
         (unsigned long long)Idle.WorkingSetSize, (unsigned long long)Peak.PeakWorkingSetSize);
  return 0;
}
