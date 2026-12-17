/* Keep the dense stream loop correct when Count is not an EOF signal. */
static int TestDenseReadProgress(BOOL CrossBoundary) {
  PWSTR SourceName = StrCat2(g_LowerRoot, L"\\dense-progress-source.tmp");
  PWSTR TargetName = StrCat2(g_UpperRoot, L"\\dense-progress-target.tmp");
  COPY_BUFFER Buffer = {malloc(COPY_START_SIZE), COPY_START_SIZE};
  const DWORD Original = CrossBoundary ? COPY_START_SIZE - 1 : 8;
  BYTE *Data = malloc(Original + 6);
  HANDLE Source = INVALID_HANDLE_VALUE, Target = INVALID_HANDLE_VALUE;
  HANDLE Writer = INVALID_HANDLE_VALUE;
  int Result = 1;
  LARGE_INTEGER Zero = {0};
  DWORD Done = 0;
  if (!SourceName || !TargetName || !Buffer.Data || !Data)
    goto Exit;
  memset(Data, 'X', Original);
  memcpy(Data, "original", 8);
  Source = CreateFileW(SourceName, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                       NULL, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, NULL);
  Target = CreateFileW(TargetName, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                       NULL, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, NULL);
  if (Source == INVALID_HANDLE_VALUE || Target == INVALID_HANDLE_VALUE)
    goto Exit;
  Writer = CreateFileW(SourceName, GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Writer == INVALID_HANDLE_VALUE || !WriteFile(Source, Data, Original, &Done, NULL) ||
      Done != Original || !SetFilePointerEx(Source, Zero, NULL, FILE_BEGIN))
    goto Exit;
  DenseReadSource = Source;
  DenseGrowthWriter = Writer;
  DenseReadCalls = 0;
  NTSTATUS Status = CopyStreamBytes(Source, Target, &Buffer);
  DenseReadSource = DenseGrowthWriter = NULL;
  if (!NT_SUCCESS(Status) || DenseReadCalls < 3 ||
      Buffer.Capacity != (CrossBoundary ? COPY_BUF_SIZE : COPY_START_SIZE) ||
      !SetFilePointerEx(Target, Zero, NULL, FILE_BEGIN) ||
      !ReadFile(Target, Data, Original + 6, &Done, NULL) ||
      Done != Original + 5 || memcmp(Data, "original", 8) ||
      memcmp(Data + Original, "+tail", 5)) {
    fprintf(stderr, "Dense short-read/growth probe: status=0x%08lX calls=%u bytes=%lu\n",
            (ULONG)Status, DenseReadCalls, Done);
    goto Exit;
  }
  for (DWORD I = 8; I < Original; ++I)
    if (Data[I] != 'X')
      goto Exit;
  Result = 0;
Exit:
  if (Writer != INVALID_HANDLE_VALUE)
    CloseHandle(Writer);
  if (Target != INVALID_HANDLE_VALUE)
    CloseHandle(Target);
  if (Source != INVALID_HANDLE_VALUE)
    CloseHandle(Source);
  free(Data);
  free(Buffer.Data);
  free(TargetName);
  free(SourceName);
  return Result;
}
