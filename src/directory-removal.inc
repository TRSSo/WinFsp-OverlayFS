/* 删除空 upper 目录。只清理 whiteout，绝不递归删除用户文件。 */
static BOOLEAN RemoveEmptyUpperDirectory(PCWSTR DirPath) {
  PWSTR Dir = StrCat3(DirPath, L"\\", WHITEOUT_DIR);
  if (!Dir)
    return FALSE;
  BOOLEAN Ok = ClearWhiteouts(Dir);
  free(Dir);
  return Ok && RemoveDirectoryW(DirPath);
}

static NTSTATUS RenameUpperPosix(HANDLE Source, PCWSTR To, ULONG Flags);

/* Move the complete directory before clearing any child marker. A failed
   move leaves the original directory and markers in place. */
static NTSTATUS StageDirectoryRemoval(PCWSTR DirPath, HANDLE PosixHandle) {
  PWSTR Dir;
  NTSTATUS R = EnsureStageDirectory(&Dir);
  if (!NT_SUCCESS(R))
    return R;
  for (int I = 0; I < 16; ++I) {
    PWSTR Stage = NewStagePath(Dir, L".dir");
    if (!Stage) {
      R = STATUS_NO_MEMORY;
      break;
    }
    if (PosixHandle)
      R = RenameUpperPosix(PosixHandle, Stage, 2 /* POSIX, no replace */);
    else
      R = MoveFileExW(DirPath, Stage, MOVEFILE_WRITE_THROUGH) ? STATUS_SUCCESS : W32Err(GetLastError());
    if (NT_SUCCESS(R))
      RemoveEmptyUpperDirectory(Stage); /* Retry residual cleanup on mount. */
    free(Stage);
    if (R != STATUS_OBJECT_NAME_COLLISION)
      break;
  }
  free(Dir);
  return R;
}

static BOOLEAN DeleteUpperDirectory(PCWSTR DirPath) {
  PWSTR Markers = StrCat3(DirPath, L"\\", WHITEOUT_DIR);
  if (!Markers)
    return FALSE;
  DWORD Attr;
  NTSTATUS R = QueryPathAttributes(Markers, &Attr);
  free(Markers);
  if (!NT_SUCCESS(R))
    return FALSE;
  if (Attr == INVALID_FILE_ATTRIBUTES)
    return RemoveDirectoryW(DirPath);
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
    return FALSE;
  return NT_SUCCESS(StageDirectoryRemoval(DirPath, NULL));
}

