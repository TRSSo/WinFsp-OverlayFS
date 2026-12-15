/* Drive-root operations omitted by winfsp-tests in --external mode. */
static int TestOverlayVolume(PCWSTR Mount, PCWSTR Upper) {
  WCHAR Original[64], Label[64], FsName[32], AfterFsName[32];
  DWORD Serial, AfterSerial, Bytes;
  HANDLE Root = INVALID_HANDLE_VALUE, File = INVALID_HANDLE_VALUE, Volume = INVALID_HANDLE_VALUE;
  PWSTR Path = NULL;
  BOOL RestoreLabel = FALSE;
  int Step = 1;
  static const WCHAR FullLabel[] = L"12345678901234567890123456789012";
  static const CHAR Data[] = "overlay volume flush";

  /* Never set a label or flush a volume unless it is this test mount. */
  if (wcscmp(Mount, L"O:\\") ||
      !GetVolumeInformationW(Mount, Original, ARRAYSIZE(Original), &Serial,
                              NULL, NULL, FsName, ARRAYSIZE(FsName)) ||
      (_wcsicmp(FsName, L"WinFsp-OverlayFS") && _wcsicmp(FsName, L"OverlayFS")))
    goto End;
  Root = CreateFileW(Mount, 0, OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Root == INVALID_HANDLE_VALUE ||
      !DeviceIoControl(Root, FSP_FSCTL_QUERY_WINFSP, NULL, 0, NULL, 0, &Bytes, NULL))
    goto End;
  CloseHandle(Root);
  Root = INVALID_HANDLE_VALUE;

  Step = 2;
  if (!SetVolumeLabelW(Mount, FullLabel))
    goto End;
  RestoreLabel = TRUE;
  if (!GetVolumeInformationW(Mount, Label, ARRAYSIZE(Label), &AfterSerial,
                              NULL, NULL, AfterFsName, ARRAYSIZE(AfterFsName)))
    goto End;
  if (wcscmp(Label, FullLabel) || wcscmp(FsName, AfterFsName) || Serial != AfterSerial) {
    fprintf(stderr, "Volume label round-trip mismatch: got %ls\n", Label);
    goto End;
  }
  if (!SetVolumeLabelW(Mount, Original) ||
      !GetVolumeInformationW(Mount, Label, ARRAYSIZE(Label), NULL, NULL, NULL, NULL, 0) ||
      wcscmp(Label, Original))
    goto End;
  RestoreLabel = FALSE;

  Step = 3;
  Path = StrCat2(Mount, L"\\volume-flush-probe");
  File = Path ? CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
  Volume = CreateFileW(L"\\\\.\\O:", GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL,
                       OPEN_EXISTING, 0, NULL);
  if (File == INVALID_HANDLE_VALUE || Volume == INVALID_HANDLE_VALUE ||
      !WriteFile(File, Data, sizeof Data - 1, &Bytes, NULL) || Bytes != sizeof Data - 1 ||
      !FlushFileBuffers(Volume))
    goto End;
  CloseHandle(Volume);
  Volume = INVALID_HANDLE_VALUE;
  Step = 4;
  PWSTR BackingPath = StrCat2(Upper, L"\\volume-flush-probe");
  HANDLE Backing = BackingPath ? CreateFileW(BackingPath, GENERIC_READ, OVL_SHARE, NULL,
                                            OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
  free(BackingPath);
  if (Backing == INVALID_HANDLE_VALUE)
    goto End;
  CHAR Buffer[sizeof Data] = {0};
  BOOL Match = ReadFile(Backing, Buffer, sizeof Buffer, &Bytes, NULL) &&
      Bytes == sizeof Data - 1 && !memcmp(Buffer, Data, Bytes);
  CloseHandle(Backing);
  if (!Match)
    goto End;
  Step = 0;

End:
  if (Step) fprintf(stderr, "Overlay volume operations failed: step=%d error=%lu\n", Step, GetLastError());
  if (RestoreLabel) SetVolumeLabelW(Mount, Original);
  if (Root != INVALID_HANDLE_VALUE) CloseHandle(Root);
  if (Volume != INVALID_HANDLE_VALUE) CloseHandle(Volume);
  if (File != INVALID_HANDLE_VALUE) CloseHandle(File);
  if (Path) DeleteFileW(Path);
  free(Path);
  return Step ? 211 : 0;
}
