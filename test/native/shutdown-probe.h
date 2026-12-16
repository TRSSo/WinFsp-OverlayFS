/* A console signal targets only the OverlayFS group. A no-console child
   is stopped by its owning launcher instead. */
static int TestMountChild(PCWSTR Exe, PCWSTR Upper, PCWSTR Lower, PCWSTR Mount,
                          CHAR Expected, CHAR Next, DWORD CreationFlags) {
  BOOL HasConsole = CreationFlags == CREATE_NEW_PROCESS_GROUP;
  WCHAR Marker[MAX_PATH * 2], Command[MAX_PATH * 8];
  if (swprintf_s(Marker, ARRAYSIZE(Marker), L"%ls\\shutdown-seed.txt", Mount) < 0 ||
      swprintf_s(Command, ARRAYSIZE(Command), L"\"%ls\" -u \"%ls\" -l \"%ls\" -m \"%ls\"",
                 Exe, Upper, Lower, Mount) < 0)
    return 1;

  SECURITY_ATTRIBUTES Inherit = {sizeof Inherit, NULL, TRUE};
  HANDLE ReadPipe = NULL, WritePipe = NULL;
  if (!CreatePipe(&ReadPipe, &WritePipe, &Inherit, 0))
    return 1;
  SetHandleInformation(ReadPipe, HANDLE_FLAG_INHERIT, 0);
  HANDLE Input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &Inherit, OPEN_EXISTING, 0, NULL);
  PROCESS_INFORMATION Child = {0};
  STARTUPINFOW Startup = {0};
  Startup.cb = sizeof Startup;
  Startup.dwFlags = STARTF_USESTDHANDLES;
  Startup.hStdInput = Input;
  Startup.hStdOutput = Startup.hStdError = WritePipe;
  char Log[4096] = {0};
  DWORD Used = 0, Code = 1, ThisProcess;
  const char *Phase = "create console";
  BOOL PrivateConsole = FALSE;
  BOOL Passed = FALSE;
  if (HasConsole && !GetConsoleProcessList(&ThisProcess, 1)) {
    if (!AllocConsole())
      goto Exit;
    PrivateConsole = TRUE;
  }
  Phase = "start mount process";
  if (Input == INVALID_HANDLE_VALUE ||
      !CreateProcessW(Exe, Command, NULL, NULL, TRUE, CreationFlags,
                      NULL, NULL, &Startup, &Child))
    goto Exit;
  CloseHandle(WritePipe);
  WritePipe = NULL;

  Phase = "mount ready";
  ULONGLONG Deadline = GetTickCount64() + 12000;
  BOOL Ready = FALSE;
  while (GetTickCount64() < Deadline &&
         WaitForSingleObject(Child.hProcess, 0) == WAIT_TIMEOUT) {
    DWORD Available, Count;
    if (Used < sizeof Log - 1 &&
        PeekNamedPipe(ReadPipe, NULL, 0, NULL, &Available, NULL) && Available) {
      if (Available > sizeof Log - 1 - Used)
        Available = (DWORD)sizeof Log - 1 - Used;
      if (ReadFile(ReadPipe, Log + Used, Available, &Count, NULL))
        Used += Count;
    }
    if (strstr(Log, "OverlayFS ") && GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES) {
      Ready = TRUE;
      break;
    }
    Sleep(40);
  }
  if (!Ready)
    goto Exit;

  Phase = "mounted write and prior cycle content";
  HANDLE File = CreateFileW(Marker, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE)
    goto Exit;
  CHAR Before;
  DWORD Count;
  BOOL Written = ReadFile(File, &Before, 1, &Count, NULL) && Count == 1 &&
                 Before == Expected && SetFilePointer(File, 0, NULL, FILE_BEGIN) == 0 &&
                 WriteFile(File, &Next, 1, &Count, NULL) && Count == 1;
  CloseHandle(File);
  if (!Written)
    goto Exit;

  if (HasConsole) {
    Phase = "CTRL_BREAK and clean exit";
    if (!GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, Child.dwProcessId) ||
        WaitForSingleObject(Child.hProcess, 12000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(Child.hProcess, &Code) || Code != 0)
      goto Exit;
  } else {
    Phase = "launcher stops no-console child";
    if (!TerminateProcess(Child.hProcess, 42) ||
        WaitForSingleObject(Child.hProcess, 12000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(Child.hProcess, &Code) || Code != 42)
      goto Exit;
  }

  Phase = "mount removed";
  Deadline = GetTickCount64() + 5000;
  do {
    if (GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES) {
      Passed = TRUE;
      break;
    }
    Sleep(40);
  } while (GetTickCount64() < Deadline);

Exit:
  if (!Passed)
    fprintf(stderr, "Mount child at %ls: %s, child=%lu, Win32=%lu, output=%s\n",
            Mount, Phase, Code, GetLastError(), Log);
  if (Child.hProcess) {
    if (WaitForSingleObject(Child.hProcess, 0) == WAIT_TIMEOUT) {
      TerminateProcess(Child.hProcess, 1);
      WaitForSingleObject(Child.hProcess, 5000);
    }
    CloseHandle(Child.hThread);
    CloseHandle(Child.hProcess);
  }
  if (PrivateConsole)
    FreeConsole();
  if (Input != INVALID_HANDLE_VALUE)
    CloseHandle(Input);
  if (WritePipe)
    CloseHandle(WritePipe);
  CloseHandle(ReadPipe);
  return Passed ? 0 : 1;
}

static DWORD WINAPI InvokeCloseHandler(LPVOID Unused) {
  (void)Unused;
  return CtrlHandler(CTRL_CLOSE_EVENT);
}

/* Exercise the real handler without closing the runner's console. */
static int TestCloseHandlerWait(void) {
  BOOL Passed = FALSE;
  HANDLE Thread = NULL;
  g_StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  g_StopCompleteEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (g_StopEvent && g_StopCompleteEvent) {
    Thread = CreateThread(NULL, 0, InvokeCloseHandler, NULL, 0, NULL);
    if (Thread && WaitForSingleObject(g_StopEvent, 1000) == WAIT_OBJECT_0 &&
        WaitForSingleObject(Thread, 100) == WAIT_TIMEOUT) {
      SetEvent(g_StopCompleteEvent);
      DWORD Result;
      Passed = WaitForSingleObject(Thread, 1000) == WAIT_OBJECT_0 &&
               GetExitCodeThread(Thread, &Result) && Result == TRUE;
    }
  }
  if (Thread) {
    SetEvent(g_StopCompleteEvent);
    WaitForSingleObject(Thread, INFINITE);
    CloseHandle(Thread);
  }
  if (g_StopCompleteEvent)
    CloseHandle(g_StopCompleteEvent);
  if (g_StopEvent)
    CloseHandle(g_StopEvent);
  return Passed ? 0 : 1;
}
