/* Keep the dense stream loop correct when Count is not an EOF signal. */
static int TestDenseReadProgress(void) {
  PWSTR SourceName = StrCat2(g_LowerRoot, L"\\dense-progress-source.tmp");
  PWSTR TargetName = StrCat2(g_UpperRoot, L"\\dense-progress-target.tmp");
  BYTE *Buffer = malloc(COPY_BUF_SIZE);
  HANDLE Source = INVALID_HANDLE_VALUE, Target = INVALID_HANDLE_VALUE;
  HANDLE Writer = INVALID_HANDLE_VALUE;
  int Result = 1;
  LARGE_INTEGER Zero = {0};
  DWORD Done;
  CHAR Data[32] = {0};
  if (!SourceName || !TargetName || !Buffer)
    goto Exit;
  Source = CreateFileW(SourceName, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                       NULL, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, NULL);
  Target = CreateFileW(TargetName, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                       NULL, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, NULL);
  if (Source == INVALID_HANDLE_VALUE || Target == INVALID_HANDLE_VALUE)
    goto Exit;
  Writer = CreateFileW(SourceName, GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Writer == INVALID_HANDLE_VALUE || !WriteFile(Source, "original", 8, &Done, NULL) ||
      Done != 8 || !SetFilePointerEx(Source, Zero, NULL, FILE_BEGIN))
    goto Exit;
  DenseReadSource = Source;
  DenseGrowthWriter = Writer;
  DenseReadCalls = 0;
  NTSTATUS Status = CopyStreamBytes(Source, Target, Buffer);
  DenseReadSource = DenseGrowthWriter = NULL;
  if (!NT_SUCCESS(Status) || DenseReadCalls < 2 ||
      !SetFilePointerEx(Target, Zero, NULL, FILE_BEGIN) ||
      !ReadFile(Target, Data, sizeof Data, &Done, NULL) ||
      Done != 13 || memcmp(Data, "original+tail", 13)) {
    fprintf(stderr, "Dense short-read/growth probe: status=0x%08lX calls=%u bytes=%lu\n",
            (ULONG)Status, DenseReadCalls, Done);
    goto Exit;
  }
  Result = 0;
Exit:
  if (Writer != INVALID_HANDLE_VALUE)
    CloseHandle(Writer);
  if (Target != INVALID_HANDLE_VALUE)
    CloseHandle(Target);
  if (Source != INVALID_HANDLE_VALUE)
    CloseHandle(Source);
  free(Buffer);
  free(TargetName);
  free(SourceName);
  return Result;
}
