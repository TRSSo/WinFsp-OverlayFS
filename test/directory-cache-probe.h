/* Keep the directory node alive while a separately opened child changes. */
static int TestWarmDirectoryEa(PCWSTR Root, PCWSTR Backing, DWORD Timeout, BOOL ReleaseParent) {
  static const WCHAR Name[] = L"changed.bin";
  PWSTR Path = StrCat3(Root, L"\\", Name);
  PWSTR NativePath = StrCat3(Backing, L"\\", Name);
  HANDLE Parent = INVALID_HANDLE_VALUE;
  DWORD Before[2] = {0}, First[2] = {0}, Latest[2] = {0};
  DWORD Expected = 0;
  int Step = 1;
  if (!Path || !NativePath || !CreateDirectoryW(Root, NULL))
    goto Done;
  HANDLE File = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    goto Done;
  CloseHandle(File);
  Parent = OpenDirectoryCacheTest(Root);
  if (Parent == INVALID_HANDLE_VALUE || !ReadDirectoryEaPair(Root, Name, Before) ||
      Before[0] || Before[1])
    goto Done;

  Step = 2;
  if (!SetDirectoryProbeEa(Path) || !ReadEaSizeFromHandle(NativePath, &Expected) ||
      !Expected || !ReadDirectoryEaPair(Root, Name, First))
    goto Done;

  Step = 3;
  if (ReleaseParent) {
    /* MemFS uses its default infinite cache timeout. A mounted parent
       can pin the backing directory too. Measure warm, then release it. */
    CloseHandle(Parent);
    Parent = INVALID_HANDLE_VALUE;
  }
  memcpy(Latest, First, sizeof Latest);
  ULONGLONG Start = GetTickCount64();
  while (Latest[0] != Expected || Latest[1] != Expected) {
    if ((Latest[0] && Latest[0] != Expected) || (Latest[1] && Latest[1] != Expected) ||
        GetTickCount64() - Start > (ULONGLONG)Timeout + 5000)
      goto Done;
    Sleep(100);
    if (!ReadDirectoryEaPair(Root, Name, Latest))
      goto Done;
  }
  printf("Warm directory EA: initial bulk/exact=%lu/%lu eventual=%lu/%lu expected=%lu elapsed=%llums\n",
         First[0], First[1], Latest[0], Latest[1], Expected,
         (unsigned long long)(GetTickCount64() - Start));
  Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Warm directory EA %ls: step=%d Win32=%lu before=%lu/%lu last=%lu/%lu expected=%lu\n",
            Root, Step, GetLastError(), Before[0], Before[1], Latest[0], Latest[1], Expected);
  if (Parent != INVALID_HANDLE_VALUE)
    CloseHandle(Parent);
  free(NativePath);
  free(Path);
  return Step ? 1 : 0;
}
