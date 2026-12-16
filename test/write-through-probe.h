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


/* Exercise both the Win32 create path and the native preallocation path. */
static int TestWriteThroughOverwrite(BOOL Stream, BOOL WriteThrough, BOOL Preallocate) {
  WCHAR Name[96];
  swprintf_s(Name, ARRAYSIZE(Name), Stream ? L"\\write-mode-ads-base:p%d-w%d" :
             L"\\write-mode-overwrite-p%d-w%d", Preallocate, WriteThrough);
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  const UINT32 Access = FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE;
  const UINT32 Options = FILE_NON_DIRECTORY_FILE | (WriteThrough ? FILE_WRITE_THROUGH : 0);
  const ULONG Allocation = Preallocate ? 65536u : 0;
  NTSTATUS R = OvlCreate(NULL, Name, Options, Access, FILE_ATTRIBUTE_NORMAL, NULL,
                         Allocation, &Context, &Info.FileInfo);
  OVL_DESC *Desc = Context;
  int Step = 1;
  if (!NT_SUCCESS(R) || !Desc || !ProbeWriteThroughMode(Desc->Handle, WriteThrough))
    goto Done;
  CHAR Byte = 'o';
  ULONG Written;
  R = OvlWrite(NULL, Desc, &Byte, 0, 1, FALSE, FALSE, &Written, &Info.FileInfo);
  if (!NT_SUCCESS(R) || Written != 1)
    goto Done;

  Step = 2;
  R = OvlOverwrite(NULL, Desc, 0, FALSE, 0, &Info.FileInfo);
  if (!NT_SUCCESS(R) || Info.FileInfo.FileSize || !ProbeWriteThroughMode(Desc->Handle, WriteThrough))
    goto Done;

  Step = 3;
  Byte = 'w';
  R = OvlWrite(NULL, Desc, &Byte, 0, 1, FALSE, FALSE, &Written, &Info.FileInfo);
  if (!NT_SUCCESS(R) || Written != 1)
    goto Done;
  R = OvlFlush(NULL, Desc, &Info.FileInfo);
  if (NT_SUCCESS(R) && Info.FileInfo.FileSize == 1)
    Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Write-through overwrite %ls: step=%d status=%08lX\n", Name, Step, (ULONG)R);
  else
    printf("Write-through create/overwrite %ls: preallocated=%d write-through=%d\n",
           Stream ? L"ADS" : L"file", Preallocate, WriteThrough);
  if (Context) OvlClose(NULL, Context);
  return Step;
}

static int TestWriteThroughCreateAndOverwrite(void) {
  BOOLEAN UpperHasAcls;
  if (!QueryVolumeFeatures(g_UpperRoot, &UpperHasAcls, &g_UpperHasStreams, &g_UpperHasEas))
    return 1;
  for (int Stream = 0; Stream < 2; ++Stream)
    for (int Preallocate = 0; Preallocate < 2; ++Preallocate)
      for (int WriteThrough = 0; WriteThrough < 2; ++WriteThrough) {
        int R = TestWriteThroughOverwrite(!!Stream, !!WriteThrough, !!Preallocate);
        if (R)
          return R;
      }
  return 0;
}
