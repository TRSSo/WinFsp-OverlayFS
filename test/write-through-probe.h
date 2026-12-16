static BOOL ProbeWriteThroughMode(HANDLE H, BOOL Expected) {
  ULONG Mode = 0;
  IO_STATUS_BLOCK Io = {0};
  NTSTATUS R = g_QueryInfo(H, &Io, &Mode, sizeof Mode, (FILE_INFORMATION_CLASS)16);
  if (!NT_SUCCESS(R) || !!(Mode & FILE_WRITE_THROUGH) != Expected) {
    fprintf(stderr, "FileModeInformation status=%08lX mode=%08lX expected-write-through=%d\n",
            (ULONG)R, Mode, Expected);
    return FALSE;
  }
  return TRUE;
}

static int TestRenameWriteThrough(BOOL Directory, BOOL WriteThrough) {
  WCHAR Source[64], Destination[64];
  swprintf_s(Source, ARRAYSIZE(Source), L"\\write-mode-%ls-%d",
             Directory ? L"dir" : L"file", WriteThrough);
  swprintf_s(Destination, ARRAYSIZE(Destination), L"%ls-moved", Source);
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  UINT32 Options = (Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
      (WriteThrough ? FILE_WRITE_THROUGH : 0);
  NTSTATUS R = OvlOpen(NULL, Source, Options, FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
                       &Context, &Info.FileInfo);
  OVL_DESC *Desc = Context;
  int Step = 1;
  if (!NT_SUCCESS(R) || !Desc || Desc->UpperExists ||
      !ProbeWriteThroughMode(Desc->Handle, WriteThrough))
    goto Done;

  Step = 2;
  R = OvlRename(NULL, Context, Source, Destination, FALSE);
  if (!NT_SUCCESS(R) || !Desc->UpperExists || wcscmp(Desc->RelName, Destination) ||
      !ProbeWriteThroughMode(Desc->Handle, WriteThrough))
    goto Done;
  printf("Write-through mode after lower %ls rename: %d\n", Directory ? L"directory" : L"file", WriteThrough);
  Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Write-through rename %ls: step=%d status=%08lX\n", Source, Step, (ULONG)R);
  if (Context) OvlClose(NULL, Context);
  return Step;
}

static int TestWriteThroughRebind(void) {
  int Result = 0;
  InitializeCriticalSection(&g_CopyUpCs);
  for (int Directory = 0; Directory < 2 && !Result; ++Directory)
    for (int WriteThrough = 0; WriteThrough < 2 && !Result; ++WriteThrough)
      Result = TestRenameWriteThrough(!!Directory, !!WriteThrough);
  DeleteCriticalSection(&g_CopyUpCs);
  return Result;
}
