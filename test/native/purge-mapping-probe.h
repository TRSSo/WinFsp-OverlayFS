/* Compare live mappings after POSIX unlink and same-name replacement.
   The second page is not touched through the view until after unlink. */
static int TestPurgeMappedUnlink(PCWSTR Path, PCWSTR Label, BOOL Writable) {
  BYTE Seed[8192] = {0};
  Seed[0] = 'A';
  Seed[4096] = 'B';
  HANDLE File = INVALID_HANDLE_VALUE, Section = NULL, New = INVALID_HANDLE_VALUE;
  volatile BYTE *View = NULL;
  DWORD Count, Disposition = 3; /* DELETE | POSIX_SEMANTICS */
  DWORD Result = 1;
  File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE | DELETE, OVL_SHARE,
                     NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE ||
      !WriteFile(File, Seed, sizeof Seed, &Count, NULL) || Count != sizeof Seed ||
      !FlushFileBuffers(File))
    goto Done;
  Section = CreateFileMappingW(File, NULL, Writable ? PAGE_READWRITE : PAGE_READONLY, 0, 0, NULL);
  if (!Section)
    goto Done;
  View = MapViewOfFile(Section, Writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, sizeof Seed);
  if (!View || View[0] != 'A')
    goto Done;
  if (Writable)
    View[0] = 'D';

  if (!SetFileInformationByHandle(File, FileDispositionInfoEx, &Disposition, sizeof Disposition)) {
    DWORD Error = GetLastError();
    if (Error != ERROR_ACCESS_DENIED && Error != ERROR_SHARING_VIOLATION &&
        Error != ERROR_USER_MAPPED_FILE)
      goto Done;
    printf("Mapped unlink control %ls %s: delete rejected (Win32 %lu)\n",
           Label, Writable ? "dirty" : "clean", Error);
    /* Retry the same disposition after dropping the section. This also
       proves whether the probe reaches SetDelete in the unmapped control. */
    UnmapViewOfFile((LPCVOID)View);
    View = NULL;
    CloseHandle(Section);
    Section = NULL;
    if (!SetFileInformationByHandle(File, FileDispositionInfoEx, &Disposition, sizeof Disposition))
      goto Done;
    printf("Mapped unlink control %ls %s: delete succeeds after unmap\n",
           Label, Writable ? "dirty" : "clean");
    Result = 0;
    goto Done;
  }
  CloseHandle(File);
  File = INVALID_HANDLE_VALUE;

  BYTE First = 0, Second = 0, Replacement = 'N', Actual;
  DWORD Fault = 0, FlushError = 0;
  New = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                    NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (New == INVALID_HANDLE_VALUE ||
      !WriteFile(New, &Replacement, 1, &Count, NULL) || Count != 1)
    goto Done;

  __try {
    First = View[0];
    Second = View[4096];
    if (Writable) {
      View[1] = 'E';
      if (!FlushViewOfFile((LPCVOID)View, 2))
        FlushError = GetLastError();
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    Fault = GetExceptionCode();
  }

  printf("Mapped unlink control %ls %s: name reused, first=%u second=%u fault=%08lX flush=%lu\n",
         Label, Writable ? "dirty" : "clean", First, Second, Fault, FlushError);
  if (SetFilePointer(New, 0, NULL, FILE_BEGIN) != 0 ||
      !ReadFile(New, &Actual, 1, &Count, NULL) || Count != 1 || Actual != Replacement)
    goto Done;
  Result = 0;

Done:
  if (Result)
    fprintf(stderr, "Mapped unlink control %ls %ls failed: Win32 %lu\n", Label, Path, GetLastError());
  if (New != INVALID_HANDLE_VALUE)
    CloseHandle(New);
  if (View)
    UnmapViewOfFile((LPCVOID)View);
  if (Section)
    CloseHandle(Section);
  if (File != INVALID_HANDLE_VALUE)
    CloseHandle(File);
  return Result;
}

/* Copy-up while the read-only mapping is still live, rather than just
   warming a page and releasing the mapping before the write. */
static int TestPurgeHeldMapping(PCWSTR Path, PCWSTR Lower, PCWSTR Backing, PCWSTR Label,
                                BOOL RequireNewViews) {
  HANDLE File = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return 1;
  HANDLE Section = CreateFileMappingW(File, NULL, PAGE_READONLY, 0, 0, NULL);
  SIZE_T Index;
  volatile BYTE *View = Section ? LargeSparseMapView(Section, FILE_MAP_READ, LARGE_SPARSE_HIGH, &Index) : NULL;
  BOOL Ready = View && View[Index] == 'H';
  CloseHandle(File);

  BYTE Held = 0, New = 0, Released = 0;
  DWORD Fault = 0;
  BOOL Ok = Ready && WriteLargeMappedControl(Path) &&
            CheckDwarfsLargeView(Path, 'W', &New) &&
            CheckDwarfsLargeView(Backing, 'W', NULL) &&
            (!Lower || CheckDwarfsLargeView(Lower, 'H', NULL));
  if (Ok) {
    __try {
      Held = View[Index];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      Fault = GetExceptionCode();
    }
  }
  if (View)
    UnmapViewOfFile((LPCVOID)View);
  if (Section)
    CloseHandle(Section);

  Ok = Ok && CheckDwarfsLargeView(Path, 'W', &Released);
  printf("Held mapping control %ls: existing=%u new=%u after release=%u fault=%08lX\n",
         Label, Held, New, Released, Fault);
  if (RequireNewViews)
    return Ok && !Fault && Held == 'W' && New == 'W' && Released == 'W' ? 0 : 1;
  return Ok && (New == 'H' || New == 'W') && (Released == 'H' || Released == 'W') &&
         (Fault || Held == 'H' || Held == 'W') ? 0 : 1;
}

/* Use the mounted file's write-open to prime copy-up. No direct upper
   preparation, no modification, and no mapping until the open is closed. */
static int TestPrimeCopyUpBeforeMapping(PCWSTR Path, PCWSTR Lower, PCWSTR Backing, PCWSTR Label) {
  if (GetFileAttributesW(Backing) != INVALID_FILE_ATTRIBUTES || !MissingPath(GetLastError()))
    return 1;
  HANDLE Prime = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL,
                             OPEN_EXISTING, 0, NULL);
  if (Prime == INVALID_HANDLE_VALUE)
    return 2;
  CloseHandle(Prime);
  if (!CheckDwarfsLargeView(Backing, 'H', NULL) || !CheckDwarfsLargeView(Lower, 'H', NULL))
    return 3;
  return TestPurgeHeldMapping(Path, Lower, Backing, Label, TRUE) == 0 ? 0 : 4;
}
