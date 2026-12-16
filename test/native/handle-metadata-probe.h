/* Exercise the production dispatch with real NTFS handles and incomplete native replies. */
static OVL_QUERY_INFO RealMetadataQuery;
static unsigned MetadataQueries;
enum { MetadataNative = 1, MetadataUnavailable, MetadataShortReply };
static unsigned MetadataMode;

static NTSTATUS NTAPI ProbeMetadataQuery(HANDLE H, PIO_STATUS_BLOCK Io, PVOID Info,
                                         ULONG Bytes, FILE_INFORMATION_CLASS Class) {
  if (Class == (FILE_INFORMATION_CLASS)OVL_FILE_ALL_CLASS) {
    if (FailNewFileInfo)
      return STATUS_NOT_SUPPORTED; /* Preserve the existing create-rollback injection. */
    if (MetadataMode) {
      MetadataQueries++;
      if (MetadataMode == MetadataUnavailable)
        return STATUS_NOT_SUPPORTED;
      if (MetadataMode == MetadataShortReply) {
        Io->Information = 16;
        memset(Info, 0, Io->Information);
        return STATUS_SUCCESS;
      }
    }
  }
  return RealMetadataQuery(H, Io, Info, Bytes, Class);
}

static int TestHandleMetadata(PCWSTR Path, BOOL LongName) {
  PWSTR Native = NormalizeRootDir(Path);
  HANDLE H = Native ? CreateFileW(Native, GENERIC_READ, OVL_SHARE, NULL,
                                   OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL) : INVALID_HANDLE_VALUE;
  free(Native);
  if (H == INVALID_HANDLE_VALUE)
    return 1;
  if (!LoadEaFunctions()) {
    CloseHandle(H);
    return 2;
  }
  g_UpperHasEas = TRUE;
  RealMetadataQuery = g_QueryInfo;
  g_QueryInfo = ProbeMetadataQuery;
  FSP_FSCTL_FILE_INFO Legacy, Actual;
  int Result = 0;
  if (GetFileInfoFromHandleLegacy(H, &Legacy) != STATUS_SUCCESS ||
      !Legacy.FileSize || (!LongName && !Legacy.EaSize))
    Result = 3;
  for (unsigned Mode = MetadataNative; !Result && Mode <= MetadataShortReply; Mode++) {
    MetadataMode = Mode;
    MetadataQueries = MetadataLegacyCalls = 0;
    if (GetFileInfoFromHandle(H, &Actual) != STATUS_SUCCESS ||
        MetadataQueries != 1 || MetadataLegacyCalls != (unsigned)(LongName || Mode != MetadataNative) ||
        memcmp(&Actual, &Legacy, sizeof Actual) != 0)
      Result = 3 + Mode;
  }
  MetadataMode = 0;
  g_QueryInfo = RealMetadataQuery;
  CloseHandle(H);
  return Result;
}
